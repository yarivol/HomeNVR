// HomeNVR backend — точка входа
// Phase 1: инфраструктура (health, status, WS)
// Phase 2: камера (ONVIF, RTSP, reconnect) + auth + setup wizard
// Phase 3: запись (сегменты, stream copy) + хранилище (circular overwrite)
#include <crow.h>
#include <curl/curl.h>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>

#include "api/common.hpp"
#include "api/routes.hpp"
#include "auth/session.hpp"
#include "camera/camera_manager.hpp"
#include "camera/rtsp_url.hpp"
#include "common/config.hpp"
#include "common/crypto.hpp"
#include "db/database.hpp"
#include "recorder/segment_recorder.hpp"
#include "motion/motion_detector.hpp"
#include "storage/storage_manager.hpp"
#include "stream/live_stream.hpp"
#include "exporter/exporter.hpp"
#include "ws/ws_hub.hpp"

extern "C" {
#include <libavutil/log.h>
}

int main() {
    // Конфигурация (нужна до настройки логирования — путь к логам)
    const Config cfg = Config::from_env();

    // Логи (Phase 7): stdout для docker logs + файл с ротацией 10MB x 3
    try {
        std::filesystem::create_directories(cfg.logs_path);
        auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        auto file_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            cfg.logs_path + "/backend.log", 10 * 1024 * 1024, 3);
        auto logger = std::make_shared<spdlog::logger>(
            "homenvr", spdlog::sinks_init_list{console_sink, file_sink});
        spdlog::set_default_logger(logger);
        // файловый sink буферизует запись — без периодического flush
        // свежие строки не видны в файле (вкладка «Логи», отладка)
        spdlog::flush_every(std::chrono::seconds(3));
    } catch (const std::exception& e) {
        // файловый sink недоступен — продолжаем с выводом в stdout
        std::fprintf(stderr, "file log sink unavailable: %s\n", e.what());
    }
    // Уровень логов из LOG_LEVEL (debug/info/warn/error), по умолчанию info
    {
        const char* lvl = std::getenv("LOG_LEVEL");
        const std::string s = lvl ? lvl : "info";
        if (s == "debug") spdlog::set_level(spdlog::level::debug);
        else if (s == "warn") spdlog::set_level(spdlog::level::warn);
        else if (s == "error") spdlog::set_level(spdlog::level::err);
        else spdlog::set_level(spdlog::level::info);
    }
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
    spdlog::info("HomeNVR backend starting");
    av_log_set_level(AV_LOG_WARNING);  // иначе строка в лог на каждый кусок эфира

    if (cfg.database_url.empty()) {
        spdlog::error("DATABASE_URL is not set");
        return 1;
    }

    // Ключ шифрования секретов камеры (Docker secret)
    std::string key_hex;
    try {
        key_hex = crypto::load_key_hex(cfg.secret_key_file);
    } catch (const std::exception& e) {
        spdlog::error("secret key: {}", e.what());
        return 1;
    }

    // База данных + миграции. Соединение одно на всех: если сервер БД
    // не отвечает, запись камеры не должна ждать его минутами
    setenv("PGCONNECT_TIMEOUT", "5", 0);
    db::Database db(cfg.database_url);
    try {
        db.connect_with_retry();
        db.run_migrations(cfg.migrations_path);
    } catch (const std::exception& e) {
        spdlog::error("database: {}", e.what());
        return 1;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);  // до старта потоков

    // Записи, не закрытые прошлым запуском (отключение питания, OOM, SIGKILL)
    try {
        SegmentWriter::recover_unfinished(db, cfg.recordings_path);
    } catch (const std::exception& e) {
        spdlog::error("recovery of active recordings failed: {}", e.what());
    }

    // WebSocket-хаб и менеджер камеры
    WsHub ws_hub;
    CameraManager cam;

    // RTSP URL из БД: расшифровка + логин/пароль камеры, если их нет в самом
    // адресе. URL никогда не логируем. Пусто — камера не настроена или выключена.
    auto read_camera_url = [&db, &key_hex](bool prefer_sub) -> std::string {
        return db.tx([&](pqxx::work& w) -> std::string {
            const auto r = w.exec_params(
                "SELECT p.rtsp_url_encrypted, c.username, c.password_encrypted "
                "FROM camera c JOIN camera_profiles p ON p.camera_id = c.id "
                "WHERE c.id = 1 AND c.enabled AND ($1 OR NOT p.is_substream) "
                "ORDER BY p.is_substream DESC LIMIT 1",
                prefer_sub);
            if (r.empty()) return "";
            const auto pass = r[0]["password_encrypted"].as<std::string>();
            const auto url = crypto::try_decrypt(r[0]["rtsp_url_encrypted"].as<std::string>(), key_hex);
            const auto password = crypto::try_decrypt(pass, key_hex);
            if (!url || !password) {
                static std::atomic<bool> warned{false};
                if (!warned.exchange(true))
                    spdlog::error("camera: пароль и адреса потоков зашифрованы другим ключом (data/config/secret_key)");
                return "";
            }
            return rtsp::with_credentials(*url, r[0]["username"].as<std::string>(), *password);
        });
    };
    // Пока база недоступна, подключаемся по последнему известному адресу. Иначе, пропади в это
    // время и камера, запись стояла бы до возвращения базы
    std::mutex known_mutex;
    std::optional<std::string> known_url[2];
    auto camera_url = [&](bool prefer_sub) {
        try {
            const std::string url = read_camera_url(prefer_sub);
            std::lock_guard lock(known_mutex);
            known_url[prefer_sub] = url;
            return url;
        } catch (const pqxx::broken_connection&) {
            std::lock_guard lock(known_mutex);
            if (!known_url[prefer_sub]) throw;
            return *known_url[prefer_sub];
        }
    };
    // запись — основной поток; движение и live — суб-поток, если он есть (ТЗ §73.3)
    // Пока камера не принимает пароль, стучится к ней только менеджер камеры
    auto main_rtsp_url = [&camera_url, &cam] { return cam.rejected() ? "" : camera_url(false); };
    auto sub_rtsp_url = [&camera_url, &cam] { return cam.rejected() ? "" : camera_url(true); };
    // Рекордер (Phase 3): пишет сегменты по 5 минут, stream copy
    SegmentRecorder recorder(db, cfg.recordings_path);
    recorder.set_event_callback([&ws_hub](const std::string& event, const std::string& payload) {
        ws_hub.broadcast(event, payload);
    });
    recorder.set_url_provider(main_rtsp_url);

    // Подключений камера может дать меньше, чем нам нужно: тогда они объединяются
    ConnectionSharing sharing;

    cam.set_url_provider([&camera_url] { return camera_url(false); });
    cam.set_alive_check([&recorder] { return recorder.receiving(); });
    cam.set_event_callback([&ws_hub, &recorder](const std::string& event, const std::string& payload) {
        if (event == "camera.connected") recorder.camera_found();
        ws_hub.broadcast(event, payload);
    });

    // Хранилище (Phase 3): circular overwrite, предупреждения о заполнении,
    // чистка событий/thumbnails старше архива и устаревших HLS-сессий
    StorageManager storage(db, cfg.recordings_path, cfg.thumbnails_path, cfg.hls_path);
    storage.set_event_callback([&ws_hub](const std::string& event, const std::string& payload) {
        ws_hub.broadcast(event, payload);
    });
    // Доступ к /ws проверяется при подключении, а открытая страница держит его сутками
    storage.set_sessions_check([&ws_hub, &db] {
        for (const auto& token : ws_hub.tokens())
            if (!auth::session_user(db, token)) ws_hub.drop(token);
    });
    storage.start();

    // Motion detection (Phase 4): предпочитаем суб-поток, fallback — основной (ТЗ §73.3)
    MotionDetector motion(db, cfg.thumbnails_path);
    motion.set_event_callback([&ws_hub, &recorder](const std::string& event, const std::string& payload) {
        recorder.on_motion_event(event);  // режим записи "по движению" (ТЗ §18)
        ws_hub.broadcast(event, payload);
    });
    motion.set_url_provider(sub_rtsp_url);
    motion.set_main_url_provider(main_rtsp_url);
    motion.set_camera_alive([&recorder] { return recorder.receiving(); });

    // Live HLS (Phase 5): ffmpeg RTSP→HLS под супервизором
    LiveStream live(cfg.live_path);
    live.set_url_provider(sub_rtsp_url);
    live.set_main_url_provider(main_rtsp_url);
    live.set_camera_alive([&recorder] { return recorder.receiving(); });
    live.set_audio_steady([&recorder] { return recorder.audio_steady_sec(); });

    const auto others_ms = [&motion, &live] { return std::max(motion.last_camera_ms(), live.last_camera_ms()); };
    cam.set_sharing(&sharing, others_ms);
    recorder.set_sharing(&sharing, others_ms,
                         [&motion] { return motion.lag_sec(); });
    motion.set_sharing(&sharing, [&recorder, &live] { return std::max(recorder.last_packet_ms(), live.last_camera_ms()); },
                       [&live] { return live.unplayable_codec().empty() ? live.playlist() : ""; }, &recorder.motion_tap());
    live.set_sharing(&sharing, {&recorder.live_tap(), [&recorder] { return recorder.video_codec(); },
                                [&recorder, &motion] { return std::max(recorder.last_packet_ms(), motion.last_camera_ms()); }});
    sharing.set_on_change([&motion, &live](bool live_changed) {
        motion.reload();
        if (live_changed) live.reload();
    });
    recorder.start();  // первым: запись важнее всего, а мест у камеры может не хватить
    cam.start();
    motion.start();
    live.start();

    // Экспорт MP4 (Phase 5): очередь задач, stream copy
    Exporter exporter(db, cfg.recordings_path, cfg.exports_path);
    exporter.set_event_callback([&ws_hub](const std::string& event, const std::string& payload) {
        ws_hub.broadcast(event, payload);
    });
    exporter.start();

    const std::function<void()> reload_streams = [&] {
        sharing.reset();
        cam.reload();  // до остальных: снимает запрет после неверного пароля
        recorder.reload();
        motion.reload();
        live.reload();
    };

    crow::SimpleApp app;
    // по две строки на каждый запрос: за ними в docker logs не видно важного, а плеер
    // спрашивает новые куски каждую секунду
    app.loglevel(crow::LogLevel::Warning);

    // Всё, что вылетело из обработчика: клиенту — понятная ошибка в JSON
    app.exception_handler([](crow::response& res) {
        try {
            throw;
        } catch (const auth::Unauthorized& e) {
            res = api::json_error(401, e.what());
        } catch (const pqxx::broken_connection& e) {
            spdlog::error("api: {}", e.what());
            res = api::json_error(503, "База данных временно недоступна");
        } catch (const pqxx::data_exception&) {  // битый Unicode, число вне диапазона
            res = api::json_error(400, "Некорректные данные");
        } catch (const std::exception& e) {
            spdlog::error("api: {}", e.what());
            res = api::json_error(500, "Внутренняя ошибка сервера");
        }
    });

    // Аптайм backend (ТЗ §50)
    const auto started_at = std::chrono::steady_clock::now();

    // Health check (ТЗ §59) — без авторизации, для Docker
    CROW_ROUTE(app, "/health")([] {
        crow::json::wvalue res;
        res["status"] = "ok";
        return res;
    });

    // Статус системы (ТЗ §50)
    CROW_ROUTE(app, "/api/system/status")([&db, &cam, &recorder, &storage, &motion, &started_at](const crow::request& req) {
        if (!auth::require_user(req, db)) return crow::response(401);
        crow::json::wvalue res;
        res["backend"] = "ok";
        res["database"] = "ok";
        res["camera"] = cam.state_str();
        res["recording"] = recorder.state_str();
        res["motion"] = motion.enabled() ? "enabled" : "disabled";
        res["storage_percent"] = static_cast<int>(storage.stats().usage_percent * 100);
        res["uptime_sec"] = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - started_at).count();
        return crow::response(200, res);
    });

    // WebSocket (ТЗ §41) — только для авторизованных (сессионная cookie
    // уходит с handshake автоматически); без сессии соединение отклоняем
    CROW_WEBSOCKET_ROUTE(app, "/ws")
        .onaccept([&db](const crow::request& req, void** token) {
            try {
                if (!auth::authenticate(req, db)) return false;
                *token = new std::string(auth::extract_token(req));  // заберёт onopen
                return true;
            } catch (const std::exception& e) {
                spdlog::error("ws: {}", e.what());
                return false;
            }
        })
        .onopen([&ws_hub](crow::websocket::connection& conn) {
            const std::unique_ptr<std::string> token(static_cast<std::string*>(conn.userdata()));
            conn.userdata(nullptr);
            ws_hub.add(&conn, *token);
            spdlog::debug("ws client connected (total: {})", ws_hub.size());
        })
        .onclose([&ws_hub](crow::websocket::connection& conn, const std::string& reason, std::uint16_t) {
            ws_hub.remove(&conn);
            spdlog::debug("ws client disconnected: {}", reason);
        })
        .onmessage([](crow::websocket::connection&, const std::string&, bool) {});

    // API
    api::register_auth_routes(app, db);
    api::register_setup_routes(app, db, key_hex, reload_streams);
    api::register_camera_routes(app, db, key_hex, cam, live, reload_streams);
    api::register_storage_routes(app, db, storage, recorder);
    api::register_events_routes(app, db, cfg.thumbnails_path);
    api::register_stream_routes(app, db, exporter, recorder, cfg.live_path, cfg.hls_path,
                                cfg.recordings_path);
    api::register_admin_routes(app, db, motion, recorder, cfg.logs_path);

    spdlog::info("listening on port {}", cfg.port);

    // SIGTERM/SIGINT ловит сам Crow: run() возвращается, и модули ниже
    // останавливаются штатно, закрывая активный сегмент

    // M1: 8 потоков, один из них принимает соединения. Долгие запросы (подготовка архива,
    // проверка камеры) держат свой поток десятки секунд и не должны исчерпать все: иначе
    // встанет и живое видео, и /health, и autoheal перезапустит здоровый backend
    app.port(cfg.port).multithreaded().concurrency(8).run();

    exporter.stop();
    live.stop();
    motion.stop();
    recorder.stop();
    storage.stop();
    cam.stop();
    return 0;
}

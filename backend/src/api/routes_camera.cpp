// Camera API (ТЗ §40, §44): настройки камеры, тест соединения.
// GET — любой авторизованный; PATCH/test — только ADMIN (ТЗ §7).
// RTSP credentials НИКОГДА не уходят во frontend (ТЗ §39, §67).
#include "routes.hpp"

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <optional>
#include <thread>
#include <vector>

#include "../auth/session.hpp"
#include "../camera/discovery.hpp"
#include "../camera/onvif_client.hpp"
#include "../camera/rtsp_probe.hpp"
#include "../camera/rtsp_url.hpp"
#include "../common/crypto.hpp"
#include "../media/codecs.hpp"
#include "../stream/live_stream.hpp"
#include "common.hpp"

namespace api {
namespace {

// Связь с базой пропала на самом сохранении, и сохранилось ли оно, неизвестно. Выключенная камера
// тогда продолжала бы записываться, поэтому при первой возможности переподключаемся
std::atomic<bool> g_unsure{false};

struct Creds {
    std::string ip, user, pass;
    int port = 80;
};

// Реквизиты камеры из БД (пароль расшифровывается только здесь, во frontend не
// уходит). Зашифрованный другим ключом пароль считается незаданным. nullopt = камера вообще не настроена. Пустой ip — не ошибка: ONVIF
// просто недоступен.
std::optional<Creds> load_creds(db::Database& db, const std::string& key_hex) {
    return db.tx([&](pqxx::work& w) -> std::optional<Creds> {
        const auto r = w.exec("SELECT ip_address, onvif_port, username, password_encrypted FROM camera LIMIT 1");
        if (r.empty()) return std::nullopt;
        const auto enc = r[0]["password_encrypted"].as<std::string>();
        return Creds{r[0]["ip_address"].as<std::string>(), r[0]["username"].as<std::string>(),
                     crypto::try_decrypt(enc, key_hex).value_or(""), r[0]["onvif_port"].as<int>()};
    });
}

// Реквизиты из формы; незаполненный пароль — «тот же, что сохранён»
// (форма его не показывает). Бросает исключение при неверных типах.
Creds creds_from(const crow::json::rvalue& body, const std::optional<Creds>& saved) {
    Creds c = saved.value_or(Creds{});
    if (body.has("ip")) c.ip = body["ip"].s();
    if (body.has("onvif_port")) c.port = onvif_port(body["onvif_port"]);
    if (body.has("username")) c.user = body["username"].s();
    if (body.has("password") && !std::string(body["password"].s()).empty()) c.pass = body["password"].s();
    return c;
}

std::string saved_url(db::Database& db, const std::string& key_hex, bool is_sub) {
    return db.tx([&](pqxx::work& w) -> std::string {
        const auto r = w.exec_params(
            "SELECT rtsp_url_encrypted FROM camera_profiles WHERE camera_id=1 AND is_substream=$1 LIMIT 1", is_sub);
        return r.empty() ? "" : crypto::try_decrypt(r[0][0].as<std::string>(), key_hex).value_or("");
    });
}

// Профиль, с которого идёт запись. Адрес могли вписать руками, и с ответом камеры он
// не совпадёт: тогда это первый профиль с потоком, как при автопоиске
std::optional<OnvifProfile> recording_profile(OnvifClient& onvif, const std::vector<OnvifProfile>& profiles,
                                              const std::string& url) {
    const auto recorded = rtsp::strip_credentials(url);
    std::optional<OnvifProfile> first;
    for (const auto& p : profiles) {
        const auto stream = discovery::resolve(onvif, p);
        if (!stream) continue;
        if (recorded.empty() || stream->url == recorded) return p;
        if (!first) first = p;
    }
    return first;
}

// Всё, от чего зависит подключение к камере. nullopt — прочитать не вышло,
// тогда считаем, что изменилось всё
std::optional<std::vector<std::string>> stream_config(db::Database& db, const std::string& key_hex) {
    try {
        const auto c = load_creds(db, key_hex).value_or(Creds{});
        const auto enabled = db.tx([](pqxx::work& w) {
            const auto r = w.exec("SELECT enabled::text FROM camera WHERE id=1");
            return r.empty() ? std::string() : r[0][0].as<std::string>();
        });
        return std::vector<std::string>{c.ip, std::to_string(c.port), c.user, c.pass, enabled,
                                        saved_url(db, key_hex, false), saved_url(db, key_hex, true)};
    } catch (const pqxx::broken_connection&) {
        throw;
    } catch (const std::exception& e) {
        spdlog::warn("camera: прежние настройки не прочитаны: {}", e.what());
        return std::nullopt;
    }
}

}  // namespace

void register_camera_routes(crow::SimpleApp& app, db::Database& db, const std::string& key_hex,
                            CameraManager& cam, LiveStream& live,
                            const std::function<void()>& reload_streams) {
    // GET /api/camera — настройки без секретов + текущий статус
    CROW_ROUTE(app, "/api/camera")([&db, &key_hex, &cam, &live, &reload_streams](const crow::request& req) {
        if (!auth::require_user(req, db)) return json_error(401, "Нет авторизации");
        if (g_unsure.exchange(false)) reload_streams();

        crow::json::wvalue res;
        res["status"] = cam.state_str();
        res["rejected"] = cam.rejected();
        const std::string unplayable = live.unplayable_codec();
        if (!unplayable.empty()) res["unplayable_codec"] = media::codec_title(unplayable);

        try {
            db.tx([&](pqxx::work& w) {
                const auto r = w.exec(
                    "SELECT id, name, ip_address, onvif_port, username, manufacturer, model, enabled, password_encrypted "
                    "FROM camera LIMIT 1");
                if (r.empty()) {
                    res["configured"] = false;
                    return;
                }
                res["configured"] = true;
                res["id"] = r[0]["id"].as<int>();
                res["name"] = r[0]["name"].as<std::string>();
                res["ip_address"] = r[0]["ip_address"].as<std::string>();
                res["onvif_port"] = r[0]["onvif_port"].as<int>();
                res["username"] = r[0]["username"].as<std::string>();
                res["manufacturer"] = r[0]["manufacturer"].as<std::string>();
                res["model"] = r[0]["model"].as<std::string>();
                res["enabled"] = r[0]["enabled"].as<bool>();

                const auto profiles = w.exec(
                    "SELECT profile_name, is_substream, width, height, fps, bitrate, codec, rtsp_url_encrypted "
                    "FROM camera_profiles WHERE camera_id = $1", r[0]["id"].as<int>());
                bool readable = crypto::try_decrypt(r[0]["password_encrypted"].as<std::string>(), key_hex).has_value();
                std::vector<crow::json::wvalue> list;
                for (const auto& p : profiles) {
                    readable = readable && crypto::try_decrypt(p["rtsp_url_encrypted"].as<std::string>(), key_hex);
                    crow::json::wvalue item;
                    item["name"] = p["profile_name"].as<std::string>();
                    item["is_substream"] = p["is_substream"].as<bool>();
                    if (!p["width"].is_null())  item["width"] = p["width"].as<int>();
                    if (!p["height"].is_null()) item["height"] = p["height"].as<int>();
                    if (!p["codec"].is_null())  item["codec"] = p["codec"].as<std::string>();
                    list.push_back(std::move(item));
                }
                res["profiles"] = std::move(list);
                res["key_changed"] = !readable;
            });
        } catch (const pqxx::broken_connection&) {
            throw;
        } catch (const std::exception& e) {
            spdlog::error("GET /api/camera failed: {}", e.what());
            return json_error(500, "Внутренняя ошибка сервера");
        }
        return crow::response(200, res);
    });

    // PATCH /api/camera — обновление настроек (ADMIN)
    // body: {name?, ip?, onvif_port?, username?, password?, rtsp_url?, rtsp_sub_url?, enabled?}
    // camera_found в ответе — потока для записи не было, и его искали через ONVIF
    CROW_ROUTE(app, "/api/camera").methods(crow::HTTPMethod::PATCH)(
        [&db, &key_hex, &reload_streams](const crow::request& req) {
            if (!auth::require_admin(req, db)) return json_error(403, "Требуются права администратора");

            const auto body = json_object(req);
            if (!body) return json_error(400, "Некорректный JSON");

            // H5: разбор и валидация ДО транзакции — исключение из .s()/.i()/.b()
            // не покидает handler; ошибочные типы дают 400, а не 500/crash
            std::optional<std::string> v_name, v_ip, v_user, v_pass, v_rtsp, v_rtsp_sub;
            std::optional<int> v_port;
            std::optional<bool> v_enabled;
            try {
                if (body.has("name"))     v_name = std::string(body["name"].s());
                if (body.has("ip"))       v_ip = std::string(body["ip"].s());
                if (body.has("onvif_port")) v_port = onvif_port(body["onvif_port"]);
                if (body.has("username")) v_user = std::string(body["username"].s());
                if (body.has("password")) v_pass = std::string(body["password"].s());
                if (body.has("enabled"))  v_enabled = body["enabled"].b();
                if (body.has("rtsp_url")) v_rtsp = std::string(body["rtsp_url"].s());
                if (body.has("rtsp_sub_url")) v_rtsp_sub = std::string(body["rtsp_sub_url"].s());
            } catch (const std::exception&) {
                return json_error(400, "Неверный тип значения");
            }
            if (v_port && !*v_port) return json_error(400, kPortError);
            if (v_rtsp.has_value() && !v_rtsp->empty() && !rtsp::valid_url(*v_rtsp))
                return json_error(400, "RTSP URL должен начинаться с rtsp://");
            if (v_rtsp_sub.has_value() && !v_rtsp_sub->empty() && !rtsp::valid_url(*v_rtsp_sub))
                return json_error(400, "RTSP URL должен начинаться с rtsp://");

            const auto before = stream_config(db, key_hex);
            try {
                db.tx([&](pqxx::work& w) {
                    // камера одна — строка с id=1 создаётся при первом сохранении
                    w.exec("INSERT INTO camera (id) VALUES (1) ON CONFLICT (id) DO NOTHING");
                    const auto old_ip = w.exec("SELECT ip_address FROM camera WHERE id=1")[0][0].as<std::string>("");
                    if (v_ip && *v_ip != old_ip)
                        for (const bool is_sub : {false, true}) {
                            // иначе запись шла бы со старого адреса, а на нём уже может быть другая камера
                            if ((is_sub ? v_rtsp_sub : v_rtsp).has_value()) continue;
                            const auto r = w.exec_params("SELECT rtsp_url_encrypted FROM camera_profiles "
                                                         "WHERE camera_id=1 AND is_substream=$1", is_sub);
                            const auto url = r.empty() ? std::nullopt : crypto::try_decrypt(r[0][0].as<std::string>(), key_hex);
                            if (!url) continue;
                            const auto moved = rtsp::moved(*url, old_ip, *v_ip);
                            if (moved != *url)
                                w.exec_params("UPDATE camera_profiles SET rtsp_url_encrypted=$1 "
                                              "WHERE camera_id=1 AND is_substream=$2", crypto::encrypt(moved, key_hex), is_sub);
                        }

                    if (v_name.has_value())
                        w.exec_params("UPDATE camera SET name=$1, updated_at=now() WHERE id=1", *v_name);
                    if (v_ip.has_value())
                        w.exec_params("UPDATE camera SET ip_address=$1, updated_at=now() WHERE id=1", *v_ip);
                    if (v_port.has_value())
                        w.exec_params("UPDATE camera SET onvif_port=$1, updated_at=now() WHERE id=1", *v_port);
                    if (v_user.has_value())
                        w.exec_params("UPDATE camera SET username=$1, updated_at=now() WHERE id=1", *v_user);
                    if (v_pass.has_value())
                        w.exec_params("UPDATE camera SET password_encrypted=$1, updated_at=now() WHERE id=1",
                                      crypto::encrypt(*v_pass, key_hex));
                    if (v_enabled.has_value())
                        w.exec_params("UPDATE camera SET enabled=$1, updated_at=now() WHERE id=1", *v_enabled);

                    // пустая строка — удалить поток
                    if (v_rtsp.has_value()) discovery::save_url(w, key_hex, false, *v_rtsp);
                    // второй поток, зашифрованный прежним ключом, уже не прочитать, а эфир ждал бы его
                    if (v_rtsp.has_value() && !v_rtsp_sub.has_value())
                        for (const auto& p : w.exec("SELECT rtsp_url_encrypted FROM camera_profiles "
                                                    "WHERE camera_id=1 AND is_substream"))
                            if (!crypto::try_decrypt(p[0].as<std::string>(), key_hex)) v_rtsp_sub = "";
                    if (v_rtsp_sub.has_value()) discovery::save_url(w, key_hex, true, *v_rtsp_sub);
                });
            } catch (const pqxx::data_exception&) {
                return json_error(400, "Некорректные данные");
            } catch (const db::CommitUnknown&) {
                g_unsure = true;
                throw;
            } catch (const pqxx::broken_connection&) {
                throw;
            } catch (const std::exception& e) {
                spdlog::error("PATCH /api/camera failed: {}", e.what());
                return json_error(500, "Внутренняя ошибка сервера");
            }

            // аудит изменений (без секретов: пароли/URL не логируем)
            std::string changed;
            for (const char* k : {"name", "ip", "onvif_port", "username", "password",
                                  "enabled", "rtsp_url", "rtsp_sub_url"})
                if (body.has(k)) {
                    if (!changed.empty()) changed += ", ";
                    changed += k;
                    if (std::string(k) == "enabled")
                        changed += std::string("=") + (body["enabled"].b() ? "true" : "false");
                }
            if (!changed.empty()) spdlog::info("admin: настройки камеры изменены: {}", changed);

            // Записывать нечего: камеру пропустили в мастере или адрес потока уже не прочитать.
            // Без поиска здесь отвечало бы «Сохранено», а запись так и не началась бы
            std::optional<bool> found;
            if (!v_rtsp && !v_enabled) try {
                const auto c = load_creds(db, key_hex).value_or(Creds{});
                if (!c.ip.empty() && saved_url(db, key_hex, false).empty()) {
                    found = false;
                    const auto streams = discovery::find_streams(c.ip, c.port, c.user, c.pass);
                    // второй поток вписали или убрали руками: его не трогаем
                    const bool keep_sub = v_rtsp_sub || !saved_url(db, key_hex, true).empty();
                    const bool current = db.tx([&](pqxx::work& w) {
                        // Поиск шёл секунды, и камеру могли настроить с другого устройства
                        if (w.exec_params("SELECT 1 FROM camera WHERE id=1 AND ip_address=$1 AND onvif_port=$2 "
                                          "AND username=$3", c.ip, c.port, c.user).empty()) return false;
                        for (const auto& p : w.exec("SELECT rtsp_url_encrypted FROM camera_profiles "
                                                    "WHERE camera_id=1 AND NOT is_substream"))
                            if (crypto::try_decrypt(p[0].as<std::string>(), key_hex)) return false;
                        discovery::save(w, key_hex, streams, keep_sub);
                        return true;
                    });
                    if (current) found = streams.main.has_value();
                    else found.reset();
                }
            } catch (const std::exception& e) {  // сами настройки уже сохранены
                spdlog::error("camera: поиск потоков после сохранения не удался: {}", e.what());
            }

            // Смена одного лишь названия не должна рвать запись. Прислать могут и всю форму
            // без изменений, поэтому смотрим на значения, а не на то, что прислали
            try {
                if (g_unsure.exchange(false) || !before || stream_config(db, key_hex) != before) reload_streams();
            } catch (const pqxx::broken_connection&) {
                reload_streams();  // Настройки уже сохранены, сравнить их не удалось
                throw;
            }
            crow::json::wvalue res;
            res["ok"] = true;
            if (found) res["camera_found"] = *found;
            return crow::response(200, res);
        });

    // POST /api/camera/test — проверка соединения БЕЗ сохранения (ADMIN, а также
    // мастер первого запуска, пока пользователей ещё нет — ТЗ §73.5).
    // body: {ip, onvif_port, username, password?, rtsp_url?, rtsp_sub_url?}
    CROW_ROUTE(app, "/api/camera/test").methods(crow::HTTPMethod::POST)(
        [&db, &key_hex, &cam](const crow::request& req) {
            const bool first_run = db.tx([](pqxx::work& w) {
                return w.exec("SELECT 1 FROM users LIMIT 1").empty();
            });
            if (!first_run && !auth::require_admin(req, db))
                return json_error(403, "Требуются права администратора");

            const auto body = json_object(req);
            if (!body) return json_error(400, "Некорректный JSON");
            Creds c;
            std::string rtsp_url, sub_url;
            const auto saved = load_creds(db, key_hex);
            try {
                c = creds_from(body, saved);
                if (body.has("rtsp_url")) rtsp_url = body["rtsp_url"].s();
                if (body.has("rtsp_sub_url")) sub_url = body["rtsp_sub_url"].s();
            } catch (const std::exception&) {
                return json_error(400, "Неверный тип значения");
            }
            if (c.port < 1 || c.port > 65535) return json_error(400, kPortError);
            const bool same_camera = saved && saved->ip == c.ip;
            const std::string recorded = saved_url(db, key_hex, false);
            // Проверяем то, что и будет работать после сохранения: сменился только IP, значит,
            // прежние потоки на новом адресе
            const auto after_save = [&](const std::string& url) {
                return saved && !same_camera ? rtsp::moved(url, saved->ip, c.ip) : url;
            };
            if (rtsp_url.empty()) rtsp_url = after_save(recorded);
            if (sub_url.empty()) sub_url = after_save(saved_url(db, key_hex, true));
            if (c.ip.empty() && rtsp_url.empty())
                return json_error(400, "Укажите IP-адрес камеры или RTSP URL");
            for (const auto& url : {rtsp_url, sub_url})
                if (!url.empty() && !rtsp::valid_url(url))
                    return json_error(400, "RTSP URL должен начинаться с rtsp://");

            crow::json::wvalue res;

            // 1. ONVIF: сведения об устройстве, профили, адреса потоков
            const auto found = discovery::find_streams(c.ip, c.port, c.user, c.pass);
            res["onvif"]["ok"] = found.onvif;
            res["onvif"]["rejected"] = found.rejected;
            if (found.onvif) {
                res["onvif"]["manufacturer"] = found.device.manufacturer;
                res["onvif"]["model"] = found.device.model;
                res["onvif"]["firmware"] = found.device.firmware;
                std::vector<crow::json::wvalue> list;
                for (const auto& p : found.profiles) {
                    crow::json::wvalue item;
                    item["name"] = p.name;
                    item["token"] = p.token;
                    item["width"] = p.width;
                    item["height"] = p.height;
                    list.push_back(std::move(item));
                }
                res["onvif"]["profiles"] = std::move(list);
                res["onvif"]["streams_found"] = found.main.has_value();
            } else {
                res["onvif"]["error"] = "Камера не отвечает по ONVIF";
            }

            // 2. Если адрес не указан и не сохранён, пробуем найденный через ONVIF
            if (rtsp_url.empty() && found.main) rtsp_url = found.main->url;
            if (!rtsp_url.empty()) {
                std::string codec;
                bool rejected = false;
                int error = 0;
                // Этот самый поток сейчас пишется
                const bool same_stream = same_camera && rtsp_url == recorded && c.user == saved->user &&
                                         c.pass == saved->pass && cam.state_str() == "connected";
                const bool skip = same_stream && cam.evicts();
                bool ok = !skip && rtsp::probe(rtsp::with_credentials(rtsp_url, c.user, c.pass), 10, nullptr, &codec, &rejected, nullptr, &error);
                // и лишнее подключение камера не пустила или пустила бы вместо записи
                if (same_stream && error == AVERROR_HTTP_FORBIDDEN) rejected = false;
                const bool recording = skip || (!ok && !rejected && same_stream);
                ok = ok || recording;
                res["rtsp"]["ok"] = ok;
                res["rtsp"]["rejected"] = rejected;
                if (ok && !recording && !media::browser_plays(codec)) res["rtsp"]["unplayable_codec"] = media::codec_title(codec);
                if (!ok) res["rtsp"]["error"] = "Не удалось подключиться к потоку";
                // без второго потока всё работает с основного, но знать об этом надо
                if (ok && !recording && !sub_url.empty())
                    res["rtsp_sub"]["ok"] = rtsp::probe(rtsp::with_credentials(sub_url, c.user, c.pass));
            }
            return crow::response(200, res);
        });

    // POST /api/camera/autodetect — найти потоки через ONVIF и сохранить (ADMIN).
    // body: {ip?, onvif_port?, username?, password?}, пустое — из сохранённых
    CROW_ROUTE(app, "/api/camera/autodetect").methods(crow::HTTPMethod::POST)(
        [&db, &key_hex, &reload_streams](const crow::request& req) {
            if (!auth::require_admin(req, db)) return json_error(403, "Требуются права администратора");
            const auto body = json_object(req);
            if (!body) return json_error(400, "Некорректный JSON");
            Creds c;
            const auto saved = load_creds(db, key_hex);
            try {
                c = creds_from(body, saved);
            } catch (const std::exception&) {
                return json_error(400, "Неверный тип значения");
            }
            if (c.port < 1 || c.port > 65535) return json_error(400, kPortError);
            if (c.ip.empty()) return json_error(400, "Укажите IP-адрес камеры");

            const auto found = discovery::find_streams(c.ip, c.port, c.user, c.pass);
            if (found.rejected)
                return json_error(400, "Камера не принимает логин или пароль. Если он верный, подождите полчаса: "
                                       "после нескольких ошибок камера могла заблокировать вход");
            if (!found.onvif)
                return json_error(400, "Камера не отвечает по ONVIF. Проверьте IP, порт, логин и пароль");
            if (!found.main)
                return json_error(400, "Камера не отдала адрес потока. Укажите RTSP URL вручную");

            try {
                db.tx([&](pqxx::work& w) {
                    w.exec("INSERT INTO camera (id) VALUES (1) ON CONFLICT (id) DO NOTHING");
                    w.exec_params(
                        "UPDATE camera SET ip_address=$1, onvif_port=$2, username=$3, password_encrypted=$4, "
                        "updated_at=now() WHERE id=1",
                        c.ip, c.port, c.user, crypto::encrypt(c.pass, key_hex));
                    discovery::save(w, key_hex, found);
                });
            } catch (const pqxx::broken_connection&) {
                throw;
            } catch (const std::exception& e) {
                spdlog::error("camera autodetect failed: {}", e.what());
                return json_error(500, "Внутренняя ошибка сервера");
            }
            spdlog::info("admin: потоки камеры найдены через ONVIF");
            reload_streams();

            crow::json::wvalue res;
            res["ok"] = true;
            res["manufacturer"] = found.device.manufacturer;
            res["model"] = found.device.model;
            res["main"]["width"] = found.main->width;
            res["main"]["height"] = found.main->height;
            res["has_sub"] = found.sub.has_value();
            return crow::response(200, res);
        });

    // ---- Видео-настройки камеры через ONVIF (ТЗ §29, §45) ----

    // GET /api/camera/video — текущие параметры + доступные опции (ADMIN)
    CROW_ROUTE(app, "/api/camera/video")([&db, &key_hex](const crow::request& req) {
        if (!auth::require_admin(req, db)) return json_error(403, "Требуются права администратора");

        crow::json::wvalue res;
        const auto creds = load_creds(db, key_hex);
        if (!creds) return json_error(400, "Камера не настроена");

        const auto& c = *creds;
        if (c.ip.empty()) {
            res["onvif"] = false;
            res["error"] = "ONVIF недоступен — не задан IP-адрес камеры";
            return crow::response(200, res);
        }
        OnvifClient onvif(c.ip, c.port, c.user, c.pass);

        std::vector<OnvifProfile> profiles;
        VideoEncoderConfig cfg;
        if (!onvif.get_profiles(profiles)) {
            res["onvif"] = false;
            res["error"] = onvif.rejected() ? "Камера не принимает логин или пароль, проверьте их на вкладке «Камера»"
                                            : "Камера не отвечает по ONVIF, удалённая настройка видео недоступна";
            return crow::response(200, res);
        }
        const auto profile = recording_profile(onvif, profiles, saved_url(db, key_hex, false));
        if (!profile || !onvif.get_video_encoder_config(profile->token, cfg)) {
            res["onvif"] = false;
            res["error"] = profile ? "Камера не отдаёт конфигурацию видеокодировщика"
                                   : "Не удалось найти профиль ONVIF для потока записи";
            return crow::response(200, res);
        }

        res["onvif"] = true;
        res["profile"] = profile->name;
        res["config"]["encoding"] = cfg.encoding;
        res["config"]["width"] = cfg.width;
        res["config"]["height"] = cfg.height;
        res["config"]["fps"] = cfg.fps;
        res["config"]["bitrate_kbps"] = cfg.bitrate_kbps;
        res["config"]["quality"] = cfg.quality;

        VideoEncoderOptions opts;
        if (onvif.get_video_encoder_options(profile->token, cfg.token, cfg.encoding, opts)) {
            std::vector<crow::json::wvalue> res_list;
            for (const auto& [w, h] : opts.resolutions) {
                crow::json::wvalue item;
                item["width"] = w;
                item["height"] = h;
                res_list.push_back(std::move(item));
            }
            res["options"]["resolutions"] = std::move(res_list);
            res["options"]["fps_min"] = opts.fps_min;
            res["options"]["fps_max"] = opts.fps_max;
            res["options"]["bitrate_min"] = opts.bitrate_min;
            res["options"]["bitrate_max"] = opts.bitrate_max;
        }
        return crow::response(200, res);
    });

    // PATCH /api/camera/video {width, height, fps, bitrate_kbps} — изменение (ADMIN)
    // ТЗ §29: успех показываем только если камера ФАКТИЧЕСКИ приняла значения.
    CROW_ROUTE(app, "/api/camera/video").methods(crow::HTTPMethod::PATCH)(
        [&db, &key_hex, &reload_streams](const crow::request& req) {
            if (!auth::require_admin(req, db)) return json_error(403, "Требуются права администратора");

            const auto body = json_object(req);
            if (!body) return json_error(400, "Некорректный JSON");

            // H5: типы проверяются до использования
            std::optional<int> v_w, v_h, v_fps, v_br;
            try {
                if (body.has("width"))        v_w = static_cast<int>(body["width"].i());
                if (body.has("height"))       v_h = static_cast<int>(body["height"].i());
                if (body.has("fps"))          v_fps = static_cast<int>(body["fps"].i());
                if (body.has("bitrate_kbps")) v_br = static_cast<int>(body["bitrate_kbps"].i());
            } catch (const std::exception&) {
                return json_error(400, "Неверный тип значения (width/height/fps/bitrate_kbps)");
            }

            const auto creds = load_creds(db, key_hex);
            if (!creds) return json_error(400, "Камера не настроена");

            const auto& c = *creds;
            if (c.ip.empty())
                return json_error(400, "ONVIF недоступен — не задан IP-адрес камеры");
            OnvifClient onvif(c.ip, c.port, c.user, c.pass);

            std::vector<OnvifProfile> profiles;
            if (!onvif.get_profiles(profiles))
                return json_error(400, "Камера не отвечает по ONVIF");

            // полная текущая конфигурация — Set требует вернуть её целиком
            VideoEncoderConfig cfg;
            const auto profile = recording_profile(onvif, profiles, saved_url(db, key_hex, false));
            if (!profile) return json_error(400, "Не удалось найти профиль ONVIF для потока записи");
            if (!onvif.get_video_encoder_config(profile->token, cfg))
                return json_error(400, "Камера не отдаёт конфигурацию видеокодировщика");

            const int new_w = v_w.value_or(cfg.width);
            const int new_h = v_h.value_or(cfg.height);
            const int new_fps = v_fps.value_or(cfg.fps);
            const int new_br = v_br.value_or(cfg.bitrate_kbps);
            // базовая sanity-валидация даже без опций камеры
            if (new_w < 0 || new_h < 0 || new_fps < 0 || new_br < 0)
                return json_error(400, "Значения не могут быть отрицательными");
            if ((v_fps && !new_fps && cfg.fps) || (v_br && !new_br && cfg.bitrate_kbps))
                return json_error(400, "Укажите FPS и битрейт больше нуля");

            // валидация по опциям камеры, если она их отдаёт
            VideoEncoderOptions opts;
            if (onvif.get_video_encoder_options(profile->token, cfg.token, cfg.encoding, opts)) {
                if ((v_w || v_h) && !opts.resolutions.empty()) {
                    bool ok = false;
                    for (const auto& [w, h] : opts.resolutions)
                        if (w == new_w && h == new_h) { ok = true; break; }
                    if (!ok) return json_error(400, "Разрешение не поддерживается камерой");
                }
                if (v_fps && opts.fps_max > 0 && (new_fps < opts.fps_min || new_fps > opts.fps_max))
                    return json_error(400, "FPS вне диапазона камеры");
                if (v_br && opts.bitrate_max > 0 && (new_br < opts.bitrate_min || new_br > opts.bitrate_max))
                    return json_error(400, "Битрейт вне диапазона камеры");
            }

            const VideoEncoderConfig before = cfg;
            cfg.width = new_w; cfg.height = new_h; cfg.fps = new_fps; cfg.bitrate_kbps = new_br;
            if (!onvif.set_video_encoder_config(cfg))
                return json_error(400, "Не поддерживается камерой");

            // После Set камера может ненадолго перезапустить кодировщик
            VideoEncoderConfig verify;
            bool confirmed = false;
            for (int attempt = 0; attempt < 3 && !confirmed; ++attempt) {
                if (attempt) std::this_thread::sleep_for(std::chrono::seconds(1));
                confirmed = onvif.get_video_encoder_config(profile->token, verify);
            }
            if (confirmed &&
                (verify.width != new_w || verify.height != new_h ||
                 (new_fps > 0 && verify.fps != new_fps) ||
                 (new_br > 0 && verify.bitrate_kbps != new_br))) {
                spdlog::warn("camera accepted Set but values differ: {}x{} fps={} br={}",
                             verify.width, verify.height, verify.fps, verify.bitrate_kbps);
                if (verify.width == before.width && verify.height == before.height && verify.fps == before.fps &&
                    verify.bitrate_kbps == before.bitrate_kbps)
                    return json_error(400, "Камера не применила значения");
                reload_streams();  // что-то всё же сменилось, и заголовок потока уже другой
                return json_error(400, "Камера применила не всё. Сейчас на ней " + std::to_string(verify.width) + "x" +
                                       std::to_string(verify.height) + ", " + std::to_string(verify.fps) + " fps, " +
                                       std::to_string(verify.bitrate_kbps) + " кбит/с");
            }

            spdlog::info("admin: камера приняла настройки видео: {}x{} fps={} bitrate={}, проверено={}",
                         new_w, new_h, new_fps, new_br, confirmed);
            // разрешение/частота сменились — всем потребителям нужен новый заголовок потока
            reload_streams();
            crow::json::wvalue res;
            res["ok"] = true;
            res["confirmed"] = confirmed;
            const auto& result = confirmed ? verify : cfg;
            res["config"]["width"] = result.width;
            res["config"]["height"] = result.height;
            res["config"]["fps"] = result.fps;
            res["config"]["bitrate_kbps"] = result.bitrate_kbps;
            return crow::response(200, res);
        });
}

}  // namespace api

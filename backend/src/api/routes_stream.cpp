// Stream API (ТЗ §12-15): live HLS, архивные HLS-сессии, экспорт/скачивание MP4.
// Скачивание — через X-Accel-Redirect: nginx отдаёт файл с Range support (ТЗ §15).
#include "routes.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <random>
#include <utility>
#include <vector>

#include "../auth/session.hpp"
#include "../exporter/exporter.hpp"
#include "../media/archive_range.hpp"
#include "../media/codecs.hpp"
#include "../recorder/segment_recorder.hpp"
#include "common.hpp"

namespace api {
namespace {

constexpr double kMaxSessionSec = 2 * 3600;
// Обычная камера пишет столько за десять минут, а 4K за две-три. Готовить больше за раз
// значит заставлять ждать: на слабой машине 10 минут 4K собирались 9 секунд
constexpr long long kMaxSessionBytes = 300LL * 1024 * 1024;

// Потоков для запросов всего семь (см. main.cpp), и встал бы весь сайт, если бы все они
// ждали диска: он бывает занят, а бывает и зависшим. Любое обращение к архиву проходит здесь
class ArchiveSlot {
public:
    explicit ArchiveSlot(const SegmentRecorder& recorder) : stuck_(recorder.disk_stuck()), index_(++used_) {}
    ~ArchiveSlot() { --used_; }
    ArchiveSlot(const ArchiveSlot&) = delete;
    ArchiveSlot& operator=(const ArchiveSlot&) = delete;

    bool ok() const { return !stuck_ && index_ <= kMax; }
    crow::response error() const {
        return json_error(503, stuck_ ? "Диск с архивом не отвечает, проверьте, исправен ли он"
                                      : "Сервер занят другими видео, попробуйте через несколько секунд");
    }

private:
    static constexpr int kMax = 4;
    static inline std::atomic<int> used_{0};
    const bool stuck_;
    const int index_;
};

// Плейлист или кусок видео
crow::response serve_file(const std::string& dir, const std::string& file) {
    auto res = file_response(dir, file);
    if (res.code != 200) return res;

    if (file.ends_with(".m3u8")) {
        res.set_header("Content-Type", "application/vnd.apple.mpegurl");
        res.set_header("Cache-Control", "no-cache");  // live-плейлист не кэшируем
    } else if (file.ends_with(".ts")) {
        res.set_header("Content-Type", "video/mp2t");
        res.set_header("Cache-Control", "private, max-age=3600");
    } else if (file.ends_with(".mp4") || file.ends_with(".m4s")) {
        res.set_header("Content-Type", "video/mp4");
        res.set_header("Cache-Control", "no-cache");  // init.mp4 меняется вместе с камерой
    }
    return res;
}

// Архив открывают несколько человек сразу, а место проверяется до записи: считаем и те
// копии, которые ещё только пишутся
class PendingBytes {
public:
    explicit PendingBytes(long long bytes) : bytes_(bytes) { total_ += bytes_; }
    ~PendingBytes() { total_ -= bytes_; }
    PendingBytes(const PendingBytes&) = delete;
    PendingBytes& operator=(const PendingBytes&) = delete;
    long long total() const { return total_; }

private:
    static inline std::atomic<long long> total_{0};
    const long long bytes_;
};

// Копии для просмотра могут лежать на одном диске с базой (архив на отдельном), и
// заполнить его нельзя. Если тесно, убираем старые копии, их уже досмотрели
bool make_room(const std::string& hls_path, long long need) {
    namespace fs = std::filesystem;
    if (media::has_space(hls_path, need)) return true;
    std::vector<std::pair<fs::file_time_type, fs::path>> old;
    std::error_code ec;
    const auto fresh = fs::file_time_type::clock::now() - std::chrono::minutes(15);
    for (const auto& entry : fs::directory_iterator(hls_path, ec)) {
        std::error_code ec2;
        const auto t = entry.last_write_time(ec2);
        if (!ec2 && t < fresh) old.emplace_back(t, entry.path());
    }
    std::sort(old.begin(), old.end());
    for (const auto& [time, path] : old) {
        std::error_code ec2;
        fs::remove_all(path, ec2);
        if (media::has_space(hls_path, need)) return true;
    }
    return false;
}

std::string random_token() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<std::uint64_t> dist;
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(dist(gen)));
    return buf;
}

}  // namespace

void register_stream_routes(crow::SimpleApp& app, db::Database& db, Exporter& exporter,
                            const SegmentRecorder& recorder, const std::string& live_path, const std::string& hls_path,
                            const std::string& recordings_path) {
    // GET /stream/live/<file> — live HLS (index.m3u8 + сегменты)
    CROW_ROUTE(app, "/stream/live/<string>")
    ([&db, &live_path](const crow::request& req, const std::string& file) {
        if (!auth::require_user(req, db)) return crow::response(401);
        return serve_file(live_path, file);
    });

    // GET /stream/archive/<token>/<file> — архивная HLS-сессия
    CROW_ROUTE(app, "/stream/archive/<string>/<string>")
    ([&db, &hls_path](const crow::request& req, const std::string& token, const std::string& file) {
        if (!auth::require_user(req, db)) return crow::response(401);
        if (token.find("..") != std::string::npos || token.find('/') != std::string::npos)
            return crow::response(400);
        const auto dir = std::filesystem::path(hls_path) / token;
        auto res = serve_file(dir.generic_string(), file);
        // копию смотрят, значит, она свежая: иначе её убирали бы из-под зрителя, пока другой
        // листает архив
        std::error_code ec;
        if (res.code == 200) std::filesystem::last_write_time(dir, std::filesystem::file_time_type::clock::now(), ec);
        return res;
    });

    // GET /api/recordings?from=<мс>&to=<мс> — сегменты, пересекающие период.
    // ?date=YYYY-MM-DD — то же за сутки UTC (для скриптов)
    CROW_ROUTE(app, "/api/recordings")([&db](const crow::request& req) {
        if (!auth::require_user(req, db)) return json_error(401, "Нет авторизации");

        const auto range = period(req);
        if (!range && (req.url_params.get("from") || req.url_params.get("to")))
            return json_error(400, "Некорректный период времени");
        const char* date = req.url_params.get("date");
        if (!range && !date) return json_error(400, "Укажите период from/to или дату (ГГГГ-ММ-ДД)");
        if (!range && !valid_date_str(date)) return json_error(400, "Некорректный формат даты");

        try {
            return db.tx([&](pqxx::work& w) {
                const std::string cols = "SELECT id, " + iso("started_at") + ", " + iso("ended_at") +
                                         ", file_size FROM recordings WHERE camera_id=1 AND ";
                const auto r =
                    range ? w.exec_params(cols + "started_at < to_timestamp($2) "
                                                 "AND COALESCE(ended_at, now()) > to_timestamp($1) "
                                                 "ORDER BY recordings.started_at",
                                          range->first, range->second)
                          : w.exec_params(cols + "started_at < $1::date + 1 AND COALESCE(ended_at, now()) > $1::date "
                                                 "ORDER BY recordings.started_at",
                                          std::string(date));
                std::vector<crow::json::wvalue> list;
                for (const auto& row : r) {
                    crow::json::wvalue seg;
                    seg["id"] = row["id"].as<long long>();
                    seg["started_at"] = row["started_at"].as<std::string>();
                    if (!row["ended_at"].is_null()) seg["ended_at"] = row["ended_at"].as<std::string>();
                    if (!row["file_size"].is_null()) seg["file_size"] = row["file_size"].as<long long>();
                    list.push_back(std::move(seg));
                }
                crow::json::wvalue res;
                res["recordings"] = std::move(list);
                return crow::response(200, res);
            });
        } catch (const pqxx::broken_connection&) {
            throw;
        } catch (const std::exception& e) {
            spdlog::error("GET /api/recordings failed: {}", e.what());
            return json_error(500, "Внутренняя ошибка сервера");
        }
    });

    // POST /api/archive/session {start, end} — HLS-плейлист периода (ТЗ §73.2).
    // ISO 8601: "2026-09-30T18:30:00+03:00". Ответ: url и parts — какому моменту
    // реального времени (at, мс) соответствует секунда плеера (offset).
    // next — с какого момента просить следующий кусок, если период оборван
    // сменой формата (кодек, разрешение, звук)
    CROW_ROUTE(app, "/api/archive/session").methods(crow::HTTPMethod::POST)(
        [&db, &hls_path, &recordings_path, &recorder](const crow::request& req) {
            if (!auth::require_user(req, db)) return json_error(401, "Нет авторизации");

            const auto body = json_object(req);
            if (!body || !body.has("start") || !body.has("end"))
                return json_error(400, "Укажите начало и конец периода");

            std::string start, end;
            try {
                start = body["start"].s();
                end = body["end"].s();
            } catch (const std::exception&) {
                return json_error(400, "Некорректные данные");
            }

            const ArchiveSlot slot(recorder);
            if (!slot.ok()) return slot.error();

            // Видео может начаться раньше запроса, с предыдущего опорного кадра
            const double seconds = db.tx([&](pqxx::work& w) {
                return w.exec_params("SELECT EXTRACT(EPOCH FROM $2::timestamptz - $1::timestamptz)",
                                     start, end)[0][0].as<double>();
            });
            if (seconds <= 0) return json_error(400, "Конец периода должен быть позже начала");
            if (seconds > kMaxSessionSec)
                return json_error(400, "Период для просмотра слишком длинный (максимум 2 часа)");

            media::ArchiveRange range;
            try {
                range = media::find_range(db, recordings_path, start, end);
            } catch (const std::invalid_argument& e) {
                return json_error(400, e.what());
            } catch (const pqxx::broken_connection&) {
                throw;
            } catch (const std::exception& e) {
                spdlog::error("archive session failed: {}", e.what());
                return json_error(500, "Внутренняя ошибка сервера");
            }
            if (range.parts.empty()) return json_error(404, "Записи за этот период не найдены");
            if (!media::browser_plays(range.codec))
                return json_error(400, "Записи в формате " + media::codec_title(range.codec) +
                                           " браузер не играет, их можно только скачать");
            range.limit_bytes(kMaxSessionBytes);

            const PendingBytes pending(range.bytes());
            if (!make_room(hls_path, pending.total())) {
                spdlog::error("archive session: мало места в {}", hls_path);
                return json_error(503, "На сервере кончилось место на диске, просмотр архива недоступен");
            }

            const std::string token = random_token();
            const auto dir = std::filesystem::path(hls_path) / token;
            const std::string playlist = (dir / "index.m3u8").generic_string();
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);

            // потолок 60 с: stream copy быстрый, а зависший процесс не должен
            // навсегда занять HTTP-поток
            std::vector<std::string> hls = {"-f", "hls", "-hls_time", "4", "-hls_playlist_type", "vod"};
            // H.265 в MPEG-TS Safari не играет, только в fMP4
            if (range.codec == "hevc") hls.insert(hls.end(), {"-hls_segment_type", "fmp4"});
            hls.push_back(playlist);
            if (!media::render(range, (dir / "list.txt").generic_string(), hls, 60, "archive session") ||
                !std::filesystem::exists(playlist, ec)) {
                std::filesystem::remove_all(dir, ec);
                return json_error(500, "Не удалось подготовить запись");
            }

            crow::json::wvalue res;
            res["url"] = "/stream/archive/" + token + "/index.m3u8";
            std::vector<crow::json::wvalue> parts;
            double offset = 0;
            for (const auto& p : range.parts) {
                crow::json::wvalue item;
                item["at"] = static_cast<std::int64_t>(p.wall_start * 1000);
                item["offset"] = offset;
                item["duration"] = p.out - p.in;
                offset += p.out - p.in;
                parts.push_back(std::move(item));
            }
            res["parts"] = std::move(parts);
            if (range.next_wall > 0) res["next"] = static_cast<std::int64_t>(range.next_wall * 1000);
            return crow::response(200, res);
        });

    // POST /api/export {start, end} — задача на скачивание MP4 (ТЗ §15).
    // next — как у архива: файл кончается на смене формата, остальное просить отсюда
    CROW_ROUTE(app, "/api/export").methods(crow::HTTPMethod::POST)(
        [&db, &exporter, &recorder](const crow::request& req) {
            if (!auth::require_user(req, db)) return json_error(401, "Нет авторизации");
            const ArchiveSlot slot(recorder);
            if (!slot.ok()) return slot.error();

            const auto body = json_object(req);
            if (!body || !body.has("start") || !body.has("end"))
                return json_error(400, "Укажите начало и конец периода");

            std::string start, end;
            try {
                start = body["start"].s();
                end = body["end"].s();
            } catch (const std::exception&) {
                return json_error(400, "Некорректные данные");
            }
            if (start.empty() || end.empty())
                return json_error(400, "Некорректный период времени");

            try {
                const auto [id, next] = exporter.create(start, end);
                spdlog::info("export #{} создан: {} .. {}", id, start, end);
                crow::json::wvalue res;
                res["id"] = id;
                res["status"] = "QUEUED";
                if (next > 0) res["next"] = static_cast<std::int64_t>(next * 1000);
                return crow::response(200, res);
            } catch (const std::invalid_argument& e) {
                return json_error(400, e.what());
            }
        });

    // GET /api/export/:id — статус задачи
    CROW_ROUTE(app, "/api/export/<int>")
    ([&db, &exporter](const crow::request& req, int id) {
        if (!auth::require_user(req, db)) return json_error(401, "Нет авторизации");
        const auto info = exporter.get(id);
        if (!info) return json_error(404, "Не найдено");
        crow::json::wvalue res;
        res["id"] = info->id;
        res["status"] = info->status;
        res["start_time"] = info->start_time;
        res["end_time"] = info->end_time;
        if (info->status == "READY")
            res["download_url"] = "/api/export/" + std::to_string(info->id) + "/download";
        return crow::response(200, res);
    });

    // GET /api/export/:id/download — скачивание через nginx (X-Accel-Redirect).
    // nginx отдаёт файл с поддержкой Range Requests (ТЗ §15).
    CROW_ROUTE(app, "/api/export/<int>/download")
    ([&db, &exporter](const crow::request& req, int id) {
        if (!auth::require_user(req, db)) return json_error(401, "Нет авторизации");
        const auto info = exporter.get(id);
        if (!info || info->status != "READY" || info->file_name.empty())
            return json_error(404, "Файл ещё не готов");

        crow::response res(200);
        res.set_header("X-Accel-Redirect", "/internal/exports/" + info->file_name);
        res.set_header("Content-Type", "video/mp4");
        res.set_header("Content-Disposition",
                       "attachment; filename=\"homenvr_" + std::to_string(id) + ".mp4\"");
        return res;
    });
}

}  // namespace api

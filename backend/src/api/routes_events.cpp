// Events API (ТЗ §24, §40): список событий движения + thumbnails.
#include "routes.hpp"

#include <spdlog/spdlog.h>

#include <filesystem>
#include <fstream>

#include "../auth/session.hpp"
#include "common.hpp"

namespace api {
void register_events_routes(crow::SimpleApp& app, db::Database& db,
                            const std::string& thumbnails_path) {
    // GET /api/events?from=<мс>&to=<мс> — события за период; ?date=YYYY-MM-DD —
    // за сутки UTC; без параметров — последние 50
    CROW_ROUTE(app, "/api/events")([&db](const crow::request& req) {
        if (!auth::require_user(req, db)) return json_error(401, "Нет авторизации");

        const auto range = period(req);
        const char* date = req.url_params.get("date");
        if (!range && date && !valid_date_str(date)) return json_error(400, "Некорректный формат даты");
        try {
            return db.tx([&](pqxx::work& w) {
                const std::string cols = "SELECT id, " + iso("started_at") + ", " + iso("ended_at") +
                                         ", motion_score, thumbnail_path FROM motion_events WHERE camera_id=1 ";
                pqxx::result r;
                if (range)
                    r = w.exec_params(cols + "AND started_at >= to_timestamp($1) AND started_at < to_timestamp($2) "
                                             "ORDER BY motion_events.started_at DESC",
                                      range->first, range->second);
                else if (date)
                    r = w.exec_params(cols + "AND started_at::date = $1::date ORDER BY motion_events.started_at DESC",
                                      std::string(date));
                else
                    r = w.exec(cols + "ORDER BY motion_events.started_at DESC LIMIT 50");

                std::vector<crow::json::wvalue> list;
                for (const auto& row : r) {
                    crow::json::wvalue e;
                    e["id"] = row["id"].as<long long>();
                    e["started_at"] = row["started_at"].as<std::string>();
                    if (!row["ended_at"].is_null()) e["ended_at"] = row["ended_at"].as<std::string>();
                    if (!row["motion_score"].is_null()) e["score"] = row["motion_score"].as<double>();
                    if (!row["thumbnail_path"].is_null())
                        e["thumbnail"] = "/api/thumbnails/" + row["thumbnail_path"].as<std::string>();
                    list.push_back(std::move(e));
                }
                crow::json::wvalue res;
                res["events"] = std::move(list);
                return crow::response(200, res);
            });
        } catch (const std::exception& e) {
            spdlog::error("GET /api/events failed: {}", e.what());
            return json_error(500, "Внутренняя ошибка сервера");
        }
    });

    // GET /api/thumbnails/<file> — JPEG события (авторизация обязательна)
    CROW_ROUTE(app, "/api/thumbnails/<string>")
    ([&db, &thumbnails_path](const crow::request& req, const std::string& file) {
        if (!auth::require_user(req, db)) return crow::response(401);

        // защита от path traversal
        if (file.find("..") != std::string::npos || file.find('/') != std::string::npos)
            return crow::response(400);

        const auto path = std::filesystem::path(thumbnails_path) / file;
        std::ifstream f(path, std::ios::binary);
        if (!f) return crow::response(404);

        std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        crow::response res(200, body);
        res.set_header("Content-Type", "image/jpeg");
        res.set_header("Cache-Control", "private, max-age=3600");
        return res;
    });
}

}  // namespace api

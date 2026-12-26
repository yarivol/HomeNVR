// Setup wizard (ТЗ §73.5): доступен ТОЛЬКО пока в системе нет ни одного пользователя.
// После создания админа wizard закрывается навсегда.
#include "routes.hpp"

#include <spdlog/spdlog.h>

#include <optional>
#include <string>

#include "../auth/password_hash.hpp"
#include "../common/crypto.hpp"
#include "../common/live_config.hpp"
#include "../camera/discovery.hpp"
#include "../camera/rtsp_url.hpp"
#include "common.hpp"

namespace api {
namespace {

bool has_users(db::Database& db) {
    return db.tx([](pqxx::work& w) {
        return !w.exec("SELECT 1 FROM users LIMIT 1").empty();
    });
}

}  // namespace

void register_setup_routes(crow::SimpleApp& app, db::Database& db, const std::string& key_hex,
                           LiveConfig& settings) {
    // GET /api/setup/status — нужен frontend'у, чтобы показать wizard
    CROW_ROUTE(app, "/api/setup/status")([&db] {
        crow::json::wvalue res;
        res["completed"] = has_users(db);
        return crow::response(200, res);
    });

    // POST /api/setup {username, password, camera: {name, ip, onvif_port, username, password, rtsp_url, rtsp_sub_url}}
    CROW_ROUTE(app, "/api/setup").methods(crow::HTTPMethod::POST)(
        [&db, &key_hex, &settings](const crow::request& req) {
            if (has_users(db))
                return json_error(403, "Система уже настроена");

            const auto body = json_object(req);
            if (!body || !body.has("username") || !body.has("password"))
                return json_error(400, "Укажите имя пользователя и пароль");

            const std::string username = [&] {
                try { return clean_username(body["username"].s()); }
                catch (const std::exception&) { return std::string(); }
            }();
            const std::string password = [&] {
                try { return std::string(body["password"].s()); }
                catch (const std::exception&) { return std::string(); }
            }();
            if (username.empty())
                return json_error(400, "Некорректное имя пользователя");

            // H5: все обращения к вложенным полям camera — только через
            // проверяемые чтения, исключение из .s()/.i() не покидает handler
            std::optional<std::string> c_name, c_ip, c_user, c_pass, c_rtsp, c_rtsp_sub;
            int c_port = 80;
            try {
                if (body.has("camera")) {
                    const auto& c = body["camera"];
                    c_name  = std::string(c["name"].s());
                    c_ip    = std::string(c["ip"].s());
                    if (!c.has("onvif_port")) return json_error(400, kPortError);
                    c_port = onvif_port(c["onvif_port"]);
                    if (!c_port) return json_error(400, kPortError);
                    c_user  = std::string(c["username"].s());
                    c_pass  = std::string(c["password"].s());
                    if (c.has("rtsp_url") && !std::string(c["rtsp_url"].s()).empty()) {
                        c_rtsp = std::string(c["rtsp_url"].s());
                        if (!rtsp::valid_url(*c_rtsp))
                            return json_error(400, "RTSP URL должен начинаться с rtsp://");
                    }
                    if (c.has("rtsp_sub_url") && !std::string(c["rtsp_sub_url"].s()).empty()) {
                        c_rtsp_sub = std::string(c["rtsp_sub_url"].s());
                        if (!rtsp::valid_url(*c_rtsp_sub))
                            return json_error(400, "RTSP URL должен начинаться с rtsp://");
                    }
                }
            } catch (const std::exception&) {
                return json_error(400, "Некорректные данные камеры");
            }

            std::string hash;
            try {
                hash = auth::hash_password(password);
            } catch (const std::invalid_argument& e) {
                return json_error(400, e.what());
            } catch (const std::exception&) {
                return json_error(400, "Некорректный пароль");
            }

            try {
                bool created = false;
                settings.change([&](pqxx::work& w) {
                    // два запроса одновременно: проверка выше пропустила бы оба
                    created = w.exec("SELECT 1 FROM users LIMIT 1").empty();
                    if (!created) return;
                    const auto role = w.exec("SELECT id FROM roles WHERE name = 'ADMIN'");
                    w.exec_params("INSERT INTO users (username, password_hash, role_id) VALUES ($1, $2, $3)",
                                  username, hash, role[0]["id"].as<int>());

                    // Камера — опционально на шаге wizard
                    if (c_name.has_value()) {
                        w.exec_params(
                            "INSERT INTO camera (id, name, ip_address, onvif_port, username, password_encrypted) "
                            "VALUES (1, $1, $2, $3, $4, $5) "
                            "ON CONFLICT (id) DO UPDATE SET name=$1, ip_address=$2, onvif_port=$3, "
                            "username=$4, password_encrypted=$5, updated_at=now()",
                            *c_name, *c_ip, c_port, *c_user,
                            crypto::encrypt(*c_pass, key_hex));

                        // RTSP URL'ы — зашифрованы, наружу не отдаются (ТЗ §39)
                        if (c_rtsp.has_value()) discovery::save_url(w, key_hex, false, *c_rtsp);
                        if (c_rtsp_sub.has_value()) discovery::save_url(w, key_hex, true, *c_rtsp_sub);
                    }
                    w.exec("UPDATE system_settings SET value = 'true', updated_at = now() "
                           "WHERE key = 'setup_completed'");
                });
                if (!created) return json_error(403, "Система уже настроена");
            } catch (const pqxx::broken_connection&) {
                throw;
            } catch (const std::exception& e) {
                spdlog::error("POST /api/setup failed: {}", e.what());
                return json_error(500, "Внутренняя ошибка сервера");
            }

            spdlog::info("setup completed, admin '{}' created", username);
            crow::json::wvalue res;
            res["ok"] = true;

            // адрес потока не указан — ищем его сами через ONVIF. Неудача не
            // отменяет настройку: камеру можно донастроить в админке
            if (c_name.has_value() && !c_rtsp.has_value()) {
                bool found = false;
                try {
                    const auto before = db.tx(discovery::snapshot);
                    const auto streams =
                        discovery::find_streams(*c_ip, c_port, *c_user, *c_pass);
                    settings.change([&](pqxx::work& w) {
                        if (discovery::snapshot(w) != before) return;  // камеру уже настроили с другого устройства
                        discovery::save(w, key_hex, streams, c_rtsp_sub.has_value());
                        found = streams.main.has_value();
                    });
                } catch (const std::exception& e) {
                    // и при сбое базы: администратор уже создан, а с ошибкой мастер предложил
                    // бы повторить и получил бы отказ «Система уже настроена»
                    spdlog::error("setup: camera discovery failed: {}", e.what());
                }
                res["camera_found"] = found;
            }
            return crow::response(200, res);
        });
}

}  // namespace api

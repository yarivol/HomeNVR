// Auth API: login / logout / me (ТЗ §42).
// Защита от перебора: после 5 неудачных попыток — блокировка на 60 сек.
#include "routes.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <unordered_map>

#include "../auth/password_hash.hpp"
#include "../auth/session.hpp"
#include "common.hpp"

namespace api {
namespace {

// Простой rate limiter по IP (в памяти процесса)
struct LoginAttempts {
    int fails = 0;
    std::chrono::steady_clock::time_point locked_until{};
};

std::mutex g_limiter_mutex;
std::unordered_map<std::string, LoginAttempts> g_attempts;

// M9 аудита: при отсутствии пользователя argon2-verify не выполнялся —
// разница времени ответа (~100 мс vs <1 мс) позволяла энумерировать имена.
// Хеш-пустышка выравнивает timing (считается один раз, лениво).
const std::string& dummy_hash() {
    static const std::string h = auth::hash_password("timing-equalizer-dummy");
    return h;
}

// чистим протухшие записи, чтобы карта не росла бесконечно
// (злопыхатель мог бы спамить неудачными логинами с разных поддельных IP)
void purge_expired() {
    // вызывается под g_limiter_mutex
    if (g_attempts.size() < 1000) return;
    const auto now = std::chrono::steady_clock::now();
    for (auto it = g_attempts.begin(); it != g_attempts.end();) {
        if (now >= it->second.locked_until)
            it = g_attempts.erase(it);
        else
            ++it;
    }
}

bool is_locked(const std::string& ip) {
    std::lock_guard lock(g_limiter_mutex);
    auto it = g_attempts.find(ip);
    return it != g_attempts.end() &&
           std::chrono::steady_clock::now() < it->second.locked_until;
}

void register_fail(const std::string& ip) {
    std::lock_guard lock(g_limiter_mutex);
    purge_expired();
    auto& a = g_attempts[ip];
    if (++a.fails >= 5) {
        a.fails = 0;
        a.locked_until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        spdlog::warn("login rate limit triggered");
    }
}

void clear_fails(const std::string& ip) {
    std::lock_guard lock(g_limiter_mutex);
    g_attempts.erase(ip);
}

}  // namespace

void register_auth_routes(crow::SimpleApp& app, db::Database& db) {
    // POST /api/auth/login {username, password}
    CROW_ROUTE(app, "/api/auth/login").methods(crow::HTTPMethod::POST)([&db](const crow::request& req) {
        const std::string ip = req.get_header_value("X-Real-IP");
        if (is_locked(ip))
            return json_error(429, "Слишком много попыток. Попробуйте позже.");

        const auto body = json_object(req);
        if (!body || !body.has("username") || !body.has("password"))
            return json_error(400, "Укажите имя пользователя и пароль");

        // H5: доступ к полям только с проверкой типа — исключение из .s()
        // не должно покидать handler
        std::string username, password;
        try {
            username = body["username"].s();
            password = body["password"].s();
        } catch (const std::exception&) {
            return json_error(400, "Некорректные данные");
        }
        if (username.size() > 256 || password.size() > auth::kMaxPasswordBytes)
            return json_error(400, "Некорректные данные");

        // ищем пользователя
        auto user = db.tx([&](pqxx::work& w) -> std::optional<std::tuple<int, std::string, bool>> {
            // пробел в конце добавляет автоподстановка на телефоне
            const auto r = w.exec_params(
                "SELECT id, password_hash, enabled FROM users WHERE username IN ($1, btrim($1)) "
                "ORDER BY username = $1 DESC LIMIT 1", username);
            if (r.empty()) return std::nullopt;
            return std::make_tuple(r[0]["id"].as<int>(),
                                   r[0]["password_hash"].as<std::string>(),
                                   r[0]["enabled"].as<bool>());
        });

        std::string token;  // пусто — войти нельзя
        if (user && std::get<2>(*user)) {
            if (auth::verify_password(std::get<1>(*user), password))
                token = auth::create_session(db, std::get<0>(*user), std::get<1>(*user));
        } else {
            auth::verify_password(dummy_hash(), password);  // выравниваем timing (M9)
        }

        if (token.empty()) {
            register_fail(ip);
            // имя пришло снаружи: перевод строки в нём подделал бы запись в логе
            std::string shown = username;
            std::replace_if(shown.begin(), shown.end(), [](unsigned char ch) { return ch < 32 || ch == 127; }, '?');
            spdlog::warn("login failed for user '{}'", shown);
            return json_error(401, "Неверный логин или пароль");
        }

        clear_fails(ip);
        spdlog::info("user '{}' logged in", username);

        crow::json::wvalue res;
        res["ok"] = true;
        crow::response resp(200, res);
        resp.add_header("Set-Cookie", auth::session_cookie(token, auth::kSessionTtlSec));
        return resp;
    });

    // POST /api/auth/logout
    CROW_ROUTE(app, "/api/auth/logout").methods(crow::HTTPMethod::POST)([&db](const crow::request& req) {
        auth::destroy_session(db, auth::extract_token(req));
        crow::json::wvalue res;
        res["ok"] = true;
        crow::response resp(200, res);
        resp.add_header("Set-Cookie", auth::clear_session_cookie());
        return resp;
    });

    // GET /api/auth/me
    CROW_ROUTE(app, "/api/auth/me")([&db](const crow::request& req) {
        const auto user = auth::authenticate(req, db);
        if (!user) return json_error(401, "Нет авторизации");
        crow::json::wvalue res;
        res["id"] = user->id;
        res["username"] = user->username;
        res["role"] = user->role;
        return crow::response(200, res);
    });
}

}  // namespace api

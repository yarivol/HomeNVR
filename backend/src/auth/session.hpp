#pragma once
// Сессии и проверка доступа (ТЗ §42, §67).
// Cookie: HttpOnly + SameSite=Lax. Флаг Secure добавится при включении HTTPS (ТЗ §73.6).
#include <crow.h>

#include <optional>
#include <stdexcept>
#include <string>

#include "../db/database.hpp"

namespace auth {

// Время жизни сессии: 7 дней (ТЗ §73.8). Одно место — используется и для
// expires_at в БД, и для Max-Age cookie.
inline constexpr int kSessionTtlSec = 7 * 24 * 3600;

struct AuthUser {
    int id;
    std::string username;
    std::string role;  // "USER" | "ADMIN"
};

// Токен из cookie "homenvr_session"; пусто — нет или не похож на UUID
std::string extract_token(const crow::request& req);

// Создаёт сессию, возвращает токен (uuid). Пусто: пока сверяли пароль, его сменили
// или человека отключили
std::string create_session(db::Database& db, int user_id, const std::string& password_hash);

// Удаляет сессию
void destroy_session(db::Database& db, const std::string& token);

// Чья это сессия. nullopt — её нет, она кончилась или человека отключили
std::optional<AuthUser> session_user(db::Database& db, const std::string& token);

// Достаёт пользователя из cookie "homenvr_session". nullopt — не авторизован.
std::optional<AuthUser> authenticate(const crow::request& req, db::Database& db);

// Сессии нет или она кончилась. Общий обработчик ошибок превращает это в 401
struct Unauthorized : std::runtime_error {
    Unauthorized() : std::runtime_error("Нет авторизации") {}
};

// Проверка доступа в начале handler'а: nullopt — доступа нет.
std::optional<AuthUser> require_user(const crow::request& req, db::Database& db);
// Без сессии бросает Unauthorized: ответ «нужны права администратора» оставлял бы человека
// с истёкшим входом на мёртвой странице, а по 401 интерфейс отправляет его войти заново
std::optional<AuthUser> require_admin(const crow::request& req, db::Database& db);

// Заголовок Set-Cookie для установки/сброса сессии
std::string session_cookie(const std::string& token, int max_age_sec);
std::string clear_session_cookie();

}  // namespace auth

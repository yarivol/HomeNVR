#pragma once
// Общие мелочи API: ответ с ошибкой, время в JSON, период из query-параметров.
#include <crow.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>

namespace api {

inline crow::response json_error(int code, const std::string& msg) {
    crow::json::wvalue res;
    res["error"] = msg;
    return crow::response(code, res);
}

// Отдаёт файл из папки. Путь наружу — 400, служебные файлы (имя с точки) и папки — 404
inline crow::response file_response(const std::filesystem::path& dir, const std::string& file) {
    if (file.find("..") != std::string::npos || file.find('/') != std::string::npos)
        return crow::response(400);
    std::error_code ec;
    const auto path = dir / file;
    if (file.starts_with('.') || !std::filesystem::is_regular_file(path, ec)) return crow::response(404);
    const auto size = std::filesystem::file_size(path, ec);
    std::ifstream f(path, std::ios::binary);
    if (ec || !f) return crow::response(404);

    std::string body(size, '\0');
    f.read(body.data(), static_cast<std::streamsize>(size));
    body.resize(static_cast<std::size_t>(f.gcount()));
    crow::response res(200);
    res.body = std::move(body);  // сегмент 4K весит мегабайты, лишняя копия ни к чему
    return res;
}

// Тело запроса, если это JSON-объект; иначе пустое значение (false). У null,
// чисел и массивов .has() бросает исключение, и вместо 400 получался 500
inline crow::json::rvalue json_object(const crow::request& req) {
    auto body = crow::json::load(req.body);
    if (body && body.t() != crow::json::type::Object) return {};
    return body;
}

inline constexpr char kPortError[] = "Порт ONVIF должен быть целым числом от 1 до 65535";

inline int onvif_port(const crow::json::rvalue& value) {
    if (value.nt() != crow::json::num_type::Unsigned_integer) return 0;
    const auto port = value.u();
    return port >= 1 && port <= 65535 ? static_cast<int>(port) : 0;
}

// Имя нового пользователя. Пробелы по краям убираем: телефон при автоподстановке добавляет их
// сам, и войти с таким именем потом не получалось. Пустая строка: имя не годится (длиннее
// 64 символов, считая русские буквы по одной)
inline std::string clean_username(const std::string& raw) {
    const auto from = raw.find_first_not_of(" \t\r\n");
    if (from == std::string::npos) return {};
    const std::string name = raw.substr(from, raw.find_last_not_of(" \t\r\n") - from + 1);
    const auto letters = std::count_if(name.begin(), name.end(), [](char c) { return (c & 0xC0) != 0x80; });
    return letters <= 64 ? name : std::string();
}

// timestamptz -> ISO 8601 UTC. Формат ::text ("2026-09-30 18:30:00+00")
// понимает только Chrome, в Safari new Date() даёт Invalid Date.
inline std::string iso(const std::string& column) {
    return "to_char(" + column + " AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.MS\"Z\"') AS " + column;
}

// ?from=<мс>&to=<мс>: границы дня считает браузер в своём часовом поясе
inline std::optional<std::pair<double, double>> period(const crow::request& req) {
    const char* from = req.url_params.get("from");
    const char* to = req.url_params.get("to");
    if (!from || !to) return std::nullopt;
    char *e1 = nullptr, *e2 = nullptr;
    const long long a = std::strtoll(from, &e1, 10), b = std::strtoll(to, &e2, 10);
    // границы: 2000–2100 год, не больше 32 дней за раз
    if (*e1 || *e2 || a < 946684800000LL || b > 4102444800000LL || b <= a ||
        b - a > 32LL * 86400000)
        return std::nullopt;
    return std::make_pair(a / 1000.0, b / 1000.0);
}

// строгая проверка «ГГГГ-ММ-ДД»: мусор иначе падает в касте PostgreSQL → 500
inline bool valid_date_str(const std::string& d) {
    if (d.size() != 10 || d[4] != '-' || d[7] != '-') return false;
    for (int i : {0, 1, 2, 3, 5, 6, 8, 9})
        if (d[i] < '0' || d[i] > '9') return false;
    const int y = std::stoi(d.substr(0, 4)), m = std::stoi(d.substr(5, 2)), day = std::stoi(d.substr(8, 2));
    if (y < 2000 || m < 1 || m > 12 || day < 1) return false;
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
    return day <= (m == 2 && leap ? 29 : mdays[m - 1]);
}

}  // namespace api

#pragma once
// Имена файлов архива: camera/ГГГГ/ММ/ДД/ЧЧ/ЧЧММ.mp4, а если минута занята, ЧЧММ_1.mp4. Когда базу
// не спросить, какие заняты, вместо единицы текущее время в миллисекундах
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <string>

namespace storage {

// Файл назван рекордером. Остальные MP4 в папке с архивом чужие: не показываем их и не удаляем
inline bool is_segment(const std::string& rel) {
    const std::string shape = "camera/0000/00/00/00/0000";
    if (rel.size() < shape.size() + 4 || !rel.ends_with(".mp4")) return false;
    const auto digit = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
    for (std::size_t i = 0; i < shape.size(); ++i)
        if (shape[i] == '0' ? !digit(rel[i]) : rel[i] != shape[i]) return false;
    const auto suffix = rel.substr(shape.size(), rel.size() - shape.size() - 4);
    if (suffix.empty()) return true;
    if (suffix.size() < 2 || suffix[0] != '_') return false;
    for (std::size_t i = 1; i < suffix.size(); ++i)
        if (!digit(suffix[i])) return false;
    return true;
}

// Начало записи, о которой база не знает. by_mtime — по времени изменения файла; если оно
// расходится с именем, архив копировали, и верим имени
inline double segment_start(const std::string& rel, double by_mtime) {
    constexpr double kMaxMtimeSkewSec = 180;
    std::tm t{};
    int hour_dir = 0;
    if (std::sscanf(rel.c_str(), "camera/%4d/%2d/%2d/%2d/%2d%2d", &t.tm_year, &t.tm_mon, &t.tm_mday,
                    &hour_dir, &t.tm_hour, &t.tm_min) != 6)
        return by_mtime;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    t.tm_isdst = -1;
    const auto by_name = static_cast<double>(std::mktime(&t));
    return std::abs(by_mtime - by_name) > kMaxMtimeSkewSec ? by_name : by_mtime;
}

}  // namespace storage

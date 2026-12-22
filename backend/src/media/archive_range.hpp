#pragma once
// Выборка куска архива по времени: общая для просмотра (HLS) и скачивания (MP4).
#include <atomic>
#include <string>
#include <vector>

#include "../db/database.hpp"

namespace media {

struct RangePart {
    std::string path;      // абсолютный путь к сегменту
    double in = 0;         // с какой секунды сегмента
    double out = 0;        // по какую
    double wall_start = 0; // unix-время начала куска
    long long size = 0;    // размер файла целиком
};

struct ArchiveRange {
    std::vector<RangePart> parts;
    double duration() const;
    long long bytes() const;  // оценка объёма результата
};

// Бросает std::invalid_argument, если период некорректен.
// Отсутствующие и повреждённые файлы пропускаются (ТЗ §56): один битый
// сегмент не должен валить весь период.
ArchiveRange find_range(db::Database& db, const std::string& recordings_path,
                        const std::string& start, const std::string& end);

// Склейка кусков через ffmpeg concat (stream copy). output_args — всё, что
// после "-c copy", включая выходной файл.
bool render(const ArchiveRange& range, const std::string& list_file,
            const std::vector<std::string>& output_args, int timeout_sec, const std::string& log_tag,
            const std::atomic<bool>* keep_running = nullptr);

}  // namespace media

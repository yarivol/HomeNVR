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
    double total = 0;      // длительность файла целиком
    long long size = 0;    // сколько примерно займёт этот кусок
};

struct ArchiveRange {
    std::vector<RangePart> parts;
    std::string codec;     // видеокодек, один на все куски
    std::string format;    // и формат целиком, см. VideoInfo
    double next_wall = 0;  // здесь начинать следующий кусок: сменился формат или кусок обрезан
    double duration() const;
    long long bytes() const;  // оценка объёма результата
    void limit_bytes(long long max);  // обрезать конец, если результат больше
};

// Бросает std::invalid_argument, если период некорректен.
// Отсутствующие и повреждённые файлы пропускаются (ТЗ §56): один битый
// сегмент не должен валить весь период. Видео с разным кодеком, разрешением или
// звуком в один файл не склеить: на смене формата период обрывается, см. next_wall.
ArchiveRange find_range(db::Database& db, const std::string& recordings_path,
                        const std::string& start, const std::string& end);

// Хватит ли места в каталоге, чтобы осталось и базе, и записи
bool has_space(const std::string& dir, long long need);

// Можно ли писать камеру. Последние 300 МБ (на маленьком диске 3%) не трогаем: без них
// останавливается PostgreSQL, и тогда не войти и не поменять настройки. resume: запись уже
// остановлена, для продолжения нужен запас, чтобы она не дёргалась туда-сюда
bool can_record(const std::string& dir, bool resume = false);

// Склейка кусков через ffmpeg concat (stream copy). output_args — всё, что
// после "-c copy", включая выходной файл.
bool render(const ArchiveRange& range, const std::string& list_file,
            const std::vector<std::string>& output_args, int timeout_sec, const std::string& log_tag,
            const std::atomic<bool>* keep_running = nullptr);

// Параметры видеофайла. Возвращает 0 или код ошибки FFmpeg
struct VideoInfo {
    double duration = 0;  // только с with_duration, см. probe_file
    std::string codec;
    int width = 0, height = 0;
    std::string format;  // кодек, разрешение и звук одной строкой, для сравнения
};
// with_duration считает длительность по кадрам: в заголовке наших файлов её нет, они
// пишутся фрагментами. 0 в ответе значит, что в файле нет ни одного кадра
int probe_file(const std::string& path, VideoInfo& info, bool with_duration = false);

// Время опорного кадра, с которого начнётся показ, если просить видео с момента sec:
// без перекодирования начать с другого места нельзя
double keyframe_before(const std::string& path, double sec);

}  // namespace media

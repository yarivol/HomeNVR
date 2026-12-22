#pragma once
// Экспорт видео (ТЗ §15-16): склейка сегментов диапазона в один MP4.
// Stream copy — без перекодирования, если поток совместим (ТЗ §15).
// Статусы: QUEUED → PROCESSING → READY/FAILED → EXPIRED (ТЗ §38).
// Готовые файлы живут 1 час, затем удаляются.
#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <thread>

#include "../db/database.hpp"

class Exporter {
public:
    using EventFn = std::function<void(const std::string& event, const std::string& payload)>;

    struct ExportInfo {
        long long id;
        std::string status;
        std::string file_name;   // имя файла (без пути)
        std::string start_time;
        std::string end_time;
    };

    Exporter(db::Database& db, std::string recordings_path, std::string exports_path);

    void set_event_callback(EventFn fn) { event_fn_ = std::move(fn); }
    void start();
    void stop();

    struct Created {
        long long id;
        double next_wall;  // >0: файл заканчивается на смене формата, дальше нужен ещё один
    };

    // Создаёт задачу экспорта. Бросает std::invalid_argument.
    Created create(const std::string& start_iso, const std::string& end_iso);
    std::optional<ExportInfo> get(long long id);

private:
    void run();
    bool process_next();  // false — очередь пуста
    void process(long long id, const std::string& start_iso, const std::string& end_iso);
    void cleanup_expired();

    db::Database& db_;
    std::string recordings_path_;
    std::string exports_path_;

    EventFn event_fn_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

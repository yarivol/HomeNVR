#pragma once
// Motion detection (ТЗ §21-26): классический CV-пайплайн на OpenCV.
// Кадры берутся из суб-потока (ТЗ §73.3) или из уменьшенной копии основного.
//
// Pipeline: RTSP frame → resize → grayscale → MotionAnalyzer (разница с фоном,
//           контуры, зоны) → motion score → событие (ТЗ §21)
//
// Pre-buffer (ТЗ §25): событие начинается за N секунд до детекции.
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "../db/database.hpp"

class MotionDetector {
public:
    using EventFn = std::function<void(const std::string& event, const std::string& payload)>;
    // Провайдер URL суб-потока; если суб-потока нет — основной (расшифрованный)
    using UrlProvider = std::function<std::string()>;

    MotionDetector(db::Database& db, std::string thumbnails_path);

    void set_event_callback(EventFn fn) { event_fn_ = std::move(fn); }
    void set_url_provider(UrlProvider p) {
        std::lock_guard lock(mutex_);
        url_provider_ = std::move(p);
    }

    void start();
    void stop();
    void reload();  // настройки motion/zones изменились

    bool enabled();

private:
    void run();
    bool detection_session(const std::string& url);
    std::string current_url();
    void interruptible_sleep(int seconds);

    // Настройки из system_settings (ТЗ §22, §23)
    struct Settings {
        double sensitivity = 0.5;  // 0.0..1.0
        int min_event_sec = 3;     // минимальная длительность события
        int cooldown_sec = 10;     // пауза между событиями
        std::string zones_detect = "[]", zones_ignore = "[]";
    };
    void load_settings();
    Settings settings_;  // только поток run()

    // Событие (ТЗ §24, §26): фактические начало и длительность движения
    struct Event {
        double score, span_sec, started;  // started — unix-время
        std::string thumbnail;
    };
    bool save_event(const Event& e);
    void save_pending();

    db::Database& db_;
    std::string thumbnails_path_;

    std::deque<Event> pending_;  // ещё не попавшие в БД

    EventFn event_fn_;
    UrlProvider url_provider_;

    std::atomic<bool> running_{false};
    std::atomic<bool> reload_requested_{false};
    std::thread thread_;
    std::mutex mutex_;
};

#pragma once
// Live HLS (ТЗ §12, §73.1): ffmpeg превращает RTSP в HLS (видео — stream copy).
// ffmpeg-процесс под supervisior'ом: упал → перезапуск (ТЗ §56).
// Задержка ~2–5 сек, работает во всех современных браузерах.
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

class LiveStream {
public:
    using UrlProvider = std::function<std::string()>;

    explicit LiveStream(std::string live_path);

    void set_url_provider(UrlProvider p) {
        std::lock_guard lock(mutex_);
        url_provider_ = std::move(p);
    }

    // true — камера сейчас точно отдаёт поток (данные получает рекордер)
    void set_camera_alive(std::function<bool()> fn) { camera_alive_ = std::move(fn); }

    void start();
    void stop();
    void reload();

private:
    void run();
    // Один запуск ffmpeg: от старта до выхода/остановки. Возвращает время жизни, сек.
    double run_ffmpeg(const std::string& url, bool with_audio, bool hevc);
    void clean_output();
    void interruptible_sleep(int seconds);
    std::string current_url();

    std::string live_path_;
    UrlProvider url_provider_;
    std::function<bool()> camera_alive_;

    std::atomic<bool> running_{false};
    std::atomic<bool> reload_requested_{false};
    std::thread thread_;
    std::mutex mutex_;
};

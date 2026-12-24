#pragma once
// Live HLS (ТЗ §12, §73.1): ffmpeg превращает RTSP в HLS (видео — stream copy).
// ffmpeg-процесс под supervisior'ом: упал → перезапуск (ТЗ §56).
// Задержка ~2–5 сек, работает во всех современных браузерах.
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "../camera/rtsp_probe.hpp"

class LiveStream {
public:
    using UrlProvider = std::function<std::string()>;

    explicit LiveStream(std::string live_path);

    void set_url_provider(UrlProvider p) {
        std::lock_guard lock(mutex_);
        url_provider_ = std::move(p);
    }

    // Основной поток: на случай, если суб-поток не открывается или браузер его не играет
    void set_main_url_provider(UrlProvider p) {
        std::lock_guard lock(mutex_);
        main_url_provider_ = std::move(p);
    }

    // Кодек камеры, который браузер не покажет; пусто — всё в порядке
    std::string unplayable_codec() {
        std::lock_guard lock(mutex_);
        return unplayable_codec_;
    }

    // true — камера сейчас точно отдаёт поток (данные получает рекордер)
    void set_camera_alive(std::function<bool()> fn) { camera_alive_ = std::move(fn); }

    // Сколько секунд подряд камера отдаёт звук (слышит рекордер); 0 — не отдаёт
    void set_audio_steady(std::function<double()> fn) { audio_steady_ = std::move(fn); }

    void start();
    void stop();
    void reload();

private:
    void run();
    // Один запуск ffmpeg: от старта до выхода/остановки. Возвращает время жизни, сек.
    double run_ffmpeg(const std::string& url, rtsp::Audio audio, bool hevc);
    void clean_output();
    void interruptible_sleep(int seconds);
    std::string url_from(const UrlProvider& provider);
    // Открывает камеру и выбирает поток для показа. false — показывать нечего
    bool pick_source(std::string& url, std::string& codec, rtsp::Audio& audio);

    std::string live_path_;
    UrlProvider url_provider_, main_url_provider_;
    std::string unplayable_codec_;
    int sub_fails_ = 0;  // только поток run()
    long long next_number_ = 0;  // номер первого куска при следующем запуске
    bool audio_lost_ = false;    // звук пропал на ходу; только поток run()
    std::function<bool()> camera_alive_;
    std::function<double()> audio_steady_;

    std::atomic<bool> running_{false};
    std::atomic<bool> reload_requested_{false};
    std::thread thread_;
    std::mutex mutex_;
};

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

#include "../camera/connection_sharing.hpp"
#include "../db/database.hpp"
#include "../recorder/packet_tap.hpp"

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
    // Основной поток: на случай, если суб-поток не открывается
    void set_main_url_provider(UrlProvider p) {
        std::lock_guard lock(mutex_);
        main_url_provider_ = std::move(p);
    }
    // true — камера сейчас точно отдаёт поток (данные получает рекордер)
    void set_camera_alive(std::function<bool()> fn) { camera_alive_ = std::move(fn); }
    // Камера не пускает третье подключение: движение ищется в готовом эфире, а если его
    // нет или он сам идёт от рекордера, то прямо в пакетах рекордера.
    // others — когда видео последний раз получал кто-то кроме детектора;
    // live — адрес плейлиста или пусто, если эфира сейчас быть не может
    void set_sharing(ConnectionSharing* sharing, std::function<long long()> others, UrlProvider live, PacketTap* tap) {
        sharing_ = sharing;
        others_ms_ = std::move(others);
        live_url_provider_ = std::move(live);
        tap_ = tap;
    }
    // Когда пришёл последний кадр прямо от камеры (steady-часы, мс)
    long long last_camera_ms() const { return last_camera_ms_; }
    // На сколько секунд движение видно позже, чем оно было: эфир приходит кусками
    double lag_sec() const { return lag_sec_; }

    void start();
    void stop();
    void reload();  // настройки motion/zones изменились

    bool enabled();

private:
    void run();
    enum class Source { Camera, Live, Recorder };
    // false — поток не открылся или оборвался
    bool detection_session(Source source, const std::string& url);
    std::string url_from(const UrlProvider& provider);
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
    UrlProvider url_provider_, main_url_provider_, live_url_provider_;
    ConnectionSharing* sharing_ = nullptr;
    std::function<long long()> others_ms_;
    PacketTap* tap_ = nullptr;
    RefusalCounter refusals_;    // только поток run()
    Miss miss_ = Miss::Refused;  // почему сорвалась последняя сессия; тоже
    std::atomic<long long> last_camera_ms_{0};
    std::atomic<double> lag_sec_{0};
    std::function<bool()> camera_alive_;

    std::atomic<bool> enabled_{true};  // последнее известное значение настройки
    std::atomic<bool> running_{false};
    std::atomic<bool> reload_requested_{false};
    std::thread thread_;
    std::mutex mutex_;
};

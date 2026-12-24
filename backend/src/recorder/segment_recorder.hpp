#pragma once
// Сегментный рекордер (ТЗ §17-19): RTSP -> MP4 сегменты по 5 минут (stream copy).
// Ротация на кейфрейме — каждый сегмент самодостаточен и воспроизводим.
// Сам файл сегмента и его metadata — SegmentWriter.
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "../camera/connection_sharing.hpp"
#include "../db/database.hpp"
#include "packet_tap.hpp"
#include "segment_writer.hpp"

class SegmentRecorder {
public:
    using EventFn = std::function<void(const std::string& event, const std::string& payload)>;
    using UrlProvider = std::function<std::string()>;  // основной RTSP URL (расшифрованный)

    SegmentRecorder(db::Database& db, std::string recordings_path);

    void set_event_callback(EventFn fn) { event_fn_ = std::move(fn); }
    void set_url_provider(UrlProvider p) {
        std::lock_guard lock(mutex_);
        url_provider_ = std::move(p);
    }

    void start();
    void stop();
    void reload();  // настройки изменились — перезапустить запись

    // Уведомление от motion-детектора ("motion.started" / "motion.ended") —
    // используется в режиме записи "по движению" (ТЗ §18)
    void on_motion_event(const std::string& event);

    // "running" | "armed" (ждёт движения) | "stopped" | "error" (ТЗ §50)
    std::string state_str() const;

    // Камера прямо сейчас отдаёт данные (видеопакет был в последние 10 с)
    bool receiving() const;

    // Проверка нашла камеру: подключаемся сразу, не дожидаясь своей очереди
    void camera_found() { wake_ = true; }

    // Когда пришёл последний кадр (steady-часы, мс), 0 — потока нет
    long long last_packet_ms() const { return last_packet_ms_; }

    // Подключения к камере на всех; others — когда видео последний раз получали эфир и движение
    // motion_lag — на сколько секунд опаздывает движение, найденное в эфире
    void set_sharing(ConnectionSharing* sharing, std::function<long long()> others, std::function<double()> motion_lag) {
        sharing_ = sharing;
        others_ms_ = std::move(others);
        motion_lag_ = std::move(motion_lag);
    }
    // Те же пакеты для эфира и детектора движения, если камера не пускает их самих
    PacketTap& live_tap() { return live_tap_; }
    PacketTap& motion_tap() { return motion_tap_; }
    std::string video_codec() {
        std::lock_guard lock(mutex_);
        return video_codec_;
    }

    // Сколько секунд подряд камера отдаёт звук; 0 — не отдаёт
    double audio_steady_sec() const;

    // На диске кончилось место, запись остановлена до его появления
    bool no_space() const { return no_space_; }

    // Диск есть, но видео на него не пишется: сломан или перешёл в «только чтение»
    bool disk_failed() const { return !no_space_ && writer_.disk_failed(); }

    // Диск не отвечает: любое обращение к архиву зависло бы вместе с ним
    bool disk_stuck() const { return writer_.disk_stuck(); }

private:
    enum State { kStopped, kRunning, kError, kArmed };

    void run();
    // Одна сессия записи: от открытия потока до обрыва. false = ошибка.
    // by_motion: читаем поток постоянно, держим pre-buffer, пишем пока есть
    // движение + пауза после него (ТЗ §18, §25)
    bool record_session(const std::string& url, bool by_motion);
    bool motion_now(int cooldown_sec) const;
    std::string current_url();
    std::string setting(const char* key, const std::string& fallback);
    int setting_int(const char* key, int fallback);
    bool interruptible_sleep(int seconds);  // true — разбудил camera_found()
    void emit(const char* event);

    db::Database& db_;
    std::string root_;
    SegmentWriter writer_;

    PacketTap live_tap_{"live"}, motion_tap_{"motion"};
    ConnectionSharing* sharing_ = nullptr;
    std::function<long long()> others_ms_;
    std::function<double()> motion_lag_;
    RefusalCounter refusals_;      // только поток run()
    std::unordered_map<std::string, std::string> settings_;  // последние известные; тоже
    Miss miss_ = Miss::Refused;    // почему сорвалась последняя сессия; тоже
    std::string video_codec_;

    EventFn event_fn_;
    UrlProvider url_provider_;

    std::atomic<int> state_{kStopped};
    std::atomic<bool> running_{false};
    std::atomic<bool> reload_requested_{false};
    std::atomic<bool> motion_active_{false};
    std::atomic<bool> no_space_{false};
    std::atomic<bool> wake_{false};
    std::atomic<long long> last_motion_end_ms_{0};  // steady-часы, 0 — движения ещё не было
    std::atomic<long long> last_packet_ms_{0};      // steady-часы, 0 — данных нет
    std::atomic<long long> audio_since_ms_{0}, last_audio_ms_{0};  // steady-часы, звук без пауз
    std::thread thread_;
    std::mutex mutex_;
};

#pragma once
// Менеджер камеры: state machine CONNECTED → DISCONNECTED → RECONNECTING (ТЗ §57).
// Работает в отдельном потоке, периодически проверяет RTSP-поток.
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "connection_sharing.hpp"

enum class CameraState { Disconnected, Reconnecting, Connected };

class CameraManager {
public:
    // Событие для WS-рассылки: имя + JSON payload
    using EventFn = std::function<void(const std::string& event, const std::string& payload)>;
    // Провайдер актуального RTSP URL (читает из БД, расшифровывает)
    using UrlProvider = std::function<std::string()>;

    void set_event_callback(EventFn fn) { event_fn_ = std::move(fn); }
    void set_url_provider(UrlProvider p) {
        std::lock_guard lock(mutex_);
        url_provider_ = std::move(p);
    }

    // true — рекордер прямо сейчас получает видео. Тогда отдельная проверка не
    // нужна: лишнее RTSP-подключение каждые 30 с дешёвые камеры не любят
    void set_alive_check(std::function<bool()> fn) { alive_ = std::move(fn); }
    // Первым к камере подключается рекордер, проверка ему не мешает.
    // others_ms — когда последний раз получили видео от камеры эфир и движение
    void set_sharing(ConnectionSharing* sharing, std::function<long long()> others_ms) {
        sharing_ = sharing;
        others_ms_ = std::move(others_ms);
    }

    void start();
    void stop();
    void reload();  // настройки изменились — переподключиться

    CameraState state() const { return state_; }
    std::string state_str() const;
    // Камера не приняла логин или пароль. Остальным подключаться нельзя: после
    // нескольких неудач подряд многие камеры блокируют адрес на полчаса, и тогда
    // не подходит уже и верный пароль
    bool rejected() const { return rejected_; }
    // Лишнее подключение выбьет запись
    bool evicts() const { return sharing_ && sharing_->evicts(); }

private:
    void run();
    void set_state(CameraState s);
    std::string current_url();
    // просыпается раньше срока, если рекордер потерял или снова получил поток
    void interruptible_sleep(int seconds);
    void let_recorder_first();

    EventFn event_fn_;
    UrlProvider url_provider_;
    std::function<bool()> alive_;
    ConnectionSharing* sharing_ = nullptr;
    std::function<long long()> others_ms_;

    std::atomic<CameraState> state_{CameraState::Disconnected};
    std::atomic<bool> running_{false};
    std::atomic<bool> reload_requested_{false};
    std::atomic<bool> rejected_{false};
    std::thread thread_;
    std::mutex mutex_;
};

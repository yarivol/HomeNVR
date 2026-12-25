#include "camera_manager.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>

#include "rtsp_probe.hpp"

namespace {
constexpr int kCheckIntervalSec = 30;    // мониторинг живого потока
constexpr int kRecorderFirstSec = 8;     // дольше ждать нельзя: пропажу камеры надо показать
constexpr int kReconnectBaseSec = 5;     // стартовый backoff
constexpr int kReconnectMaxSec  = 60;    // максимальный backoff
// неверный пароль сам не исправится, а частые попытки кончаются блокировкой
constexpr int kRejectedBaseSec = 30;
constexpr int kRejectedMaxSec  = 300;
}  // namespace

std::string CameraManager::state_str() const {
    switch (state_) {
        case CameraState::Connected:    return "connected";
        case CameraState::Reconnecting: return "reconnecting";
        default:                        return "disconnected";
    }
}

void CameraManager::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread([this] { run(); });
    spdlog::info("camera manager started");
}

void CameraManager::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void CameraManager::reload() {
    rejected_ = false;
    reload_requested_ = true;
}

void CameraManager::set_state(CameraState s) {
    const CameraState prev = state_.exchange(s);
    if (prev == s) return;

    const std::string event = "camera." + state_str();
    // человекочитаемый переход состояния
    static const char* names[] = {"disconnected", "reconnecting", "connected"};
    const auto name_of = [](CameraState st) { return names[static_cast<int>(st)]; };
    spdlog::info("camera state: {} -> {}", name_of(prev), name_of(s));
    if (event_fn_) event_fn_(event, "{}");
}

std::string CameraManager::current_url() {
    std::lock_guard lock(mutex_);
    if (!url_provider_) return "";
    try {
        return url_provider_();
    } catch (const std::exception& e) {
        spdlog::error("camera url provider failed: {}", e.what());
        return "";
    }
}

void CameraManager::interruptible_sleep(int seconds) {
    const bool was_alive = alive_ && alive_();
    for (int i = 0; i < seconds * 10 && running_ && !reload_requested_; ++i) {
        if (i % 10 == 9 && alive_ && alive_() != was_alive) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void CameraManager::let_recorder_first() {
    for (int i = 0; i < kRecorderFirstSec * 10 && running_ && !reload_requested_; ++i) {
        if (!sharing_ || !sharing_->recorder_first()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void CameraManager::run() {
    int backoff = kReconnectBaseSec;

    while (running_) {
        // сразу после смены настроек рекордер ещё может дочитывать старый
        // поток — ждём, пока он откроет новый, или проверяем адрес честным подключением
        const bool reloaded = reload_requested_.exchange(false);
        if (reloaded) {
            spdlog::info("camera settings changed, reconnecting");
            backoff = kReconnectBaseSec;
            rejected_ = false;
            set_state(CameraState::Disconnected);
        }

        let_recorder_first();
        // Запись идёт, значит камера на связи. Адрес тут не спрашиваем: он в базе, и при её
        // перезапуске работающая камера на странице становилась «недоступной»
        const bool live = alive_ && alive_() && (!reloaded || (sharing_ && sharing_->recorder_in()));
        const std::string url = live ? "" : current_url();
        if (!live && url.empty()) {
            // камера ещё не настроена (setup wizard не завершён)
            set_state(CameraState::Disconnected);
            interruptible_sleep(5);
            continue;
        }

        bool denied = false;
        int error = 0;
        if (!live && sharing_) sharing_->knock();
        const bool seen = live || rtsp::probe(url, 10, &running_, nullptr, &denied, nullptr, &error);
        // Настройки сменили, пока мы подключались: этот итог относится к прежним
        if (reload_requested_) continue;
        // иначе рекордер перестал бы и пробовать, а место у камеры ему так и не освободили бы
        if (others_ms_ && no_places(error, others_ms_())) denied = false;
        if (seen) {
            backoff = kReconnectBaseSec;
            rejected_ = false;
            set_state(CameraState::Connected);
            if (live && sharing_ && sharing_->recheck_due()) {
                const std::string extra = current_url();
                const int drops = sharing_->recorder_drops();
                if (!extra.empty()) {
                    sharing_->knock();
                    const bool ok = rtsp::probe(extra, 10, &running_);
                    if (ok) interruptible_sleep(3);  // камера могла пустить нас вместо рекордера
                    sharing_->recheck_done(ok && sharing_->recorder_drops() == drops);
                }
            }
            interruptible_sleep(kCheckIntervalSec);
        } else {
            if (denied && !rejected_) backoff = kRejectedBaseSec;
            if (!denied && rejected_) backoff = kReconnectBaseSec;
            rejected_ = denied;
            set_state(CameraState::Disconnected);
            spdlog::warn("camera lost, reconnecting in {}s", backoff);
            set_state(CameraState::Reconnecting);
            interruptible_sleep(backoff);
            backoff = std::min(backoff * 2, denied ? kRejectedMaxSec : kReconnectMaxSec);
        }
    }
    set_state(CameraState::Disconnected);
}

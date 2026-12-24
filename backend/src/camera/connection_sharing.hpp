#pragma once
// Дешёвые камеры пускают одно-два подключения, а нам нужно три: запись, эфир и
// движение. Кто успел, тот и смотрит, и без записи мог остаться рекордер.
// Когда камера отказывает, подключения объединяются: сначала движение смотрит
// готовый эфир, а если мест всё равно не хватает, эфир берёт видео у рекордера.
#include <spdlog/spdlog.h>

#include <functional>
#include <mutex>

#include "av_utils.hpp"

class ConnectionSharing {
public:
    enum Level { kSeparate, kMotionFromLive, kLiveFromRecorder };

    // Вызывается, когда способ подключения изменился: эфиру и движению пора переподключиться
    void set_on_change(std::function<void()> fn) { on_change_ = std::move(fn); }

    Level level() const {
        std::lock_guard lock(mutex_);
        return level_;
    }

    // Камера отказывает кому-то из своих, хотя другим в это же время отдаёт видео
    void refused(const char* who) {
        {
            std::lock_guard lock(mutex_);
            const long long now = avx::Interrupt::now_ms();
            // прошлой перемене нужно время, чтобы место у камеры освободилось
            if (level_ == kLiveFromRecorder || now < changed_ms_ + kSettleMs || now < blocked_until_ms_) return;
            level_ = level_ == kSeparate ? kMotionFromLive : kLiveFromRecorder;
            changed_ms_ = now;
            recorder_fails_ = 0;
            recorder_worked_ = false;
            spdlog::warn("camera: не пускает столько подключений (не хватило: {}), {}", who,
                         level_ == kMotionFromLive ? "движение теперь ищется в эфире" : "эфир теперь идёт от рекордера");
        }
        if (on_change_) on_change_();
    }

    void recorder_connected() {
        std::lock_guard lock(mutex_);
        recorder_worked_ = true;
    }

    // Освободили камеру полностью, а рекордер всё равно не подключается: дело не в
    // числе подключений (неверный адрес основного потока), возвращаем как было
    void recorder_failed() {
        {
            std::lock_guard lock(mutex_);
            if (level_ != kLiveFromRecorder || recorder_worked_ || ++recorder_fails_ < kGiveUpFails) return;
            level_ = kSeparate;
            blocked_until_ms_ = avx::Interrupt::now_ms() + kBlockMs;
            spdlog::warn("camera: рекордер не подключается и к свободной камере, проверьте адрес основного потока");
        }
        if (on_change_) on_change_();
    }

    // Настройки камеры изменились
    void reset() {
        std::lock_guard lock(mutex_);
        level_ = kSeparate;
        changed_ms_ = blocked_until_ms_ = 0;
    }

private:
    static constexpr long long kSettleMs = 15'000, kBlockMs = 3'600'000;
    static constexpr int kGiveUpFails = 4;

    mutable std::mutex mutex_;
    Level level_ = kSeparate;
    long long changed_ms_ = 0, blocked_until_ms_ = 0;
    int recorder_fails_ = 0;
    bool recorder_worked_ = false;
    std::function<void()> on_change_;
};

// Отличает отказ камеры от её пропажи: мне не удалось подключиться дважды подряд,
// а другие между этими попытками получали видео
class RefusalCounter {
public:
    // others_ms — когда последний раз получил видео кто-то другой
    bool failed(long long others_ms, long long now = avx::Interrupt::now_ms()) {
        hits_ = last_ms_ && others_ms > last_ms_ + 1000 ? hits_ + 1 : 0;
        last_ms_ = now;
        if (hits_ < 2) return false;
        clear();
        return true;
    }
    void clear() { last_ms_ = hits_ = 0; }

private:
    long long last_ms_ = 0, hits_ = 0;
};

#pragma once
// Дешёвые камеры пускают одно-два подключения, а нам нужно три: запись, эфир и
// движение. Кто успел, тот и смотрит, и без записи мог остаться рекордер.
// Когда камера отказывает, подключения объединяются: сначала движение смотрит
// готовый эфир, а если мест всё равно не хватает, эфир берёт видео у рекордера.
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <functional>
#include <mutex>
#include <vector>

#include "av_utils.hpp"

extern "C" {
#include <libavutil/error.h>
}

// Почему не вышло подключиться
enum class Miss {
    Offline,  // камера не отвечает
    Refused,  // отвечает, но видео не даёт
    Broken,   // такого потока у неё нет или не подходит пароль
};

inline Miss miss_of(int averror) {
    switch (averror) {
        case AVERROR_HTTP_BAD_REQUEST:
        case AVERROR_HTTP_UNAUTHORIZED:
        case AVERROR_HTTP_NOT_FOUND:
            return Miss::Broken;
        // 403 сюда не входит: так некоторые камеры отвечают, когда все места заняты
        case AVERROR(ECONNREFUSED):
        case AVERROR(ETIMEDOUT):
        case AVERROR(EHOSTUNREACH):
        case AVERROR(ENETUNREACH):
        case AVERROR(EHOSTDOWN):
        case AVERROR_EXIT:
            return Miss::Offline;
        default:
            return Miss::Refused;
    }
}

// Камера ответила 403. Если в это же время она отдаёт нам видео по другому подключению, с паролем
// всё в порядке: у неё просто кончились места
inline bool no_places(int averror, long long others_ms, long long now = avx::Interrupt::now_ms()) {
    return averror == AVERROR_HTTP_FORBIDDEN && others_ms > 0 && now - others_ms < 60'000;
}

class ConnectionSharing {
public:
    enum Level { kSeparate, kMotionFromLive, kLiveFromRecorder };
    using Clock = std::function<long long()>;

    explicit ConnectionSharing(Clock clock = avx::Interrupt::now_ms)
        : clock_(std::move(clock)), waiting_since_ms_(clock_()) {}

    // Вызывается, когда способ подключения изменился: движению пора переподключиться,
    // а при live == true и эфиру
    void set_on_change(std::function<void(bool live)> fn) { on_change_ = std::move(fn); }

    Level level() const {
        std::lock_guard lock(mutex_);
        return level_;
    }

    // Камера отказывает кому-то из своих, хотя другим в это же время отдаёт видео
    void refused(const char* who) {
        bool live = false;
        {
            std::lock_guard lock(mutex_);
            const long long now = clock_();
            // прошлой перемене нужно время, чтобы место у камеры освободилось
            if (level_ == kLiveFromRecorder || now < changed_ms_ + kSettleMs) return;
            // рекордеру камера видео не даёт, и делиться ему нечем
            if (level_ == kMotionFromLive && now < blocked_until_ms_) return;
            live = level_ == kMotionFromLive;
            level_ = live ? kLiveFromRecorder : kMotionFromLive;
            changed_ms_ = now;
            recorder_misses_weight_ = 0;
            postpone_recheck(now);
            spdlog::warn("camera: не пускает столько подключений (не хватило: {}), {}", who,
                         live ? "эфир теперь идёт от рекордера" : "движение теперь ищется в эфире");
        }
        if (on_change_) on_change_(live);
    }

    // Запись важнее всего, поэтому рекордер подключается первым. Остальные ждут, пока
    // он не подключится или не получит отказ дважды: иначе место у камеры доставалось
    // случайному, и после перезапуска записи могло не быть целую минуту
    bool recorder_first() const {
        std::lock_guard lock(mutex_);
        return !recorder_in_ && recorder_misses_ < 2 && clock_() < waiting_since_ms_ + kRecorderFirstMs;
    }

    // Рекордер получает видео; после reset() — уже с новыми настройками
    bool recorder_in() const {
        std::lock_guard lock(mutex_);
        return recorder_in_;
    }

    void recorder_connected() {
        std::lock_guard lock(mutex_);
        recorder_in_ = true;
        recorder_misses_weight_ = 0;
        blocked_until_ms_ = 0;
        block_ms_ = kBlockMs;
    }

    // К камере подключается кто-то, кроме рекордера
    void knock() {
        std::lock_guard lock(mutex_);
        knock_ms_ = clock_();
    }

    // dropped — подключение оборвалось, а не закрыто нами из-за смены настроек
    void recorder_lost(bool dropped) {
        bool pushed_out = false;
        {
            std::lock_guard lock(mutex_);
            wait_for_recorder();
            ++drops_;
            if (!dropped) return;
            const long long now = clock_();
            // Бывает, что камера не отказывает новому, а выкидывает того, кто уже подключён:
            // запись, эфир и движение без конца выбивали бы друг друга. Обрыв, перед которым
            // никто не подключался, не в счёт: это просто плохая связь с камерой
            if (now > knock_ms_ + kKnockMs) return;
            std::erase_if(recent_drops_, [&](long long at) { return at < now - kDropsMs; });
            recent_drops_.push_back(now);
            if (recent_drops_.size() >= kDropsLimit) {
                recent_drops_.clear();
                pushed_out = true;
                evicts_ = std::max(evicts_, 1);
                recheck_every_ms_ = kRecheckMaxMs;  // проверка места тоже выбивает запись
            }
        }
        if (pushed_out) refused("запись");
    }

    // Новое подключение выбивает прежнее: без нужды к такой камере не подключаемся
    bool evicts() const {
        std::lock_guard lock(mutex_);
        return evicts_ > 0;
    }

    // Сколько раз рекордер терял камеру: проверка места не должна его выбивать
    int recorder_drops() const {
        std::lock_guard lock(mutex_);
        return drops_;
    }

    // Камера свободна полностью, а рекордер всё равно не подключается: дело не в числе
    // подключений, а в основном потоке. Возвращаем как было, чтобы работал хотя бы эфир.
    // Выключенная камера не в счёт: она вернётся, и место снова понадобится рекордеру
    void recorder_failed(Miss miss) {
        {
            std::lock_guard lock(mutex_);
            ++recorder_misses_;
            if (level_ != kLiveFromRecorder) return;
            if (miss == Miss::Offline) recorder_misses_weight_ = 0;
            else recorder_misses_weight_ += miss == Miss::Broken ? kBrokenWeight : 1;
            if (recorder_misses_weight_ < kGiveUpWeight) return;
            level_ = kSeparate;
            changed_ms_ = clock_();
            blocked_until_ms_ = changed_ms_ + block_ms_;
            block_ms_ = std::min(block_ms_ * 2, kBlockMaxMs);
            spdlog::warn("camera: рекордер не подключается и к свободной камере, проверьте адрес основного потока");
        }
        if (on_change_) on_change_(true);
    }

    // Отказ мог быть случайным: сбой сети или место на время занял телефон. Поэтому
    // изредка проверяем, не пустит ли камера ещё одно подключение
    bool recheck_due() const {
        std::lock_guard lock(mutex_);
        return level_ != kSeparate && recorder_in_ && evicts_ < 2 && clock_() >= recheck_ms_;
    }

    void recheck_done(bool spare) {
        bool live = false;
        {
            std::lock_guard lock(mutex_);
            if (level_ == kSeparate) return;
            const long long now = clock_();
            if (!spare) {
                if (evicts_) evicts_ = 2;  // подтвердилось, больше не пробуем
                postpone_recheck(now);
                return;
            }
            if (evicts_) recheck_every_ms_ = kRecheckMs;
            evicts_ = 0;
            live = level_ == kLiveFromRecorder;
            level_ = live ? kMotionFromLive : kSeparate;
            changed_ms_ = now;
            recheck_ms_ = now + recheck_every_ms_;
            spdlog::info("camera: есть место ещё для одного подключения, {} снова смотрит камеру сам",
                         live ? "эфир" : "детектор движения");
        }
        if (on_change_) on_change_(live);
    }

    // Настройки камеры изменились
    void reset() {
        std::lock_guard lock(mutex_);
        level_ = kSeparate;
        changed_ms_ = blocked_until_ms_ = 0;
        block_ms_ = kBlockMs;
        recheck_every_ms_ = kRecheckMs;
        recent_drops_.clear();
        evicts_ = 0;
        wait_for_recorder();
    }

private:
    static constexpr long long kSettleMs = 15'000, kRecorderFirstMs = 20'000;
    static constexpr long long kBlockMs = 600'000, kBlockMaxMs = 3'600'000;
    static constexpr long long kRecheckMs = 300'000, kRecheckMaxMs = 21'600'000;
    // четыре ответа «нет такого потока» или пять минут других отказов
    static constexpr int kBrokenWeight = 8, kGiveUpWeight = 32;
    static constexpr long long kDropsMs = 180'000, kKnockMs = 15'000;
    static constexpr std::size_t kDropsLimit = 3;

    void wait_for_recorder() {
        recorder_in_ = false;
        recorder_misses_ = 0;
        waiting_since_ms_ = clock_();
    }

    void postpone_recheck(long long now) {
        recheck_every_ms_ = std::min(recheck_every_ms_ * 2, kRecheckMaxMs);
        recheck_ms_ = now + recheck_every_ms_;
    }

    Clock clock_;
    mutable std::mutex mutex_;
    Level level_ = kSeparate;
    long long changed_ms_ = 0, blocked_until_ms_ = 0, block_ms_ = kBlockMs;
    long long recheck_ms_ = 0, recheck_every_ms_ = kRecheckMs;
    bool recorder_in_ = false;
    int recorder_misses_ = 0, recorder_misses_weight_ = 0;
    long long waiting_since_ms_;
    int drops_ = 0;
    int evicts_ = 0;  // 1 — похоже, что выбивает, 2 — проверено
    long long knock_ms_ = -kKnockMs;
    std::vector<long long> recent_drops_;
    std::function<void(bool)> on_change_;
};

// Отличает отказ камеры от её пропажи: мне не удалось подключиться трижды, а другие
// между этими попытками получали видео. Эфир сообщает о видео раз в кусок, а кусок
// бывает и 20 секунд, поэтому видео между каждыми двумя попытками не требуется
class RefusalCounter {
public:
    // others_ms — когда последний раз получил видео кто-то другой
    bool failed(long long others_ms, long long now = avx::Interrupt::now_ms()) {
        if (now - others_ms > kSilentMs) hits_ = 0;
        else if (last_ms_ && others_ms > last_ms_ + 1000) ++hits_;
        last_ms_ = now;
        if (hits_ < 2) return false;
        clear();
        return true;
    }
    void clear() { last_ms_ = hits_ = 0; }

private:
    static constexpr long long kSilentMs = 60'000;
    long long last_ms_ = 0, hits_ = 0;
};

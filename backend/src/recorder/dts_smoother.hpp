#pragma once
#include <algorithm>
#include <cstdint>

// Метки времени видео для MP4: строго растут и не слипаются.
// Через несколько секунд после подключения камера присылает точное время (RTCP), и
// метки могут прыгнуть назад на доли секунды. Если просто подвинуть отставшие кадры
// на один тик, десяток кадров покажется разом и видео дёрнется. Поэтому они идут с
// половинным шагом, пока поток не догонит уже записанное.
class DtsSmoother {
public:
    explicit DtsSmoother(std::int64_t ticks_per_sec = 0) : second_(ticks_per_sec) {}

    // На сколько сдвинуть кадр (dts и pts вместе, иначе собьётся порядок B-кадров)
    std::int64_t shift(std::int64_t dts) {
        if (first_) {
            first_ = false;
            source_ = written_ = dts;
            return 0;
        }
        const std::int64_t step = dts - source_;
        source_ = dts;
        if (step > 0 && step < second_) step_ = step;
        const std::int64_t earliest = written_ + std::max<std::int64_t>(1, step_ / 2);
        written_ = std::max(dts, earliest);
        return written_ - dts;
    }

private:
    std::int64_t second_, source_ = 0, written_ = 0, step_ = 0;
    bool first_ = true;
};

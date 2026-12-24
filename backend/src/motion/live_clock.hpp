#pragma once
// Когда движение ищется в готовом эфире, кадры приходят пачками и с опозданием.
// Здесь по меткам кадров считается, когда каждый из них был снят на самом деле.
#include <algorithm>

class LiveClock {
public:
    // now — часы сервера, с; behind — насколько первый кадр отстаёт от настоящего момента
    LiveClock(double now, double behind) : time_(now - behind), lag_(behind) {}

    // false — метки прыгнули (эфир перезапустился), отсчёт надо начинать заново
    bool feed(double pts, double now) {
        const double step = started_ ? pts - pts_ : 0;
        if (step < -kMaxReorder || step > kMaxGap) return false;
        started_ = true;
        pts_ = pts;
        time_ += step;
        lag_ = std::max(lag_, now - time_);

        // Часы камеры идут не вровень с нашими, за сутки набегают секунды. Самое малое
        // отставание должно оставаться прежним, насколько оно ушло, настолько ушли и часы
        if (window_end_ == 0) window_end_ = now + kWindow;
        window_min_ = std::min(window_min_, now - time_);
        if (now >= window_end_) {
            if (usual_ < 0) usual_ = std::max(window_min_, 0.0);
            else time_ += window_min_ - usual_;
            window_min_ = kNever;
            window_end_ = now + kWindow;
        }
        return true;
    }

    double time() const { return time_; }  // когда снят последний кадр, часы сервера
    double lag() const { return lag_; }    // наибольшее отставание

private:
    static constexpr double kMaxReorder = 1, kMaxGap = 60, kWindow = 300, kNever = 1e9;

    double time_, lag_, pts_ = 0;
    bool started_ = false;
    double window_end_ = 0, window_min_ = kNever, usual_ = -1;
};

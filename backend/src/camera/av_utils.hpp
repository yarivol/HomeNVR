#pragma once
// Прерывание блокирующих операций libav (H2 аудита).
//
// FFmpeg сам не контролирует таймауты «молча» умерших TCP-соединений
// (камера выдернута без RST, NAT-timeout, half-open). Опция RTSP "stimeout"
// удалена в FFmpeg 7 (Debian 13 = ffmpeg 7.1) — молча игнорируется.
//
// interrupt_callback вызывается libav периодически внутри блокирующих вызовов
// (avformat_open_input / av_read_frame / ...): вернув 1, мы прерываем операцию,
// и вызов возвращает ошибку вместо вечного ожидания.
//
// ВАЖНО: контекст обязан жить дольше, чем используется AVFormatContext
// (FFmpeg хранит только указатель) — размещать на стеке функции сессии.
#include <atomic>
#include <chrono>
#include <limits>

namespace avx {

class Interrupt {
public:
    // running/reload — флаги модуля: остановка и смена настроек прерывают
    // чтение сразу, а не через полминуты по таймауту (иначе docker stop
    // не укладывался в stop_grace_period при мёртвой камере)
    explicit Interrupt(const std::atomic<bool>* running = nullptr,
                       const std::atomic<bool>* reload = nullptr)
        : running_(running), reload_(reload) {}

    static long long now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    // взвести таймер: операция обязана уложиться в sec секунд
    void arm_seconds(int sec) { deadline_ms_ = now_ms() + sec * 1000LL; }

    // сигнатура совместима с AVIOInterruptCB (int(void*))
    static int check(void* opaque) {
        const auto* self = static_cast<const Interrupt*>(opaque);
        if (self->running_ && !self->running_->load()) return 1;
        if (self->reload_ && self->reload_->load()) return 1;
        return now_ms() > self->deadline_ms_.load() ? 1 : 0;
    }

private:
    const std::atomic<bool>* running_;
    const std::atomic<bool>* reload_;
    // монотонный дедлайн в мс; LLONG_MAX = дедлайн не активен
    std::atomic<long long> deadline_ms_{std::numeric_limits<long long>::max()};
};

}  // namespace avx

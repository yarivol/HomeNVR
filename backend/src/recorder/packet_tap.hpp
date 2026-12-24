#pragma once
// Отвод от рекордера: те же пакеты камеры отдаются эфиру (в stdin его ffmpeg) или
// детектору движения, без второго подключения к камере. Рекордер на отводе никогда
// не ждёт: не успевает получатель, значит, отвод закрывается, а тот начнёт заново.
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "../camera/av_utils.hpp"

extern "C" {
#include <libavformat/avformat.h>
}

class PacketTap {
public:
    explicit PacketTap(const char* who) : who_(who) {}
    ~PacketTap() { close(); }
    PacketTap(const PacketTap&) = delete;
    PacketTap& operator=(const PacketTap&) = delete;

    // Поток получателя: дескриптор, из которого читать (закрывает его получатель), -1 — не вышло
    int open(bool with_audio);
    void close();

    // Поток рекордера
    void push(const AVFormatContext* in, int video, int audio, const AVPacket* pkt);

private:
    bool start(const AVFormatContext* in, int video, int audio);
    void drain();
    void shut();
    static int on_write(void* self, const std::uint8_t* data, int size);

    const char* who_;
    std::mutex mutex_;
    int fd_ = -1;
    bool with_audio_ = false;
    AVFormatContext* mux_ = nullptr;
    std::string buffer_;
    std::vector<std::int64_t> last_dts_;
};

// Другой конец отвода для чтения внутри программы. Ожидание прерывается через irq
class TapReader {
public:
    TapReader(int fd, avx::Interrupt& irq);
    ~TapReader();
    TapReader(const TapReader&) = delete;
    TapReader& operator=(const TapReader&) = delete;

    AVIOContext* io() { return io_; }

private:
    static int on_read(void* self, std::uint8_t* data, int size);

    int fd_;
    avx::Interrupt& irq_;
    AVIOContext* io_ = nullptr;
};

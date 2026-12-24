#pragma once
// Отвод от рекордера: те же пакеты камеры отдаются ffmpeg живого эфира через
// его stdin, без второго подключения к камере. Рекордер на отводе никогда не ждёт:
// не успевает эфир, значит, отвод закрывается, а эфир начнёт заново.
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
}

class PacketTap {
public:
    PacketTap() = default;
    ~PacketTap() { close(); }
    PacketTap(const PacketTap&) = delete;
    PacketTap& operator=(const PacketTap&) = delete;

    // Поток эфира: дескриптор для stdin ffmpeg (закрывает его вызвавший), -1 — не вышло
    int open(bool with_audio);
    void close();

    // Поток рекордера
    void push(const AVFormatContext* in, int video, int audio, const AVPacket* pkt);

private:
    bool start(const AVFormatContext* in, int video, int audio);
    void drain();
    void shut();
    static int on_write(void* self, const std::uint8_t* data, int size);

    std::mutex mutex_;
    int fd_ = -1;
    bool with_audio_ = false;
    AVFormatContext* mux_ = nullptr;
    std::string buffer_;
    std::vector<std::int64_t> last_dts_;
};

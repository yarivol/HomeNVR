#pragma once
// Перекодирование звука камеры в AAC (ТЗ §73.7).
// Почти все камеры отдают G.711 (pcm_alaw/pcm_mulaw), а контейнер MP4 его не
// поддерживает: avformat_write_header падал, и запись не начиналась вообще.
#include <cstdint>
#include <functional>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libswresample/swresample.h>
}

class AudioTranscoder {
public:
    using Sink = std::function<void(AVPacket*)>;

    AudioTranscoder() = default;
    ~AudioTranscoder();
    AudioTranscoder(const AudioTranscoder&) = delete;
    AudioTranscoder& operator=(const AudioTranscoder&) = delete;

    bool init(const AVCodecParameters* par);
    // rel_us — время пакета от начала сегмента, мкс. Пакеты в sink — в time_base()
    void push(const AVPacket* pkt, std::int64_t rel_us, const Sink& sink);
    void flush(const Sink& sink);

    const AVCodecContext* encoder() const { return enc_; }
    AVRational time_base() const { return enc_->time_base; }

private:
    bool ensure_resampler(const AVFrame* f);
    void encode(AVFrame* f, const Sink& sink);
    void encode_ready(const Sink& sink, bool all);

    AVCodecContext* dec_ = nullptr;
    AVCodecContext* enc_ = nullptr;
    SwrContext* swr_ = nullptr;
    AVAudioFifo* fifo_ = nullptr;
    std::int64_t next_pts_ = AV_NOPTS_VALUE;  // в сэмплах, время головы fifo
};

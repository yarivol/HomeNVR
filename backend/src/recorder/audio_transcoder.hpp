#pragma once
// Перекодирование звука камеры в AAC (ТЗ §73.7).
// Почти все камеры отдают G.711 (pcm_alaw/pcm_mulaw), а контейнер MP4 его не
// поддерживает: avformat_write_header падал, и запись не начиналась вообще.
// Паузы в звуке заполняются тишиной: браузер не играет видео там, где у дорожки
// звука дыра, и архив с выключенным на ходу микрофоном не открывался бы.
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
    // Дописывает тишину, если звук отстал от видео: его время — video_us
    void keep_up(std::int64_t video_us, const Sink& sink);
    // Конец сегмента: звук заканчивается вместе с видео
    void finish(std::int64_t video_us, const Sink& sink);

    const AVCodecContext* encoder() const { return enc_; }
    AVRational time_base() const { return enc_->time_base; }

private:
    bool ensure_resampler(const AVFrame* f);
    // тишина до указанного сэмпла от начала сегмента
    void silence_until(std::int64_t sample, const Sink& sink);
    std::int64_t end() const { return next_pts_ + av_audio_fifo_size(fifo_); }
    void encode(AVFrame* f, const Sink& sink);
    void encode_ready(const Sink& sink, bool all);

    AVCodecContext* dec_ = nullptr;
    AVCodecContext* enc_ = nullptr;
    SwrContext* swr_ = nullptr;
    AVAudioFifo* fifo_ = nullptr;
    std::int64_t next_pts_ = 0;  // в сэмплах, время головы fifo
};

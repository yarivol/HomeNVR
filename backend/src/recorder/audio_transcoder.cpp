#include "audio_transcoder.hpp"

#include <spdlog/spdlog.h>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
}

namespace {
// 44.1 кГц, а не родные 8 кГц: AAC с низкой частотой браузеры играют через раз
constexpr int kRate = 44100;
// Звук приходит с опозданием, это ещё не пауза. Отстал сильнее — его нет
constexpr std::int64_t kMaxLag = kRate * 3 / 2, kLagAfterFill = kRate / 2;

std::int64_t to_samples(std::int64_t us) { return av_rescale(us, kRate, 1000000); }
}  // namespace

AudioTranscoder::~AudioTranscoder() {
    if (fifo_) av_audio_fifo_free(fifo_);
    swr_free(&swr_);
    avcodec_free_context(&dec_);
    avcodec_free_context(&enc_);
}

bool AudioTranscoder::init(const AVCodecParameters* par) {
    const AVCodec* d = avcodec_find_decoder(par->codec_id);
    const AVCodec* e = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!d || !e) return false;

    dec_ = avcodec_alloc_context3(d);
    if (!dec_ || avcodec_parameters_to_context(dec_, par) < 0) return false;
    if (dec_->ch_layout.nb_channels <= 0) av_channel_layout_default(&dec_->ch_layout, 1);
    if (dec_->sample_rate <= 0) dec_->sample_rate = 8000;
    if (avcodec_open2(dec_, d, nullptr) < 0) return false;

    enc_ = avcodec_alloc_context3(e);
    if (!enc_) return false;
    enc_->sample_rate = kRate;
    enc_->sample_fmt = AV_SAMPLE_FMT_FLTP;
    av_channel_layout_default(&enc_->ch_layout, dec_->ch_layout.nb_channels >= 2 ? 2 : 1);
    enc_->bit_rate = 64000;
    enc_->time_base = {1, kRate};
    enc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(enc_, e, nullptr) < 0) return false;

    fifo_ = av_audio_fifo_alloc(enc_->sample_fmt, enc_->ch_layout.nb_channels, kRate);
    return fifo_ != nullptr;
}

bool AudioTranscoder::ensure_resampler(const AVFrame* f) {
    if (swr_) return true;
    AVChannelLayout in{};
    av_channel_layout_default(&in, f->ch_layout.nb_channels > 0 ? f->ch_layout.nb_channels : 1);
    const int rc = swr_alloc_set_opts2(&swr_, &enc_->ch_layout, enc_->sample_fmt, kRate, &in,
                                       static_cast<AVSampleFormat>(f->format), f->sample_rate, 0,
                                       nullptr);
    if (rc < 0 || swr_init(swr_) < 0) {
        swr_free(&swr_);
        return false;
    }
    return true;
}

void AudioTranscoder::push(const AVPacket* pkt, std::int64_t rel_us, const Sink& sink) {
    if (avcodec_send_packet(dec_, pkt) < 0) return;
    AVFrame* f = av_frame_alloc();
    while (avcodec_receive_frame(dec_, f) == 0) {
        if (!ensure_resampler(f)) break;

        // следуем за камерой, если разошлись больше чем на 200 мс (потеря пакетов,
        // поправка часов), но никогда не идём назад
        if (to_samples(rel_us) > end() + kRate / 5) silence_until(to_samples(rel_us), sink);

        const int max_out = swr_get_out_samples(swr_, f->nb_samples);
        std::uint8_t** buf = nullptr;
        if (max_out > 0 && av_samples_alloc_array_and_samples(&buf, nullptr, enc_->ch_layout.nb_channels,
                                                              max_out, enc_->sample_fmt, 0) >= 0) {
            const int n = swr_convert(swr_, buf, max_out,
                                      const_cast<const std::uint8_t**>(f->extended_data), f->nb_samples);
            if (n > 0) av_audio_fifo_write(fifo_, reinterpret_cast<void**>(buf), n);
            av_freep(&buf[0]);
            av_freep(&buf);
        }
        encode_ready(sink, false);
    }
    av_frame_free(&f);
}

void AudioTranscoder::encode_ready(const Sink& sink, bool all) {
    while (av_audio_fifo_size(fifo_) >= enc_->frame_size || (all && av_audio_fifo_size(fifo_) > 0)) {
        AVFrame* out = av_frame_alloc();
        out->nb_samples = std::min(av_audio_fifo_size(fifo_), enc_->frame_size);
        out->format = enc_->sample_fmt;
        out->sample_rate = kRate;
        av_channel_layout_copy(&out->ch_layout, &enc_->ch_layout);
        if (av_frame_get_buffer(out, 0) < 0) {
            av_frame_free(&out);
            return;
        }
        av_audio_fifo_read(fifo_, reinterpret_cast<void**>(out->data), out->nb_samples);
        out->pts = next_pts_;
        next_pts_ += out->nb_samples;
        encode(out, sink);
        av_frame_free(&out);
    }
}

void AudioTranscoder::encode(AVFrame* f, const Sink& sink) {
    if (avcodec_send_frame(enc_, f) < 0) return;
    AVPacket* pkt = av_packet_alloc();
    while (avcodec_receive_packet(enc_, pkt) == 0) {
        sink(pkt);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
}

void AudioTranscoder::silence_until(std::int64_t sample, const Sink& sink) {
    while (end() < sample) {
        const int n = static_cast<int>(std::min<std::int64_t>(sample - end(), kRate));
        std::uint8_t** buf = nullptr;
        if (av_samples_alloc_array_and_samples(&buf, nullptr, enc_->ch_layout.nb_channels, n, enc_->sample_fmt, 0) < 0)
            return;
        av_samples_set_silence(buf, 0, n, enc_->ch_layout.nb_channels, enc_->sample_fmt);
        const int written = av_audio_fifo_write(fifo_, reinterpret_cast<void**>(buf), n);
        av_freep(&buf[0]);
        av_freep(&buf);
        if (written < n) return;
        encode_ready(sink, false);
    }
}

void AudioTranscoder::keep_up(std::int64_t video_us, const Sink& sink) {
    const std::int64_t now = to_samples(video_us);
    if (now - end() > kMaxLag) silence_until(now - kLagAfterFill, sink);
}

void AudioTranscoder::finish(std::int64_t video_us, const Sink& sink) {
    silence_until(to_samples(video_us), sink);
    encode_ready(sink, true);
    encode(nullptr, sink);
}

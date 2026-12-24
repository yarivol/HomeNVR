#include "rtsp_probe.hpp"

#include <spdlog/spdlog.h>

#include <chrono>

#include "av_utils.hpp"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
}

namespace rtsp {

namespace {
// столько после первого кадра ждём объявленный звук
constexpr auto kAudioWait = std::chrono::seconds(3);
}  // namespace

// URL содержит credentials — никогда не логируем его (ТЗ §58)
bool probe(const std::string& url, int timeout_sec, const std::atomic<bool>* keep_running,
           std::string* codec, bool* rejected, Audio* audio, int* error) {
    AVFormatContext* fmt = avformat_alloc_context();
    if (!fmt) return false;

    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rtsp_transport", "tcp", 0);
    av_dict_set(&opts, "timeout", std::to_string(timeout_sec * 1'000'000).c_str(), 0);
    av_dict_set(&opts, "max_delay", "500000", 0);

    // жёсткий потолок всей операции: мёртвое соединение не должно
    // блокировать поток менеджера камеры
    avx::Interrupt irq(keep_running);
    fmt->interrupt_callback = {&avx::Interrupt::check, &irq};
    irq.arm_seconds(timeout_sec + 5);

    bool ok = false, heard = false;
    if (audio) *audio = Audio::None;
    const int rc = avformat_open_input(&fmt, url.c_str(), nullptr, &opts);
    const bool denied = rc == AVERROR_HTTP_UNAUTHORIZED || rc == AVERROR_HTTP_FORBIDDEN;
    if (rejected) *rejected = denied;
    if (error) *error = rc;
    if (rc == 0) {
        if (avformat_find_stream_info(fmt, nullptr) >= 0) {
            AVPacket* pkt = av_packet_alloc();
            bool has_audio = false;
            for (unsigned i = 0; i < fmt->nb_streams; ++i)
                has_audio |= fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
            const bool want_audio = audio && has_audio;
            std::chrono::steady_clock::time_point first_frame;
            // ждём первый видеопакет, пока не выйдет время. Считать пакеты нельзя:
            // звук шлёт их по 50 в секунду, а кадр бывает и один в секунду
            while ((!ok || (want_audio && !heard && std::chrono::steady_clock::now() - first_frame < kAudioWait)) &&
                   av_read_frame(fmt, pkt) >= 0) {
                const auto* par = fmt->streams[pkt->stream_index]->codecpar;
                if (par->codec_type == AVMEDIA_TYPE_AUDIO) heard = true;
                if (par->codec_type == AVMEDIA_TYPE_VIDEO && !ok) {
                    first_frame = std::chrono::steady_clock::now();
                    spdlog::debug("rtsp probe ok: {}x{}, codec_id={}",
                                 par->width, par->height, static_cast<int>(par->codec_id));
                    if (codec) *codec = avcodec_get_name(par->codec_id);
                    ok = true;
                }
                av_packet_unref(pkt);
            }
            av_packet_free(&pkt);
            if (want_audio) *audio = heard ? Audio::Playing : Audio::Silent;
        } else {
            spdlog::warn("rtsp probe: no stream info");
        }
    } else {
        spdlog::warn("rtsp probe: {}", denied ? "camera rejected login or password" : "connection failed");
    }

    av_dict_free(&opts);
    avformat_close_input(&fmt);
    return ok;
}

}  // namespace rtsp

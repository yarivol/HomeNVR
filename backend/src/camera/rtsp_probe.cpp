#include "rtsp_probe.hpp"

#include <spdlog/spdlog.h>

#include "av_utils.hpp"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
}

namespace rtsp {

// URL содержит credentials — никогда не логируем его (ТЗ §58)
bool probe(const std::string& url, int timeout_sec, const std::atomic<bool>* keep_running,
           std::string* codec, bool* rejected) {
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

    bool ok = false;
    const int rc = avformat_open_input(&fmt, url.c_str(), nullptr, &opts);
    const bool denied = rc == AVERROR_HTTP_UNAUTHORIZED || rc == AVERROR_HTTP_FORBIDDEN;
    if (rejected) *rejected = denied;
    if (rc == 0) {
        if (avformat_find_stream_info(fmt, nullptr) >= 0) {
            AVPacket* pkt = av_packet_alloc();
            // ждём первый видеопакет, пока не выйдет время. Считать пакеты нельзя:
            // звук шлёт их по 50 в секунду, а кадр бывает и один в секунду
            while (!ok && av_read_frame(fmt, pkt) >= 0) {
                const auto* par = fmt->streams[pkt->stream_index]->codecpar;
                if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
                    spdlog::debug("rtsp probe ok: {}x{}, codec_id={}",
                                 par->width, par->height, static_cast<int>(par->codec_id));
                    if (codec) *codec = avcodec_get_name(par->codec_id);
                    ok = true;
                }
                av_packet_unref(pkt);
            }
            av_packet_free(&pkt);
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

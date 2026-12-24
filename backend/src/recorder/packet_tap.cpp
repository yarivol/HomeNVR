#include "packet_tap.hpp"

#include <fcntl.h>
#include <poll.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

namespace {
// несколько секунд даже у 4K; больше — эфир завис
constexpr std::size_t kMaxBuffer = 32u << 20;
constexpr int kIoBuffer = 64 * 1024;
}  // namespace

int PacketTap::open(bool with_audio) {
    std::lock_guard lock(mutex_);
    shut();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) return -1;
    fd_ = fds[0];
    with_audio_ = with_audio;
    return fds[1];
}

void PacketTap::close() {
    std::lock_guard lock(mutex_);
    shut();
}

void PacketTap::shut() {
    if (mux_) {
        if (mux_->pb) {
            av_freep(&mux_->pb->buffer);
            avio_context_free(&mux_->pb);
        }
        avformat_free_context(mux_);
        mux_ = nullptr;
    }
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    buffer_.clear();
}

int PacketTap::on_write(void* self, const std::uint8_t* data, int size) {
    static_cast<PacketTap*>(self)->buffer_.append(reinterpret_cast<const char*>(data), static_cast<std::size_t>(size));
    return size;
}

bool PacketTap::start(const AVFormatContext* in, int video, int audio) {
    if (avformat_alloc_output_context2(&mux_, nullptr, "nut", nullptr) < 0) return false;
    auto* io = static_cast<unsigned char*>(av_malloc(kIoBuffer));
    mux_->pb = io ? avio_alloc_context(io, kIoBuffer, 1, this, nullptr, &PacketTap::on_write, nullptr) : nullptr;
    if (!mux_->pb) {
        av_free(io);
        return false;
    }
    mux_->flags |= AVFMT_FLAG_CUSTOM_IO;
    for (const int i : {video, with_audio_ ? audio : -1}) {
        if (i < 0) continue;
        AVStream* s = avformat_new_stream(mux_, nullptr);
        if (!s || avcodec_parameters_copy(s->codecpar, in->streams[i]->codecpar) < 0) return false;
        s->codecpar->codec_tag = 0;
        s->time_base = in->streams[i]->time_base;
    }
    last_dts_.assign(mux_->nb_streams, AV_NOPTS_VALUE);
    // без этого NUT копит указатель для перемотки по обе стороны отвода: 20 МБ в час
    mux_->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "syncpoints", "none", 0);
    av_dict_set(&opts, "write_index", "0", 0);
    const int rc = avformat_write_header(mux_, &opts);
    av_dict_free(&opts);
    return rc >= 0;
}

void PacketTap::push(const AVFormatContext* in, int video, int audio, const AVPacket* src) {
    std::lock_guard lock(mutex_);
    if (fd_ < 0) return;
    const bool is_video = src->stream_index == video;
    if (!is_video && src->stream_index != audio) return;
    if (!mux_) {
        if (!is_video || !(src->flags & AV_PKT_FLAG_KEY)) return;
        if (!start(in, video, audio)) {
            spdlog::warn("{}: видео от рекордера не упаковать", who_);
            shut();
            return;
        }
    }
    const unsigned out = is_video ? 0 : 1;
    if (out >= mux_->nb_streams) return;
    const std::int64_t dts = src->dts != AV_NOPTS_VALUE ? src->dts : src->pts;
    if (dts == AV_NOPTS_VALUE) return;

    AVPacket* pkt = av_packet_clone(src);
    if (!pkt) return;
    pkt->dts = dts;
    if (pkt->pts == AV_NOPTS_VALUE) pkt->pts = dts;
    av_packet_rescale_ts(pkt, in->streams[src->stream_index]->time_base, mux_->streams[out]->time_base);
    auto& last = last_dts_[out];
    if (last != AV_NOPTS_VALUE && pkt->dts <= last) pkt->dts = last + 1;
    pkt->pts = std::max(pkt->pts, pkt->dts);
    last = pkt->dts;
    pkt->stream_index = static_cast<int>(out);
    pkt->pos = -1;
    av_write_frame(mux_, pkt);
    av_packet_free(&pkt);
    avio_flush(mux_->pb);
    drain();
}

void PacketTap::drain() {
    std::size_t sent = 0;
    while (sent < buffer_.size()) {
        const auto n = send(fd_, buffer_.data() + sent, buffer_.size() - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            shut();  // получатель ушёл
            return;
        }
    }
    buffer_.erase(0, sent);
    if (buffer_.size() > kMaxBuffer) {
        spdlog::warn("{}: не успеваем за рекордером, начинаем заново", who_);
        shut();
    }
}

TapReader::TapReader(int fd, avx::Interrupt& irq) : fd_(fd), irq_(irq) {
    auto* buf = static_cast<unsigned char*>(av_malloc(kIoBuffer));
    if (buf) io_ = avio_alloc_context(buf, kIoBuffer, 0, this, &TapReader::on_read, nullptr, nullptr);
    if (!io_) av_free(buf);
}

TapReader::~TapReader() {
    if (io_) av_freep(&io_->buffer);
    avio_context_free(&io_);
    ::close(fd_);
}

int TapReader::on_read(void* self, std::uint8_t* data, int size) {
    auto* r = static_cast<TapReader*>(self);
    while (!avx::Interrupt::check(&r->irq_)) {
        pollfd p{r->fd_, POLLIN, 0};
        if (poll(&p, 1, 200) <= 0) continue;
        const auto n = read(r->fd_, data, static_cast<std::size_t>(size));
        if (n > 0) return static_cast<int>(n);
        if (n == 0) return AVERROR_EOF;
        if (errno != EINTR && errno != EAGAIN) return AVERROR(errno);
    }
    return AVERROR_EXIT;
}

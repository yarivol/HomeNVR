#include "segment_recorder.hpp"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cmath>
#include <deque>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}

#include "../camera/av_utils.hpp"
#include "../media/archive_range.hpp"

namespace {
constexpr int kReconnectSec = 10;
// поток шёл дольше этого — обрыв случайный, переподключаемся сразу
constexpr auto kStableSession = std::chrono::seconds(60);
constexpr auto kWorkedSession = std::chrono::seconds(10);
// таймауты RTSP-операций: подключение/установление и чтение кадра
constexpr int kOpenTimeoutSec = 20;
constexpr int kReadTimeoutSec = 30;
constexpr long long kAliveMs = 10'000;
constexpr long long kAudioGapMs = 5'000;
// страховка pre-buffer при немонотонных pts (6000 пакетов ≈ 100+ с видео)
constexpr size_t kPrebufMaxPackets = 6000;
// Детектор молчит весь cooldown после события; запись держим чуть дольше,
// чтобы новое движение подхватило тот же сегмент, а не открыло дыру в архиве
constexpr int kCooldownOverlapSec = 2;
// скачок времени потока (камера перевела часы) — начинаем новый сегмент
constexpr double kMaxJumpSec = 10;

// Входной RTSP-поток: закрывается сам при выходе из сессии
struct Input {
    AVFormatContext* ctx = nullptr;
    int video = -1, audio = -1;
    Miss miss = Miss::Refused;

    ~Input() { avformat_close_input(&ctx); }

    bool open(const std::string& url, avx::Interrupt& irq) {
        ctx = avformat_alloc_context();
        if (!ctx) return false;
        ctx->interrupt_callback = {&avx::Interrupt::check, &irq};

        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "rtsp_transport", "tcp", 0);
        av_dict_set(&opts, "timeout", "10000000", 0);  // камера молчит 10 с (в мкс) — соединение мёртвое
        av_dict_set(&opts, "max_delay", "500000", 0);
        irq.arm_seconds(kOpenTimeoutSec);
        const int rc = avformat_open_input(&ctx, url.c_str(), nullptr, &opts);
        av_dict_free(&opts);
        if (rc < 0) {
            miss = miss_of(rc);
            spdlog::warn("recorder: cannot open stream");
            return false;
        }
        irq.arm_seconds(kOpenTimeoutSec);
        if (avformat_find_stream_info(ctx, nullptr) < 0) return false;

        for (unsigned i = 0; i < ctx->nb_streams; ++i) {
            const auto type = ctx->streams[i]->codecpar->codec_type;
            if (type == AVMEDIA_TYPE_VIDEO && video < 0) video = static_cast<int>(i);
            if (type == AVMEDIA_TYPE_AUDIO && audio < 0) audio = static_cast<int>(i);
        }
        if (video < 0) spdlog::warn("recorder: no video stream");
        return video >= 0;
    }
};

// Кольцевой буфер последних секунд потока (ТЗ §25). Голова — всегда кейфрейм,
// иначе начало сегмента не декодируется.
class PreBuffer {
public:
    ~PreBuffer() { clear(); }

    void push(const AVPacket* pkt, bool is_video, double sec) {
        const bool key = is_video && (pkt->flags & AV_PKT_FLAG_KEY);
        if (items_.empty() && !key) return;
        AVPacket* copy = av_packet_clone(pkt);
        if (copy) items_.push_back({copy, key, is_video, sec});
    }

    // Выбрасываем самый старый GOP, только если и без него остаётся не меньше
    // keep_sec. Поэтому даже при длинном GOP (10+ с у H.265+) буфер не пустеет.
    void prune(double keep_sec) {
        while (true) {
            size_t next_key = 0;
            for (size_t i = 1; i < items_.size() && !next_key; ++i)
                if (items_[i].key) next_key = i;
            if (!next_key) break;
            if (span_from(next_key) < keep_sec && items_.size() <= kPrebufMaxPackets) break;
            drop(next_key);
        }
        if (items_.size() > 2 * kPrebufMaxPackets) clear();
    }

    bool empty() const { return items_.empty(); }
    double span_sec() const { return items_.empty() ? 0 : span_from(0); }

    template <typename F>
    void drain(F&& fn) {
        for (auto& it : items_) fn(it.pkt);
        clear();
    }

    void clear() { drop(items_.size()); }

private:
    struct Item {
        AVPacket* pkt;
        bool key, video;
        double sec;
    };

    double span_from(size_t i) const {
        for (auto it = items_.rbegin(); it != items_.rend(); ++it)
            if (it->video) return std::max(0.0, it->sec - items_[i].sec);
        return 0;
    }
    void drop(size_t n) {
        for (; n > 0; --n) {
            av_packet_free(&items_.front().pkt);
            items_.pop_front();
        }
    }

    std::deque<Item> items_;
};

struct PacketHolder {
    AVPacket* p = av_packet_alloc();
    ~PacketHolder() { av_packet_free(&p); }
};
}  // namespace

SegmentRecorder::SegmentRecorder(db::Database& db, std::string recordings_path)
    : db_(db), root_(std::move(recordings_path)), writer_(db, root_) {}

std::string SegmentRecorder::state_str() const {
    const int state = state_;
    if (disk_failed() && state != kStopped) return "error";
    switch (state) {
        case kRunning: return "running";
        case kError: return "error";
        case kArmed: return "armed";
        default: return "stopped";
    }
}

bool SegmentRecorder::receiving() const {
    const long long last = last_packet_ms_.load();
    return last > 0 && avx::Interrupt::now_ms() - last < kAliveMs;
}

double SegmentRecorder::audio_steady_sec() const {
    const long long now = avx::Interrupt::now_ms();
    return now - last_audio_ms_ > kAudioGapMs ? 0 : static_cast<double>(now - audio_since_ms_) / 1000;
}

void SegmentRecorder::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread([this] { run(); });
    spdlog::info("recorder started");
}

void SegmentRecorder::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void SegmentRecorder::reload() { reload_requested_ = true; }

void SegmentRecorder::emit(const char* event) {
    if (event_fn_) event_fn_(event, "{}");
}

std::string SegmentRecorder::current_url() {
    std::lock_guard lock(mutex_);
    if (!url_provider_) return "";
    try {
        return url_provider_();
    } catch (const std::exception& e) {
        spdlog::error("recorder url provider failed: {}", e.what());
        return "";
    }
}

// Пока база недоступна, действуют прежние значения: иначе камера, пропавшая в это время, после
// возвращения писалась бы не в том режиме
std::string SegmentRecorder::setting(const char* key, const std::string& fallback) {
    auto& value = settings_.try_emplace(key, fallback).first->second;
    try {
        // #>> '{}' — строка без кавычек JSON
        value = db_.tx([&](pqxx::work& w) {
            return w.exec_params("SELECT value #>> '{}' FROM system_settings WHERE key=$1", key)[0][0]
                .as<std::string>();
        });
    } catch (const std::exception& e) {
        spdlog::warn("recorder: настройка {} не прочитана, остаётся {}: {}", key, value, e.what());
    }
    return value;
}

int SegmentRecorder::setting_int(const char* key, int fallback) {
    try {
        return std::stoi(setting(key, std::to_string(fallback)));
    } catch (const std::exception&) {
        return fallback;
    }
}

// Уведомления от MotionDetector (поток детектора — только атомики, без блокировок)
void SegmentRecorder::on_motion_event(const std::string& event) {
    if (event == "motion.started") {
        motion_active_ = true;
    } else if (event == "motion.ended") {
        last_motion_end_ms_ = avx::Interrupt::now_ms();
        motion_active_ = false;
    }
}

bool SegmentRecorder::motion_now(int cooldown_sec) const {
    if (motion_active_.load()) return true;
    const long long ended = last_motion_end_ms_.load();
    return ended > 0 && avx::Interrupt::now_ms() - ended < cooldown_sec * 1000LL;
}

bool SegmentRecorder::interruptible_sleep(int seconds) {
    wake_ = false;
    for (int i = 0; i < seconds * 10 && running_ && !reload_requested_; ++i) {
        if (wake_) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

void SegmentRecorder::run() {
    bool retried = false;
    while (running_) {
        reload_requested_ = false;

        const std::string url = current_url();
        if (url.empty()) {
            state_ = kStopped;
            interruptible_sleep(5);
            continue;
        }

        bool ok = false;
        const auto started = std::chrono::steady_clock::now();
        try {
            ok = record_session(url, setting("recording_mode", "continuous") == "motion");
        } catch (const std::exception& e) {
            spdlog::error("recorder: {}", e.what());
        }
        // сессия закончилась (любым путём) — файл и строка в БД закрываются здесь
        const bool was_recording = writer_.is_open();
        writer_.close();
        live_tap_.close();
        motion_tap_.close();
        const bool connected = last_packet_ms_ != 0;
        last_packet_ms_ = 0;
        if (sharing_ && connected) sharing_->recorder_lost(!ok && running_ && !reload_requested_);
        state_ = kStopped;
        if (was_recording) emit("recording.stopped");

        if (!ok && running_ && !reload_requested_) {
            state_ = kError;
            emit("recording.error");
            if (sharing_ && !connected) {
                if (miss_ != Miss::Broken && refusals_.failed(others_ms_())) sharing_->refused("запись");
                sharing_->recorder_failed(miss_);
            }
            const auto lasted = std::chrono::steady_clock::now() - started;
            const bool stable = lasted > kStableSession;
            if (connected && lasted > kWorkedSession) retried = false;
            // первый повтор скорый: после перезапуска камера ещё держит прошлое подключение
            const bool found = interruptible_sleep(stable ? 1 : retried ? kReconnectSec : 2);
            retried = !stable && !found;
        }
    }
    state_ = kStopped;
}

bool SegmentRecorder::record_session(const std::string& url, bool by_motion) {
    // до подключения: база может отвечать медленно, а камера ждать не будет
    const int segment_sec = setting_int("segment_duration_sec", 300);
    const int pre_buffer_sec = setting_int("pre_buffer_sec", 10);
    const int cooldown_sec = setting_int("motion_cooldown_sec", 10) + kCooldownOverlapSec;

    avx::Interrupt irq(&running_, &reload_requested_);
    Input in;
    const bool opened = in.open(url, irq);
    miss_ = in.miss;
    if (!opened) return false;

    {
        std::lock_guard lock(mutex_);
        video_codec_ = avcodec_get_name(in.ctx->streams[in.video]->codecpar->codec_id);
    }

    PreBuffer prebuf;
    PacketHolder pkt;
    double last_video_sec = -1;

    // Диск не принимает видео. Камеру при этом читаем дальше: от этих же пакетов могут
    // работать эфир и поиск движения
    bool paused = no_space_;
    long long retry_ms = 0;
    const auto pause = [&](int retry_sec) {
        const bool was_recording = writer_.is_open();
        writer_.close();
        prebuf.clear();
        paused = true;
        retry_ms = avx::Interrupt::now_ms() + retry_sec * 1000LL;
        state_ = kError;
        if (was_recording) emit("recording.stopped");
        emit("recording.error");
    };

    if (by_motion && !paused) {
        state_ = kArmed;
        spdlog::info("motion recording armed (pre-buffer {}s)", pre_buffer_sec);
    }
    if (paused) state_ = kError;

    // Кадры обязаны приходить: молчание камеры — это обрыв. Звук не в счёт, иначе
    // камера с зависшим видео считалась бы живой
    irq.arm_seconds(kReadTimeoutSec);
    while (running_ && !reload_requested_) {
        av_packet_unref(pkt.p);
        if (av_read_frame(in.ctx, pkt.p) < 0) {
            if (!running_ || reload_requested_) break;
            spdlog::warn("recorder: stream read error");
            return false;
        }

        live_tap_.push(in.ctx, in.video, in.audio, pkt.p);
        motion_tap_.push(in.ctx, in.video, in.audio, pkt.p);
        const int si = pkt.p->stream_index;
        const bool is_video = si == in.video;
        if (!is_video && si != in.audio) continue;
        const bool key = is_video && (pkt.p->flags & AV_PKT_FLAG_KEY);

        const auto ts = pkt.p->dts != AV_NOPTS_VALUE ? pkt.p->dts : pkt.p->pts;
        const double sec = ts == AV_NOPTS_VALUE ? last_video_sec
                                                : ts * av_q2d(in.ctx->streams[si]->time_base);
        if (is_video) {
            irq.arm_seconds(kReadTimeoutSec);
            if (last_packet_ms_ == 0) {
                refusals_.clear();
                if (sharing_) sharing_->recorder_connected();
            }
            last_packet_ms_ = avx::Interrupt::now_ms();
            if (last_video_sec >= 0 && std::abs(sec - last_video_sec) > kMaxJumpSec) {
                spdlog::warn("recorder: скачок времени потока, начинаем новый сегмент");
                writer_.close();
                prebuf.clear();
            }
            last_video_sec = sec;
        } else {
            const long long now = avx::Interrupt::now_ms();
            if (now - last_audio_ms_ > kAudioGapMs) audio_since_ms_ = now;
            last_audio_ms_ = now;
        }
        if (!is_video && last_video_sec >= 0 && std::abs(sec - last_video_sec) > kMaxJumpSec) {
            // Камера перевела часы, и звук узнал об этом раньше видео. Разрыв в часы внутри
            // файла роняет весь процесс: в mp4-мультиплексоре ffmpeg на это стоит assert
            continue;
        }

        if (paused) {
            const long long now = avx::Interrupt::now_ms();
            if (!key || now < retry_ms) continue;
            retry_ms = now + 5000;
            // запас побольше нужен только после переполнения, чтобы запись не мигала на границе
            if (!media::can_record(root_, no_space_)) {
                no_space_ = true;
                continue;
            }
            paused = false;
            if (no_space_.exchange(false)) spdlog::info("recorder: место на диске появилось, запись продолжается");
            if (by_motion) state_ = kArmed;
        }

        // Начатый файл дописываем до опорного кадра: с него же начнётся буфер. Закрой мы файл
        // раньше, до этого кадра (у H.264+ до 20 с) новое движение было бы не с чего писать
        const bool finish_gop = writer_.is_open() && !key;
        if (by_motion && !finish_gop && !motion_now(cooldown_sec)) {
            if (writer_.is_open()) {
                writer_.close();
                state_ = kArmed;
                emit("recording.stopped");
            }
            prebuf.push(pkt.p, is_video, sec);
            // движение, найденное в эфире, приходит с опозданием: запас нужен больше
            if (key) prebuf.prune(pre_buffer_sec + (motion_lag_ ? motion_lag_() : 0));
            continue;
        }

        if (key && !media::can_record(root_)) {
            no_space_ = true;
            spdlog::error("recorder: на диске кончилось место, запись остановлена");
            pause(5);
            continue;
        }

        const double lead = prebuf.span_sec();
        // сегмент начинается с кейфрейма: либо он уже в pre-buffer, либо ждём
        const bool can_open = key || !prebuf.empty();
        // Часы сервера перевели (после включения их поправил NTP): у нового файла время
        // будет уже верным, а начатый остался бы со старым до конца
        const bool clock_changed = key && writer_.clock_changed();
        if (clock_changed) spdlog::warn("recorder: часы сервера переведены, начинаем новый файл");
        const bool rotate =
            writer_.is_open() && key && (clock_changed || writer_.elapsed_sec() >= segment_sec);
        if (!writer_.is_open() || rotate) {
            if (!can_open) continue;
            const bool first = state_ != kRunning;
            if (!writer_.open(in.ctx, in.video, in.audio, lead)) {
                if (!writer_.disk_failed()) return false;
                pause(kReconnectSec);
                continue;
            }
            if (first) {
                state_ = kRunning;
                emit("recording.started");
            }
            prebuf.drain([&](const AVPacket* p) { writer_.write(p); });
        }
        if (!writer_.write(pkt.p)) {
            if (!writer_.disk_failed()) return false;
            pause(kReconnectSec);
        }
    }
    return true;
}

#include "motion_detector.hpp"

#include <opencv2/opencv.hpp>
#include <spdlog/spdlog.h>

#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <optional>

#include "../camera/av_utils.hpp"
#include "live_clock.hpp"
#include "motion_analyzer.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libswscale/swscale.h>
}

namespace fs = std::filesystem;

namespace {
constexpr int kReconnectSec = 10;
constexpr int kReadTimeoutSec = 30;     // столько ждём следующий кадр
constexpr int kThumbWidth = 480;       // превью события (ТЗ §26)
constexpr size_t kMaxPending = 1000;    // событий в памяти, пока БД недоступна
// столько раз подряд не открылся суб-поток при живом основном — смотрим основной
constexpr int kSubTries = 2;
constexpr int kLiveTries = 10;  // эфира нет дольше полуминуты: ищем движение у рекордера
constexpr auto kBriefSession = std::chrono::seconds(30);

// Уменьшенная копия кадра. Контекст пересоздаётся, только если камера сменила
// размер или формат: со старым контекстом это чтение чужой памяти.
// sws_getCachedContext для этого не годится: форматы YUVJ (полный диапазон яркости,
// обычное дело у камер) он внутри подменяет и строит контекст заново на каждый кадр.
class Scaler {
public:
    explicit Scaler(AVPixelFormat to) : to_(to) {}
    ~Scaler() { sws_freeContext(ctx_); }
    Scaler(const Scaler&) = delete;
    Scaler& operator=(const Scaler&) = delete;

    bool scale(const AVFrame* f, cv::Mat& out) {
        if (!ctx_ || f->width != w_ || f->height != h_ || f->format != format_ || out.size() != size_) {
            sws_freeContext(ctx_);
            w_ = f->width;
            h_ = f->height;
            format_ = f->format;
            size_ = out.size();
            ctx_ = sws_getContext(w_, h_, static_cast<AVPixelFormat>(format_), size_.width, size_.height, to_,
                                  SWS_BILINEAR, nullptr, nullptr, nullptr);
        }
        if (!ctx_) return false;
        std::uint8_t* dst[1] = {out.data};
        const int stride[1] = {static_cast<int>(out.step)};
        return sws_scale(ctx_, f->data, f->linesize, 0, f->height, dst, stride) > 0;
    }

private:
    AVPixelFormat to_;
    SwsContext* ctx_ = nullptr;
    int w_ = 0, h_ = 0, format_ = -1;
    cv::Size size_;
};

double steady_sec() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Насколько начало последнего куска эфира отстаёт от настоящего момента, с
double live_delay(const std::string& playlist) {
    std::ifstream f(playlist);
    double last = 0;
    for (std::string line; std::getline(f, line);)
        if (line.rfind("#EXTINF:", 0) == 0) last = std::atof(line.c_str() + 8);
    std::error_code ec;
    const auto written = fs::last_write_time(playlist, ec);
    if (ec) return last;
    const double age = std::chrono::duration<double>(fs::file_time_type::clock::now() - written).count();
    return last + std::clamp(age, 0.0, 60.0);
}
}  // namespace

MotionDetector::MotionDetector(db::Database& db, std::string thumbnails_path)
    : db_(db), thumbnails_path_(std::move(thumbnails_path)) {}

void MotionDetector::start() {
    if (running_.exchange(true)) return;
    std::error_code ec;
    fs::create_directories(thumbnails_path_, ec);
    thread_ = std::thread([this] { run(); });
    spdlog::info("motion detector started");
}

void MotionDetector::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void MotionDetector::reload() { reload_requested_ = true; }

void MotionDetector::interruptible_sleep(int seconds) {
    for (int i = 0; i < seconds * 10 && running_ && !reload_requested_; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

bool MotionDetector::enabled() {
    try {
        enabled_ = db_.tx([](pqxx::work& w) {
            return w.exec("SELECT value::text FROM system_settings WHERE key='motion_enabled'")[0][0]
                       .as<std::string>() == "true";
        });
    } catch (...) {
        // база недоступна: включать выключенный поиск движения это не повод
    }
    return enabled_;
}

// При сбое БД остаются прежние значения: сбросив зоны на пустые, детектор
// начал бы реагировать на область, которую просили не трогать
void MotionDetector::load_settings() {
    try {
        settings_ = db_.tx([&](pqxx::work& w) {
            Settings s = settings_;
            for (const auto& row :
                 w.exec("SELECT key, value::text FROM system_settings WHERE key LIKE 'motion\\_%'")) {
                const auto key = row[0].as<std::string>(), value = row[1].as<std::string>();
                if (key == "motion_sensitivity") s.sensitivity = std::stod(value);
                else if (key == "motion_min_event_sec") s.min_event_sec = std::stoi(value);
                else if (key == "motion_cooldown_sec") s.cooldown_sec = std::stoi(value);
                else if (key == "motion_zones_detect") s.zones_detect = value;
                else if (key == "motion_zones_ignore") s.zones_ignore = value;
            }
            return s;
        });
    } catch (const std::exception& e) {
        spdlog::warn("motion: настройки не прочитаны, работаем с прежними: {}", e.what());
    }
}

std::string MotionDetector::url_from(const UrlProvider& provider) {
    std::lock_guard lock(mutex_);
    if (!provider) return "";
    try {
        return provider();
    } catch (const std::exception& e) {
        spdlog::error("motion url provider failed: {}", e.what());
        return "";
    }
}

bool MotionDetector::save_event(const Event& e) {
    // ВАЖНО: вызывать только ВНЕ лямбды другого db.tx (вложенный tx = самодедлок)
    try {
        db_.tx([&](pqxx::work& w) {
            // сегмент, в который попало начало события. +2 с: в режиме «по
            // движению» запись открывается чуть позже самого движения
            w.exec_params(
                "INSERT INTO motion_events (camera_id, recording_id, started_at, ended_at, "
                "duration, motion_score, thumbnail_path) "
                "SELECT 1, "
                "  (SELECT id FROM recordings WHERE camera_id=1 AND started_at <= to_timestamp($3) + interval '2 seconds' "
                "     AND COALESCE(ended_at, now()) > to_timestamp($3) ORDER BY started_at DESC LIMIT 1), "
                "  to_timestamp($3), to_timestamp($3) + make_interval(secs => $2), "
                "  make_interval(secs => $2), $1, NULLIF($4, '') "
                // связь с базой могла пропасть сразу после прошлой попытки, а событие уже там
                "WHERE NOT EXISTS (SELECT 1 FROM motion_events WHERE camera_id=1 AND started_at = to_timestamp($3))",
                e.score, e.span_sec, e.started, e.thumbnail);
        });
        return true;
    } catch (const std::exception& ex) {
        spdlog::error("motion event save failed: {}", ex.what());
        return false;
    }
}

// БД могла перезапускаться ровно в момент конца события: оно ждёт в памяти
void MotionDetector::save_pending() {
    while (!pending_.empty() && save_event(pending_.front())) pending_.pop_front();
    while (pending_.size() > kMaxPending) pending_.pop_front();
}

void MotionDetector::run() {
    int sub_fails = 0, live_fails = 0;
    while (running_) {
        if (reload_requested_.exchange(false)) sub_fails = 0;
        save_pending();

        if (!enabled()) {
            interruptible_sleep(5);
            continue;
        }
        std::string url = url_from(url_provider_);
        if (url.empty()) {
            interruptible_sleep(5);
            continue;
        }
        // Суб-поток в камере выключен или адрес неверный, а основной идёт:
        // иначе детектор молчал бы вечно, а запись по движению не включалась
        if (sub_fails >= kSubTries) {
            sub_fails = 0;  // оборвётся и основной — снова начнём с суб-потока
            const std::string main = url_from(main_url_provider_);
            if (!main.empty() && main != url) {
                spdlog::warn("motion: суб-поток не открывается, смотрим основной");
                url = main;
            }
        }

        auto source = Source::Camera;
        const auto level = sharing_ ? sharing_->level() : ConnectionSharing::kSeparate;
        if (level != ConnectionSharing::kSeparate) {
            // эфир обычно идёт со второго потока, его декодировать дешевле
            const std::string live = level == ConnectionSharing::kMotionFromLive ? live_url_provider_() : "";
            source = live.empty() || live_fails >= kLiveTries ? Source::Recorder : Source::Live;
            url = source == Source::Live ? live : "";
        } else if (sharing_ && sharing_->recorder_first()) {
            interruptible_sleep(1);
            continue;
        }

        bool ok = false;
        const auto started = std::chrono::steady_clock::now();
        const long long last_ms = last_camera_ms_;
        try {
            ok = detection_session(source, url);
        } catch (const std::exception& e) {  // OpenCV бросает cv::Exception
            spdlog::error("motion: {}", e.what());
            if (event_fn_) event_fn_("motion.ended", "{\"score\":0}");
        }
        if (ok) continue;
        const bool brief = std::chrono::steady_clock::now() - started < kBriefSession;
        if (source != Source::Camera) {
            live_fails = source == Source::Live && brief ? live_fails + 1 : 0;
            interruptible_sleep(3);  // эфир или запись перезапускается
            continue;
        }
        if (last_camera_ms_ != last_ms) refusals_.clear();
        else if (sharing_ && miss_ != Miss::Broken && refusals_.failed(others_ms_())) sharing_->refused("движение");
        sub_fails = brief && camera_alive_ && camera_alive_() ? sub_fails + 1 : 0;
        interruptible_sleep(brief ? kReconnectSec : 1);
    }
}

bool MotionDetector::detection_session(Source source, const std::string& url) {
    const bool from_live = source == Source::Live;
    avx::Interrupt irq(&running_, &reload_requested_);
    std::optional<TapReader> tap;
    AVFormatContext* in = avformat_alloc_context();
    const AVInputFormat* format = nullptr;
    AVDictionary* opts = nullptr;
    double first_frame = 0;  // когда снят первый кадр эфира
    fs::file_time_type playlist{};
    std::error_code ec;
    irq.arm_seconds(20);
    if (source == Source::Recorder) {
        const int fd = tap_->open(false);
        if (fd >= 0) tap.emplace(fd, irq);
        if (!tap || !tap->io()) {
            avformat_close_input(&in);
            return false;
        }
        in->pb = tap->io();
        format = av_find_input_format("nut");
        irq.arm_seconds(45);  // отвод начинается с опорного кадра, а он бывает раз в 20 с
    } else if (from_live) {
        av_dict_set(&opts, "live_start_index", "-1", 0);  // с самого свежего куска
        playlist = fs::last_write_time(url, ec);
        first_frame = steady_sec() - live_delay(url);
    } else {
        av_dict_set(&opts, "rtsp_transport", "tcp", 0);
        av_dict_set(&opts, "timeout", "10000000", 0);
        if (sharing_) sharing_->knock();
    }
    in->interrupt_callback = {&avx::Interrupt::check, &irq};

    miss_ = Miss::Refused;
    int rc = avformat_open_input(&in, url.c_str(), format, &opts);
    if (rc < 0) miss_ = miss_of(rc);
    // пока открывали, кончился ещё один кусок: от какого из них считать время, неизвестно
    else if (from_live && fs::last_write_time(url, ec) != playlist) rc = AVERROR(EAGAIN);
    // Формат из отвода известен сразу. Разбор «на всякий случай» копил бы до пяти секунд видео,
    // и движение в них досталось бы детектору одним мигом
    if (rc < 0 || (source != Source::Recorder && avformat_find_stream_info(in, nullptr) < 0)) {
        // эфира может не быть несколько секунд: он перезапускается
        if (running_ && !reload_requested_ && source == Source::Camera) spdlog::warn("motion: cannot open stream");
        av_dict_free(&opts);
        avformat_close_input(&in);
        return false;
    }
    av_dict_free(&opts);

    int video_idx = -1;
    for (unsigned i = 0; i < in->nb_streams; ++i)
        if (in->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && video_idx == -1)
            video_idx = static_cast<int>(i);
    if (video_idx == -1) {
        avformat_close_input(&in);
        return false;
    }

    const auto* codec = avcodec_find_decoder(in->streams[video_idx]->codecpar->codec_id);
    AVCodecContext* dec = avcodec_alloc_context3(codec);
    if (!codec || !dec ||
        avcodec_parameters_to_context(dec, in->streams[video_idx]->codecpar) < 0 ||
        avcodec_open2(dec, codec, nullptr) < 0) {
        spdlog::error("motion: decoder init failed");
        if (dec) avcodec_free_context(&dec);
        avformat_close_input(&in);
        return false;
    }

    Scaler to_gray(AV_PIX_FMT_GRAY8);   // -> серый 320x180 для анализа
    Scaler to_thumb(AV_PIX_FMT_BGR24);  // -> цветной кадр для превью

    spdlog::info("motion detection running");

    // Состояние детектора
    cv::Mat best_frame;             // цветной кадр с максимальным движением (thumbnail)
    bool in_event = false;
    double event_max_score = 0;
    // таймер тишины (steady): по нему событие ЗАКРЫВАЕТСЯ
    auto event_start = std::chrono::steady_clock::now();
    // фактические границы движения (wall clock) — пишутся в БД (H1 аудита):
    // раньше duration всегда = min_event_sec, started_at = «конец минус 3с»
    auto event_first_wall = std::chrono::system_clock::now();
    // длительность — по монотонным часам: перевод времени растягивал событие на часы
    auto event_first = std::chrono::steady_clock::now();
    auto event_last_motion = event_first;
    auto last_event_end = std::chrono::steady_clock::now() - std::chrono::hours(1);
    int frame_counter = 0;

    // Из эфира кадры приходят пачками по куску, поэтому время идёт по их меткам, а не
    // по часам. Плейлист записан, когда закончился последний кусок: отсюда и начало
    const double tb = av_q2d(in->streams[video_idx]->time_base);
    LiveClock clock(first_frame);
    lag_sec_ = from_live ? steady_sec() - first_frame : 0;

    // Настройки перечитываются раз в 300 кадров: запрос на каждый кадр
    // нагружал бы и БД, и API-потоки
    load_settings();
    MotionAnalyzer analyzer(settings_.sensitivity);
    auto apply_zones = [&] {
        analyzer.set_zones(parse_zones(settings_.zones_detect), parse_zones(settings_.zones_ignore));
    };
    apply_zones();

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool stream_ok = true;

    auto grab_thumb = [&]() {
        const int w = kThumbWidth;
        const int h = std::max(2, frame->height * w / std::max(1, frame->width)) & ~1;
        cv::Mat thumb(h, w, CV_8UC3);
        if (to_thumb.scale(frame, thumb)) best_frame = thumb;
    };

    // Конец события: сохранить (если длилось достаточно) и сообщить рекордеру.
    // motion.ended шлём всегда — по нему останавливается запись «по движению»
    auto finish_event = [&](std::chrono::steady_clock::time_point event_end) {
        in_event = false;
        // фактическая длительность движения (без хвоста тишины)
        const double span_sec =
            std::chrono::duration<double>(event_last_motion - event_first).count();
        // ТЗ §22 «минимальная длительность события» — фильтр коротких срабатываний
        if (span_sec >= settings_.min_event_sec) {
            // пауза только после настоящего события: иначе случайный блик на
            // долю секунды прятал человека, вошедшего в кадр сразу за ним
            last_event_end = event_end;
            std::string thumb_file;
            const std::string name =
                "event_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) +
                ".jpg";
            if (!best_frame.empty() &&
                cv::imwrite((fs::path(thumbnails_path_) / name).generic_string(), best_frame,
                            {cv::IMWRITE_JPEG_QUALITY, 75}))
                thumb_file = name;
            const double started_epoch =
                std::chrono::duration<double>(event_first_wall.time_since_epoch()).count();
            pending_.push_back({event_max_score, span_sec, started_epoch, thumb_file});
            save_pending();
            spdlog::info("motion ended: длительность {:.1f} с, max score {:.3f}", span_sec,
                         event_max_score);
        } else {
            spdlog::info("motion ended: {:.1f} с < min_event {} — событие не сохранено", span_sec,
                         settings_.min_event_sec);
        }
        if (event_fn_)
            event_fn_("motion.ended", "{\"score\":" + std::to_string(event_max_score) + "}");
    };

    irq.arm_seconds(kReadTimeoutSec);
    while (running_ && !reload_requested_ && stream_ok) {
        if (av_read_frame(in, pkt) < 0) {
            if (running_ && !reload_requested_) {
                spdlog::warn("motion: stream read error");
                stream_ok = false;
            }
            break;
        }
        if (pkt->stream_index != video_idx) {
            av_packet_unref(pkt);
            continue;
        }
        if (source == Source::Camera) last_camera_ms_ = avx::Interrupt::now_ms();
        irq.arm_seconds(kReadTimeoutSec);  // только по кадрам: звук может идти и без видео
        if (avcodec_send_packet(dec, pkt) < 0) {
            av_packet_unref(pkt);
            continue;
        }
        av_packet_unref(pkt);

        while (avcodec_receive_frame(dec, frame) == 0) {
            auto now = std::chrono::steady_clock::now();
            if (from_live && frame->best_effort_timestamp != AV_NOPTS_VALUE) {  // до отсева: метки нужны все
                if (!clock.feed(frame->best_effort_timestamp * tb, steady_sec())) {
                    stream_ok = false;
                    break;
                }
                lag_sec_ = clock.lag();
            }
            if (from_live)
                now = std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(clock.time())));
            // анализируем каждый 3-й кадр — достаточно для детекции, экономит CPU
            if (++frame_counter % 3 != 0) continue;

            if (frame_counter % 300 == 0) {
                load_settings();
                apply_zones();
                save_pending();
            }

            cv::Mat gray(MotionAnalyzer::kHeight, MotionAnalyzer::kWidth, CV_8UC1);
            if (!to_gray.scale(frame, gray)) continue;
            const double score = analyzer.feed(gray);  // 0..1
            const auto since_last = std::chrono::duration<double>(now - last_event_end).count();

            if (score > analyzer.start_score() && !in_event && since_last >= settings_.cooldown_sec) {
                in_event = true;
                event_start = now;
                event_first_wall = std::chrono::system_clock::now() -
                                   std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                       std::chrono::steady_clock::now() - now);
                event_first = event_last_motion = now;
                event_max_score = score;
                grab_thumb();
                if (event_fn_) event_fn_("motion.started", "{}");
                spdlog::info("motion detected, score {:.3f}", score);
            } else if (in_event) {
                if (score > event_max_score) {
                    event_max_score = score;
                    grab_thumb();
                }
                if (score <= analyzer.stop_score()) {
                    // тишина: закрываем событие, когда она длится >= min_event
                    const double quiet_sec = std::chrono::duration<double>(now - event_start).count();
                    if (quiet_sec >= settings_.min_event_sec) finish_event(now);
                } else {
                    // движение продолжается: обновляем таймер тишины и факт. границу
                    event_start = now;
                    event_last_motion = now;
                }
            }
        }
    }

    // Сессия прервана (reload настроек / обрыв потока) при активном событии —
    // завершаем его штатно, иначе recorder в режиме "по движению" останется
    // в записи навсегда (motion.ended не дойдёт).
    if (in_event) finish_event(std::chrono::steady_clock::now());

    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&dec);
    avformat_close_input(&in);
    return stream_ok;
}

#include "live_stream.hpp"

#include <fcntl.h>
#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <vector>

#include "../camera/rtsp_probe.hpp"
#include "../common/process.hpp"
#include "../media/codecs.hpp"

extern "C" {
#include <libavformat/avformat.h>
}

namespace fs = std::filesystem;

namespace {
// столько раз подряд не открылся суб-поток при живом основном — показываем основной
constexpr int kSubTries = 2;
// Плейлист не меняется столько времени — ffmpeg жив, но кадров нет. Новый кусок
// появляется раз в опорный кадр, поэтому у камер с H.264+ ждать приходится дольше
constexpr double kStaleMinSec = 25, kStaleMaxSec = 60;
// таких кусков не бывает: камера перевела часы
constexpr double kMaxSegmentSec = 120;

// Столько эфира без звука — и плеер, которому звук обещан, уже замер
constexpr double kAudioLostSec = 4;
// Звук вернулся насовсем, а не мелькнул: ради него эфир прервётся на несколько секунд
constexpr double kAudioBackSec = 60;

struct Playlist {
    double longest = 0;  // самый длинный кусок, с
    double last = 0;     // последний кусок, с
    std::string last_file;
};

Playlist read_playlist(const fs::path& path) {
    std::ifstream in(path);
    Playlist p;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("#EXTINF:", 0) == 0) {
            p.last = std::atof(line.c_str() + 8);
            p.longest = std::max(p.longest, p.last);
        } else if (!line.empty() && line[0] != '#') {
            p.last_file = line;
        }
    }
    return p;
}

// Есть ли в куске эфира звук. Не прочитался — считаем, что есть
bool has_sound(const fs::path& dir, const std::string& file) {
    std::string url = (dir / file).generic_string();
    if (fs::path(file).extension() == ".m4s") url = "concat:" + (dir / "init.mp4").generic_string() + "|" + url;
    AVFormatContext* ctx = nullptr;
    if (avformat_open_input(&ctx, url.c_str(), nullptr, nullptr) < 0) return true;
    bool found = false;
    AVPacket* pkt = av_packet_alloc();
    while (!found && av_read_frame(ctx, pkt) >= 0) {
        found = ctx->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&ctx);
    return found;
}
}  // namespace

LiveStream::LiveStream(std::string live_path) : live_path_(std::move(live_path)) {}

void LiveStream::start() {
    if (running_.exchange(true)) return;
    std::error_code ec;
    fs::create_directories(live_path_, ec);
    thread_ = std::thread([this] { run(); });
    spdlog::info("live stream supervisor started");
}

// Дочерним процессом владеет только поток run(): остановка — через флаг.
// Раньше stop() тоже трогал pid, и после гонки получался kill(-1, SIGKILL).
void LiveStream::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void LiveStream::reload() { reload_requested_ = true; }

std::string LiveStream::url_from(const UrlProvider& provider) {
    std::lock_guard lock(mutex_);
    if (!provider) return "";
    try {
        return provider();
    } catch (const std::exception& e) {
        spdlog::error("live url provider failed: {}", e.what());
        return "";
    }
}

void LiveStream::interruptible_sleep(int seconds) {
    for (int i = 0; i < seconds * 10 && running_ && !reload_requested_; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

// Без ffmpeg плейлиста быть не должно: иначе плеер вечно крутит последние
// секунды умершего потока вместо «нет сигнала»
void LiveStream::clean_output() {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(live_path_, ec)) {
        const auto ext = entry.path().extension();
        std::error_code ec2;
        if (ext == ".m3u8" || ext == ".ts" || ext == ".m4s" || ext == ".mp4" ||
            ext == ".tmp") fs::remove(entry.path(), ec2);
    }
}

double LiveStream::run_ffmpeg(const std::string& url, rtsp::Audio audio, bool hevc) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return 0;
    fcntl(fds[0], F_SETFL, O_NONBLOCK);

    // -timeout: замерший RTSP не должен оставлять «живой» процесс с мёртвым
    // плейлистом. rw_timeout ffmpeg CLI как опцию ввода не принимает.
    std::vector<std::string> args = {"ffmpeg", "-loglevel", "error"};
    const bool from_camera = !url.empty();
    if (from_camera) args.insert(args.end(), {"-rtsp_transport", "tcp", "-timeout", "15000000", "-i", url});
    else args.insert(args.end(), {"-f", "nut", "-i", "pipe:0"});
    args.insert(args.end(), {"-map", "0:v:0", "-c:v", "copy"});
    const bool with_audio = audio == rtsp::Audio::Playing;
    if (with_audio) {
        // камеры почти всегда отдают G.711 — браузер его в HLS не играет.
        // Кодирование моно-звука в AAC почти бесплатно по CPU.
        for (const char* a : {"-map", "0:a:0?", "-c:a", "aac", "-ar", "44100", "-b:a", "64k"})
            args.emplace_back(a);
        // звук пропал — видео ждёт его не 10 с, а 3
        args.insert(args.end(), {"-max_interleave_delta", "3000000"});
    }
    // H.265 Safari играет только в fMP4 и с меткой hvc1
    if (hevc)
        for (const char* a : {"-tag:v", "hvc1", "-hls_segment_type", "fmp4"}) args.emplace_back(a);
    // Номера сегментов растут и после перезапуска, и после перевода часов назад — иначе
    // плеер видит «прошлое» и замирает; omit_endlist: поток не считается законченным
    const long long number = std::max(next_number_, static_cast<long long>(std::time(nullptr)));
    for (const char* a : {"-f", "hls", "-hls_time", "2", "-hls_list_size", "6",
                          "-hls_flags", "delete_segments+program_date_time+omit_endlist+temp_file"})
        args.emplace_back(a);
    args.insert(args.end(), {"-start_number", std::to_string(number), live_path_ + "/index.m3u8"});

    produced_ = false;
    const auto started = std::chrono::steady_clock::now();
    const int feed = from_camera ? -1 : recorder_.tap->open(with_audio);
    const pid_t pid = proc::spawn(args, fds[1], feed);
    close(fds[1]);
    if (feed >= 0) close(feed);
    if (pid < 0) {
        close(fds[0]);
        return 0;
    }
    spdlog::info("live hls started (pid {})", static_cast<int>(pid));

    std::string partial;
    bool exited = false;
    // -timeout не спасает, если у камеры зависло только видео, а звук идёт
    const auto playlist = fs::path(live_path_) / "index.m3u8";
    fs::file_time_type seen{};
    auto changed = started;
    double stale_sec = kStaleMaxSec;  // первого кадра можно ждать долго
    double silent_sec = 0;
    while (running_ && !reload_requested_) {
        int status = 0;
        const pid_t r = waitpid(pid, &status, WNOHANG);
        proc::drain_to_log(fds[0], "live ffmpeg", partial);
        if (r != 0) {
            exited = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        std::error_code ec;
        const auto written = fs::last_write_time(playlist, ec);
        if (!ec && written != seen) {
            seen = written;
            changed = now;
            produced_ = true;
            if (from_camera) last_camera_ms_ = avx::Interrupt::now_ms();
            const Playlist list = read_playlist(playlist);
            if (list.longest > kMaxSegmentSec) {
                fs::remove(playlist, ec);  // плеер, поверив ему, часами не спросит следующий
                spdlog::warn("live: скачок времени камеры, переподключаемся");
                break;
            }
            stale_sec = std::clamp(3 * list.longest, kStaleMinSec, kStaleMaxSec);
            if (with_audio) {
                silent_sec = has_sound(live_path_, list.last_file) ? 0 : silent_sec + list.last;
                if (silent_sec >= kAudioLostSec) {
                    spdlog::warn("live: у камеры пропал звук, показываем без него");
                    audio_lost_ = true;
                    break;
                }
            }
        } else if (now - changed > std::chrono::duration<double>(stale_sec)) {
            spdlog::warn("live: видео не поступает, переподключаемся");
            break;
        }
        if (audio == rtsp::Audio::Silent && audio_steady_) {
            // звук, который появился уже после запуска: иначе он давно был бы в эфире
            const double steady = audio_steady_();
            if (steady >= kAudioBackSec && steady < std::chrono::duration<double>(now - started).count()) {
                spdlog::info("live: звук у камеры вернулся");
                audio_lost_ = false;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (!from_camera) recorder_.tap->close();
    if (!exited) proc::terminate(pid);
    close(fds[0]);
    const double alive_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    next_number_ = number + static_cast<long long>(alive_sec) + 1;  // кусок не короче секунды
    return alive_sec;
}

bool LiveStream::pick_source(std::string& url, std::string& codec, rtsp::Audio& audio) {
    int error = 0;
    if (sharing_) sharing_->knock();
    bool seen = rtsp::probe(url, 10, &running_, &codec, nullptr, &audio, &error);
    if (seen) sub_fails_ = 0;
    else if (camera_alive_ && camera_alive_()) ++sub_fails_;

    if (seen ? !media::browser_plays(codec) : sub_fails_ >= kSubTries) {
        const std::string main = url_from(main_url_provider_);
        if (!main.empty() && main != url) {
            spdlog::warn("live: суб-поток {}, показываем основной", seen ? "в формате " + codec : "не открывается");
            url = main;
            seen = rtsp::probe(url, 10, &running_, &codec, nullptr, &audio, &error);
        }
    }
    if (!seen) {
        if (miss_of(error) != Miss::Broken) count_refusal();
        return false;
    }
    return playable(codec);
}

void LiveStream::count_refusal() {
    if (sharing_ && refusals_.failed(recorder_.others_ms())) sharing_->refused("эфир");
}

bool LiveStream::pick_recorder(std::string& codec, rtsp::Audio& audio) {
    // за три секунды становится ясно, шлёт ли камера и звук
    interruptible_sleep(3);
    if (!running_ || reload_requested_ || !camera_alive_()) return false;
    codec = recorder_.codec();
    audio = audio_steady_ && audio_steady_() > 1 ? rtsp::Audio::Playing : rtsp::Audio::Silent;
    return playable(codec);
}

bool LiveStream::playable(const std::string& codec) {
    const bool plays = media::browser_plays(codec);
    std::lock_guard lock(mutex_);
    if (!plays && unplayable_codec_ != codec) spdlog::warn("live: камера отдаёт {}, браузер его не играет", codec);
    unplayable_codec_ = plays ? "" : codec;
    return plays;
}

void LiveStream::run() {
    bool with_audio = true;
    while (running_) {
        if (reload_requested_.exchange(false)) {  // могла смениться камера
            with_audio = true;
            audio_lost_ = false;
            sub_fails_ = 0;
            std::lock_guard lock(mutex_);
            unplayable_codec_.clear();
        }

        std::string url = url_from(url_provider_);
        if (url.empty()) {
            interruptible_sleep(5);
            continue;
        }

        clean_output();
        const bool shared = sharing_ && sharing_->level() == ConnectionSharing::kLiveFromRecorder;
        if (!shared && sharing_ && sharing_->recorder_first()) {
            interruptible_sleep(1);
            continue;
        }
        std::string codec;
        auto audio = rtsp::Audio::None;
        if (shared) url.clear();
        if (!(shared ? pick_recorder(codec, audio) : pick_source(url, codec, audio))) {
            interruptible_sleep(shared ? 1 : 5);
            continue;
        }
        // объявленный, но молчащий звук ffmpeg ждал бы вечно, и эфира не было бы совсем
        if (!with_audio) audio = rtsp::Audio::None;
        if (audio_lost_ && audio == rtsp::Audio::Playing) audio = rtsp::Audio::Silent;  // звук мигает
        const bool was_lost = audio_lost_;
        if (!shared && sharing_) sharing_->knock();
        const double alive_sec = run_ffmpeg(url, audio, codec == "hevc");
        clean_output();
        if (!running_ || reload_requested_) continue;

        // проверка прошла, а ffmpeg следом не пустили: камера ещё держит место за проверкой
        if (produced_) refusals_.clear();
        else if (!shared) count_refusal();

        if (audio_lost_ != was_lost) continue;  // сами перезапускаем: со звуком или без

        // камера жива, а ffmpeg упал сразу — скорее всего не переварил звук:
        // пробуем без него. Если камера просто недоступна — звук не отключаем.
        if (alive_sec < 10 && camera_alive_ && camera_alive_()) with_audio = !with_audio;
        spdlog::warn("live hls exited, restarting");
        interruptible_sleep(alive_sec > 60 ? 1 : 5);  // после долгой работы обрыв случайный
    }
}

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

namespace fs = std::filesystem;

namespace {
// столько раз подряд не открылся суб-поток при живом основном — показываем основной
constexpr int kSubTries = 2;
// Плейлист не меняется столько времени — ffmpeg жив, но кадров нет. Новый кусок
// появляется раз в опорный кадр, поэтому у камер с H.264+ ждать приходится дольше
constexpr double kStaleMinSec = 25, kStaleMaxSec = 60;
// таких кусков не бывает: камера перевела часы
constexpr double kMaxSegmentSec = 120;

// Самый длинный кусок в плейлисте, с
double longest_segment(const fs::path& playlist) {
    std::ifstream in(playlist);
    double longest = 0;
    for (std::string line; std::getline(in, line);)
        if (line.rfind("#EXTINF:", 0) == 0) longest = std::max(longest, std::atof(line.c_str() + 8));
    return longest;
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

double LiveStream::run_ffmpeg(const std::string& url, bool with_audio, bool hevc) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return 0;
    fcntl(fds[0], F_SETFL, O_NONBLOCK);

    // -timeout: замерший RTSP не должен оставлять «живой» процесс с мёртвым
    // плейлистом. rw_timeout ffmpeg CLI как опцию ввода не принимает.
    std::vector<std::string> args = {
        "ffmpeg", "-loglevel", "error", "-rtsp_transport", "tcp",
        "-timeout", "15000000", "-i", url, "-map", "0:v:0", "-c:v", "copy"};
    if (with_audio) {
        // камеры почти всегда отдают G.711 — браузер его в HLS не играет.
        // Кодирование моно-звука в AAC почти бесплатно по CPU.
        for (const char* a : {"-map", "0:a:0?", "-c:a", "aac", "-ar", "44100", "-b:a", "64k"})
            args.emplace_back(a);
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

    const auto started = std::chrono::steady_clock::now();
    const pid_t pid = proc::spawn(args, fds[1]);
    close(fds[1]);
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
            const double longest = longest_segment(playlist);
            if (longest > kMaxSegmentSec) {
                fs::remove(playlist, ec);  // плеер, поверив ему, часами не спросит следующий
                spdlog::warn("live: скачок времени камеры, переподключаемся");
                break;
            }
            stale_sec = std::clamp(3 * longest, kStaleMinSec, kStaleMaxSec);
        } else if (now - changed > std::chrono::duration<double>(stale_sec)) {
            spdlog::warn("live: видео не поступает, переподключаемся");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (!exited) proc::terminate(pid);
    close(fds[0]);
    const double alive_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    next_number_ = number + static_cast<long long>(alive_sec) + 1;  // кусок не короче секунды
    return alive_sec;
}

bool LiveStream::pick_source(std::string& url, std::string& codec) {
    bool seen = rtsp::probe(url, 10, &running_, &codec);
    if (seen) sub_fails_ = 0;
    else if (camera_alive_ && camera_alive_()) ++sub_fails_;

    if (seen ? !media::browser_plays(codec) : sub_fails_ >= kSubTries) {
        const std::string main = url_from(main_url_provider_);
        if (!main.empty() && main != url) {
            spdlog::warn("live: суб-поток {}, показываем основной", seen ? "в формате " + codec : "не открывается");
            url = main;
            seen = rtsp::probe(url, 10, &running_, &codec);
        }
    }
    if (!seen) return false;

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
        std::string codec;
        if (!pick_source(url, codec)) {
            interruptible_sleep(5);
            continue;
        }
        const double alive_sec = run_ffmpeg(url, with_audio, codec == "hevc");
        clean_output();
        if (!running_ || reload_requested_) continue;

        // камера жива, а ffmpeg упал сразу — скорее всего не переварил звук:
        // пробуем без него. Если камера просто недоступна — звук не отключаем.
        if (alive_sec < 10 && camera_alive_ && camera_alive_()) with_audio = !with_audio;
        spdlog::warn("live hls exited, restarting");
        interruptible_sleep(alive_sec > 60 ? 1 : 5);  // после долгой работы обрыв случайный
    }
}

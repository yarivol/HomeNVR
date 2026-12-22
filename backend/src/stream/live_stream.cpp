#include "live_stream.hpp"

#include <fcntl.h>
#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <vector>

#include "../camera/rtsp_probe.hpp"
#include "../common/process.hpp"

namespace fs = std::filesystem;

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

std::string LiveStream::current_url() {
    std::lock_guard lock(mutex_);
    if (!url_provider_) return "";
    try {
        return url_provider_();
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
    // epoch: после перезапуска номера сегментов продолжают расти — иначе плеер
    // видит «прошлое» и замирает; omit_endlist: поток не считается законченным
    for (const char* a : {"-f", "hls", "-hls_time", "2", "-hls_list_size", "6",
                          "-hls_start_number_source", "epoch", "-hls_flags",
                          "delete_segments+program_date_time+omit_endlist+temp_file"})
        args.emplace_back(a);
    args.push_back(live_path_ + "/index.m3u8");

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
    while (running_ && !reload_requested_) {
        int status = 0;
        const pid_t r = waitpid(pid, &status, WNOHANG);
        proc::drain_to_log(fds[0], "live ffmpeg", partial);
        if (r != 0) {
            exited = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (!exited) proc::terminate(pid);
    close(fds[0]);
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
}

void LiveStream::run() {
    bool with_audio = true;
    while (running_) {
        if (reload_requested_.exchange(false)) with_audio = true;  // могла смениться камера

        const std::string url = current_url();
        if (url.empty()) {
            interruptible_sleep(5);
            continue;
        }

        clean_output();
        std::string codec;
        if (!rtsp::probe(url, 10, &running_, &codec)) {
            interruptible_sleep(5);
            continue;
        }
        const double alive_sec = run_ffmpeg(url, with_audio, codec == "hevc");
        clean_output();
        if (!running_ || reload_requested_) continue;

        // камера жива, а ffmpeg упал сразу — скорее всего не переварил звук:
        // пробуем без него. Если камера просто недоступна — звук не отключаем.
        if (alive_sec < 10 && camera_alive_ && camera_alive_()) with_audio = !with_audio;
        spdlog::warn("live hls exited, restarting in 5s");
        interruptible_sleep(5);
    }
}

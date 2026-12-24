#include "process.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <regex>
#include <thread>

extern char** environ;

namespace proc {

pid_t spawn(const std::vector<std::string>& argv, int stderr_fd, int stdin_fd) {
    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t def, mask;
    sigemptyset(&def);
    for (int sig : {SIGTERM, SIGINT, SIGPIPE, SIGHUP, SIGCHLD}) sigaddset(&def, sig);
    sigemptyset(&mask);
    posix_spawnattr_setsigdefault(&attr, &def);
    posix_spawnattr_setsigmask(&attr, &mask);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    // ffmpeg читает команды со stdin — отдаём ему пустоту
    if (stdin_fd >= 0) posix_spawn_file_actions_adddup2(&fa, stdin_fd, STDIN_FILENO);
    else posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (stderr_fd >= 0) posix_spawn_file_actions_adddup2(&fa, stderr_fd, STDERR_FILENO);

    pid_t pid = -1;
    const int rc = posix_spawnp(&pid, args[0], &fa, &attr, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        spdlog::error("cannot start {}: {}", argv[0], std::strerror(rc));
        return -1;
    }
    return pid;
}

void terminate(pid_t pid, int grace_ms) {
    // pid <= 0 в kill() означает «группа/все процессы» — такого быть не должно
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    for (int waited = 0; waited < grace_ms; waited += 50) {
        if (waitpid(pid, nullptr, WNOHANG) != 0) return;  // собран (или уже не наш)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
}

std::string mask_credentials(const std::string& text) {
    static const std::regex re("://[^/@\\s]+@");
    return std::regex_replace(text, re, "://***@");
}

void drain_to_log(int fd, const std::string& log_tag, std::string& partial) {
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) partial.append(buf, static_cast<size_t>(n));
    size_t pos;
    while ((pos = partial.find('\n')) != std::string::npos) {
        if (pos > 0) spdlog::warn("{}: {}", log_tag, mask_credentials(partial.substr(0, pos)));
        partial.erase(0, pos + 1);
    }
    if (partial.size() > 16384) partial.clear();  // строка без конца — не копим
}

bool run(const std::vector<std::string>& argv, int timeout_sec, const std::string& log_tag,
         const std::atomic<bool>* keep_running) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return false;
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    const pid_t pid = spawn(argv, fds[1]);
    close(fds[1]);
    if (pid < 0) {
        close(fds[0]);
        return false;
    }

    std::string partial;
    int status = -1;
    bool reaped = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
    while (true) {
        const pid_t r = waitpid(pid, &status, WNOHANG);
        drain_to_log(fds[0], log_tag, partial);
        if (r != 0) {
            reaped = r > 0;
            break;
        }
        const bool stopping = keep_running && !keep_running->load();
        if (stopping || std::chrono::steady_clock::now() > deadline) {
            spdlog::error("{}: {}", log_tag,
                          stopping ? "прервано остановкой backend" : "процесс завис, завершаем");
            terminate(pid);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    close(fds[0]);
    return reaped && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace proc

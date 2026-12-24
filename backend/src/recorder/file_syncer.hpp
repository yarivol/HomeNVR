#pragma once
// Сбрасывает записываемый файл на диск каждые 2 с. Без этого Linux держит новые данные в
// памяти до 30 с, и при отключении питания вместо последнего файла оставался пустой.
// Отдельный поток: занятый диск не должен задерживать чтение камеры.
//
// Он же следит, что диск вообще принимает видео. Пока ничего не пишется (режим «по движению»),
// время от времени пробуем записать маленький файл: иначе о сбое узнали бы только на первом
// движении, и записывать его было бы уже некуда. Спросить систему нельзя: после ошибки диска
// раздел ext4 перестаёт принимать данные, а числится доступным для записи.
#include <fcntl.h>
#include <spdlog/spdlog.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

class FileSyncer {
public:
    explicit FileSyncer(std::string dir) : dir_(std::move(dir)), thread_([this] { run(); }) {}
    ~FileSyncer() {
        follow("");
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }
    FileSyncer(const FileSyncer&) = delete;
    FileSyncer& operator=(const FileSyncer&) = delete;

    // Следить за этим файлом; прежний сбрасывается в последний раз. Пусто: файла нет
    void follow(const std::string& path) {
        const int fd = path.empty() ? -1 : ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        std::lock_guard lock(mutex_);
        if (fd_ >= 0) done_.push_back(fd_);
        fd_ = fd;
        wake_.notify_one();
    }

    // Диск не принимает видео. Сыплющийся диск выдаёт себя только здесь: запись в файл
    // проходит, потому что идёт в память, а ошибка появляется при сбросе
    bool failed() const { return failed_ || stuck(); }

    // Диск висит: отваливающийся USB-диск не возвращает ошибку, а просто не отвечает.
    // Обычному диску, даже сонному, на раскрутку хватает 10-15 с
    bool stuck() const {
        const long long since = busy_since_ms_;
        return since != 0 && now_ms() - since > kStuckMs;
    }
    void mark_failed() { set_failed(true); }

private:
    static long long now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void set_failed(bool failed) {
        if (failed_.exchange(failed) == failed) return;
        if (failed) spdlog::error("recorder: диск с архивом не принимает файлы");
        else spdlog::info("recorder: диск с архивом снова принимает файлы");
    }

    // EINVAL: файловая система этого не умеет, к исправности диска отношения не имеет
    static bool sync(int fd) { return ::fdatasync(fd) == 0 || errno == EINVAL; }

    void probe() {
        const std::string file = dir_ + "/.check";
        std::error_code ec;
        std::filesystem::create_directories(dir_, ec);
        const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        const bool ok = fd >= 0 && ::write(fd, "1", 1) == 1 && sync(fd);
        const int err = errno;
        if (fd >= 0) ::close(fd);
        std::filesystem::remove(file, ec);
        if (ok || (err != ENOSPC && err != EDQUOT)) set_failed(!ok);  // о месте говорит no_space
    }

    void run() {
        std::unique_lock lock(mutex_);
        while (true) {
            wake_.wait_for(lock, std::chrono::seconds(2), [&] { return stop_ || !done_.empty(); });
            const auto done = std::exchange(done_, {});
            const int current = fd_;  // закрывает файлы только этот поток
            const bool stop = stop_;
            lock.unlock();
            busy_since_ms_ = now_ms();
            for (const int fd : done) {
                if (!sync(fd)) set_failed(true);
                ::close(fd);
            }
            if (current >= 0) {
                set_failed(!sync(current));
            } else if (const auto now = std::chrono::steady_clock::now();
                       !stop && now - probed_ > (failed_ ? kProbeFailed : kProbe)) {
                probed_ = now;
                probe();
            }
            if (stuck()) spdlog::error("recorder: диск с архивом не отвечал {} с", (now_ms() - busy_since_ms_) / 1000);
            busy_since_ms_ = 0;
            if (stop) return;
            lock.lock();
        }
    }

    static constexpr std::chrono::seconds kProbe{300}, kProbeFailed{10};
    static constexpr long long kStuckMs = 20'000;

    std::string dir_;
    // при запуске проверяем сразу (ноль не годится: монотонные часы идут от включения)
    std::chrono::steady_clock::time_point probed_ = std::chrono::steady_clock::now() - 2 * kProbe;
    std::mutex mutex_;
    std::condition_variable wake_;
    int fd_ = -1;
    std::vector<int> done_;
    bool stop_ = false;
    std::atomic<bool> failed_{false};
    std::atomic<long long> busy_since_ms_{0};  // 0: с диском сейчас не работаем
    std::thread thread_;  // последним: стартует, когда остальное уже готово
};

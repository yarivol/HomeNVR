#pragma once
// Сбрасывает записываемый файл на диск каждые 2 с. Без этого Linux держит новые данные в
// памяти до 30 с, и при отключении питания вместо последнего файла оставался пустой.
// Отдельный поток: занятый диск не должен задерживать чтение камеры.
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

class FileSyncer {
public:
    FileSyncer() : thread_([this] { run(); }) {}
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

private:
    void run() {
        std::unique_lock lock(mutex_);
        while (true) {
            wake_.wait_for(lock, std::chrono::seconds(2), [&] { return stop_ || !done_.empty(); });
            const auto done = std::exchange(done_, {});
            const int current = fd_;  // закрывает файлы только этот поток
            const bool stop = stop_;
            lock.unlock();
            for (const int fd : done) {
                ::fdatasync(fd);
                ::close(fd);
            }
            if (current >= 0) ::fdatasync(current);
            if (stop) return;
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    int fd_ = -1;
    std::vector<int> done_;
    bool stop_ = false;
    std::thread thread_;  // последним: стартует, когда остальное уже готово
};

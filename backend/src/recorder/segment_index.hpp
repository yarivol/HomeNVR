#pragma once
// Строки о видео в базе. Пишет их отдельный поток: база может отвечать медленно или молчать
// совсем, а чтение камеры ждать её не должно, иначе пропадают кадры.
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

class SegmentIndex {
public:
    struct Row {
        std::string path;
        double started = 0, ended = 0;  // unix-время, 0 = не закончен
        long long size = 0;
        std::string codec;
        int width = 0, height = 0;
        bool gone = false;  // файл оказался пустым и удалён
    };
    using SaveFn = std::function<void(const Row&)>;  // исключение — не сохранилось

    explicit SegmentIndex(SaveFn save, std::chrono::milliseconds retry = std::chrono::seconds(2))
        : save_(std::move(save)), retry_(retry), thread_([this] { run(); }) {}
    // Дописывает оставшееся. Если база не отвечает, ждать её незачем: незакрытые записи и файлы
    // без строк приводятся в порядок при следующем запуске
    ~SegmentIndex() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }
    SegmentIndex(const SegmentIndex&) = delete;
    SegmentIndex& operator=(const SegmentIndex&) = delete;

    // Новое состояние файла. Прежнее, если до базы ещё не дошло, уже не нужно
    void put(Row row) {
        {
            std::lock_guard lock(mutex_);
            const auto it = find(row.path);
            if (it != queue_.end()) *it = std::move(row);
            else queue_.push_back(std::move(row));
        }
        wake_.notify_one();
    }

private:
    std::deque<Row>::iterator find(const std::string& path) {
        return std::find_if(queue_.begin(), queue_.end(), [&](const Row& r) { return r.path == path; });
    }

    void run() {
        std::unique_lock lock(mutex_);
        bool failing = false;
        while (true) {
            wake_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;
            Row row = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            bool saved = true;
            try {
                save_(row);
                if (failing) spdlog::info("recorder: база снова принимает строки о видео");
            } catch (const std::exception& e) {
                saved = false;
                if (!failing) spdlog::error("recorder: строка о видео {} ждёт базу: {}", row.path, e.what());
            }
            failing = !saved;
            lock.lock();
            if (saved) continue;
            // в конец: если дело в самой строке, остальные её не ждут
            if (find(row.path) == queue_.end()) queue_.push_back(std::move(row));
            if (stop_) return;
            wake_.wait_for(lock, retry_, [this] { return stop_; });
        }
    }

    const SaveFn save_;
    const std::chrono::milliseconds retry_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Row> queue_;
    bool stop_ = false;
    std::thread thread_;  // последним: стартует, когда остальное уже готово
};

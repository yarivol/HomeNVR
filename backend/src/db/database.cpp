#include "database.hpp"

#include <fcntl.h>
#include <libpq-fe.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace db {

Database::Database(std::string url) : url_(std::move(url)) {}

Database::~Database() {
    {
        std::lock_guard lock(watch_mutex_);
        watch_stop_ = true;
    }
    watch_.notify_one();
    if (watchdog_.joinable()) watchdog_.join();
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    lost_.notify_one();
    if (reconnector_.joinable()) reconnector_.join();
}

void Database::lose_connection() {
    conn_.reset();
    lost_at_ = std::chrono::steady_clock::now();
    lost_.notify_one();
}

void Database::reconnect_loop() {
    std::unique_lock lock(mutex_);
    while (true) {
        lost_.wait(lock, [&] { return stop_ || !conn_; });
        if (stop_) return;
        lock.unlock();
        std::unique_ptr<pqxx::connection> fresh;
        std::string error;
        try {
            fresh = std::make_unique<pqxx::connection>(url_);
        } catch (const std::exception& e) {
            error = e.what();
        }
        lock.lock();
        if (fresh) {
            conn_ = std::move(fresh);
            spdlog::info("database reconnected");
            connected_.notify_all();
        } else {
            spdlog::warn("database is unavailable: {}", error);
            lost_.wait_for(lock, std::chrono::seconds(1), [&] { return stop_; });
        }
    }
}

// Сокет держим свой: libpq закрывает прежний прямо внутри запроса, и тот же номер мог бы
// достаться камере или посетителю сайта
Database::Watch::Watch(Database& db) : db_(db) {
    const int fd = ::fcntl(db_.conn_->sock(), F_DUPFD_CLOEXEC, 0);
    std::lock_guard lock(db_.watch_mutex_);
    db_.busy_ = {fd, std::chrono::steady_clock::now()};
}

Database::Watch::~Watch() {
    std::lock_guard lock(db_.watch_mutex_);
    if (db_.busy_.fd >= 0) ::close(db_.busy_.fd);
    db_.busy_.fd = -1;
}

// Сервер может замолчать, не разрывая соединения: контейнер заморожен, машине не хватает
// памяти или диска. Чтение из сокета тогда ждёт без срока, а соединение одно на всех, и вместе
// с ним вставали и сайт, и запись камеры. Сторож рвёт такое соединение, и дальше всё идёт
// как при обычной потере связи: запросы получают отказ, видео пишется, строки ждут базу.
// Долгий запрос на медленном диске рвать нельзя: он повторялся бы вечно. Поэтому сначала
// проверяем, отвечает ли сервер вообще
void Database::watch_loop() {
    std::unique_lock lock(watch_mutex_);
    std::chrono::steady_clock::time_point checked{};
    while (!watch_stop_) {
        watch_.wait_for(lock, std::chrono::seconds(1));
        const auto now = std::chrono::steady_clock::now();
        if (watch_stop_ || busy_.fd < 0 || now - busy_.since < kSlow || now - checked < kSlow) continue;
        const auto since = busy_.since;
        lock.unlock();
        // Срок ожидания задаёт PGCONNECT_TIMEOUT. Отказ «слишком много подключений» тоже ответ
        const bool alive = PQping(url_.c_str()) == PQPING_OK;
        lock.lock();
        checked = std::chrono::steady_clock::now();
        if (alive || busy_.fd < 0 || busy_.since != since) continue;  // или это уже другой запрос
        spdlog::error("database: сервер не отвечает {} с, разрываем соединение",
                      std::chrono::duration_cast<std::chrono::seconds>(checked - busy_.since).count());
        ::shutdown(busy_.fd, SHUT_RDWR);
    }
}

void Database::connect_with_retry(int attempts, int delay_sec) {
    for (int i = 1; i <= attempts; ++i) {
        try {
            conn_ = std::make_unique<pqxx::connection>(url_);
            spdlog::info("database connected");
            reconnector_ = std::thread([this] { reconnect_loop(); });
            watchdog_ = std::thread([this] { watch_loop(); });
            return;
        } catch (const std::exception& e) {
            spdlog::warn("database not ready (attempt {}/{}): {}", i, attempts, e.what());
            std::this_thread::sleep_for(std::chrono::seconds(delay_sec));
        }
    }
    throw std::runtime_error("cannot connect to database");
}

void Database::run_migrations(const std::string& dir) {
    tx([](pqxx::work& w) {
        w.exec(R"(
            CREATE TABLE IF NOT EXISTS schema_migrations (
                name       TEXT PRIMARY KEY,
                applied_at TIMESTAMPTZ NOT NULL DEFAULT now()
            )
        )");
    });

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir))
        if (entry.path().extension() == ".sql") files.push_back(entry.path());
    std::sort(files.begin(), files.end());

    for (const auto& file : files) {
        const std::string name = file.filename().string();
        const bool applied = tx([&](pqxx::work& w) {
            return !w.exec_params("SELECT 1 FROM schema_migrations WHERE name = $1", name).empty();
        });
        if (applied) continue;

        std::ifstream f(file);
        std::stringstream ss;
        ss << f.rdbuf();

        spdlog::info("applying migration {}", name);
        tx([&](pqxx::work& w) {
            w.exec(ss.str());
            w.exec_params("INSERT INTO schema_migrations (name) VALUES ($1)", name);
        });
        spdlog::info("migration {} applied", name);
    }
}

}  // namespace db

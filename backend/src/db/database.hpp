#pragma once
// PostgreSQL: подключение с retry, миграции, транзакции.
// Одна камера = низкая нагрузка, достаточно одного соединения под мьютексом.
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>

#include <pqxx/pqxx>

namespace db {

class Database {
public:
    explicit Database(std::string url);
    ~Database();

    // Подключение с повторными попытками (postgres может стартовать дольше)
    void connect_with_retry(int attempts = 30, int delay_sec = 2);

    // Применяет *.sql из директории по порядку, каждый файл — один раз
    void run_migrations(const std::string& dir);

    // Выполнить функцию внутри транзакции (потокобезопасно).
    // Работает и с void-лямбдами, и с возвращающими значение.
    // Вложенный вызов tx() из лямбды tx() запрещён (был бы самодедлок) —
    // вместо зависания бросаем исключение.
    // При обрыве соединения (postgres перезапустился) транзакция повторяется
    // один раз на новом соединении. Переподключается отдельный поток, а здесь его
    // ждут не дольше kWait с момента обрыва, потом отказ сразу: попытка может длиться
    // много секунд (не отвечает DNS докера), и под общим мьютексом в очереди стояли бы
    // и запросы, и запись камеры.
    template <typename F>
    auto tx(F&& fn) -> decltype(fn(std::declval<pqxx::work&>())) {
        if (in_tx_)
            throw std::logic_error("nested Database::tx is not allowed");
        std::unique_lock lock(mutex_);
        struct Guard {
            bool& flag;
            explicit Guard(bool& f) : flag(f) { flag = true; }
            ~Guard() { flag = false; }
        } guard(in_tx_);
        for (int attempt = 0;; ++attempt) {
            if (!conn_ && !connected_.wait_until(lock, lost_at_ + kWait, [&] { return conn_ != nullptr; }))
                throw pqxx::broken_connection("database is unavailable");
            try {
                pqxx::work w{*conn_};
                if constexpr (std::is_void_v<decltype(fn(w))>) {
                    fn(w);
                    w.commit();
                    return;
                } else {
                    auto result = fn(w);
                    w.commit();
                    return result;
                }
            } catch (const pqxx::broken_connection&) {
                // соединение умерло — разрыв до commit откатывает транзакцию
                // на сервере, повтор безопасен
                conn_.reset();
                lost_at_ = std::chrono::steady_clock::now();
                lost_.notify_one();
                if (attempt >= 1) throw;
            }
        }
    }

private:
    void reconnect_loop();

    static constexpr std::chrono::milliseconds kWait{1000};

    std::string url_;
    std::unique_ptr<pqxx::connection> conn_;  // nullptr — связи нет, reconnector_ её ищет
    std::mutex mutex_;
    std::condition_variable connected_, lost_;
    std::chrono::steady_clock::time_point lost_at_;
    bool stop_ = false;
    std::thread reconnector_;
    // Детект вложенных tx() в том же потоке (один экземпляр Database на процесс)
    inline static thread_local bool in_tx_ = false;
};

}  // namespace db

#pragma once
// Менеджер хранилища (ТЗ §20, §48): circular overwrite.
// При достижении лимита удаляет самые старые сегменты — запись никогда не останавливается.
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

#include "../db/database.hpp"

class StorageManager {
public:
    using EventFn = std::function<void(const std::string& event, const std::string& payload)>;

    struct Stats {
        std::uint64_t total_bytes = 0;
        std::uint64_t free_bytes = 0;
        std::uint64_t used_bytes = 0;
        std::uint64_t archive_bytes = 0;   // сумма размеров наших сегментов
        double usage_percent = 0;
        std::string oldest_recording;      // ISO-дата или пусто
        std::string newest_recording;
        bool archive_missing = false;      // прежних файлов нет: диск не подключён
    };

    StorageManager(db::Database& db, std::string recordings_path, std::string thumbnails_path,
                   std::string hls_path);

    void set_event_callback(EventFn fn) { event_fn_ = std::move(fn); }
    // Вызывается раз в минуту после удаления истёкших сессий
    void set_sessions_check(std::function<void()> fn) { sessions_fn_ = std::move(fn); }
    void start();
    void stop();

    Stats stats();
    // Прежнего диска больше не будет: убрать его записи из архива. false: видео снова на месте,
    // и записи о них остались
    bool forget_missing();

private:
    void run();
    void check();  // один цикл проверки
    void keep_reserve();
    Stats collect();
    double setting_double(const char* key, double fallback);
    void enforce_limit(const Stats& s);
    // в базе записи есть, а на диске ни одного файла: после перезагрузки не
    // подключился диск с архивом, и пишем мы в пустую папку на системном
    void detect_missing_archive();
    bool archive_returned(long long id);
    void save_missing(long long id);  // 0 — архив на месте
    // удаляет события движения старше самого старого сегмента + их thumbnails
    // (иначе motion_events и JPEG-файлы копятся бесконечно)
    void cleanup_old_events(bool archive_gone = false);
    // удаляет HLS-сессии архива старше 2 часов (раньше чистились только при
    // создании новой сессии — без новых сессий .ts-чанки лежали бы вечно)
    void cleanup_hls_sessions();
    // возвращает в архив файлы записей без строки в БД (сбой INSERT, крах,
    // восстановление из старого бэкапа): иначе они невидимы и для просмотра,
    // и для перезаписи. При старте и дальше раз в ~10 мин
    void adopt_orphan_files();

    db::Database& db_;
    std::string recordings_path_;
    std::string thumbnails_path_;
    std::string hls_path_;
    int cycle_count_ = 0;
    // последняя запись с неподключённого диска, 0 — архив на месте
    std::atomic<long long> missing_up_to_id_{0};
    bool adopt_more_ = false;     // за цикл разобраны не все файлы
    double adopted_until_ = 0;    // начало последнего возвращённого файла, пока разобраны не все
    bool adopt_waiting_ = false;  // камера ещё не настроена, возвращать файлы некуда

    EventFn event_fn_;
    std::function<void()> sessions_fn_;
    std::atomic<bool> running_{false};
    std::thread thread_;
    bool warned_ = false;
    bool critical_ = false;
    bool nothing_to_delete_ = false;  // места нет, но и удалять уже нечего
};

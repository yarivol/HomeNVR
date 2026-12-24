#include "storage_manager.hpp"

#include <spdlog/spdlog.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <optional>
#include <algorithm>
#include <unordered_set>
#include <vector>

extern "C" {
#include <libavutil/error.h>
}

#include "../media/archive_range.hpp"
#include "segment_path.hpp"

namespace fs = std::filesystem;

namespace {
constexpr int kCheckIntervalSec = 60;
constexpr double kWarnThreshold = 0.8;
// Гистерезис очистки: чистим до (порог - 5%), а не до фиксированного
// значения — иначе при пороге < 0.85 очистка вообще не запустится.
constexpr double kCleanupHysteresis = 0.05;
// ...но сверх нужного не больше этой доли архива: на диске, занятом другими файлами,
// весь архив может быть меньше 5%, и каждая очистка стирала бы его целиком
constexpr double kCleanupArchiveShare = 0.1;
constexpr size_t kMaxHlsSessions = 12;
constexpr auto kOrphanAge = std::chrono::minutes(5);
constexpr off_t kReserveFile = 64 * 1024 * 1024;
constexpr int kMaxDeleteErrors = 3;  // столько файлов не удалилось — дело в диске
constexpr int kAdoptPerCycle = 500;  // большой архив возвращаем порциями
constexpr char kMissingKey[] = "archive_missing_up_to";
}  // namespace

StorageManager::StorageManager(db::Database& db, std::string recordings_path, std::string thumbnails_path,
                               std::string hls_path)
    : db_(db), recordings_path_(std::move(recordings_path)),
      thumbnails_path_(std::move(thumbnails_path)), hls_path_(std::move(hls_path)) {}

void StorageManager::start() {
    if (running_.exchange(true)) return;
    std::error_code ec;
    fs::create_directories(recordings_path_, ec);
    detect_missing_archive();  // до первой новой записи
    thread_ = std::thread([this] { run(); });
    spdlog::info("storage manager started");
}

void StorageManager::detect_missing_archive() {
    try {
        const auto last_id = db_.tx([](pqxx::work& w) {
            return w.exec("SELECT COALESCE(MAX(id), 0) FROM recordings WHERE ended_at IS NOT NULL")[0][0]
                .as<long long>();
        });
        if (last_id == 0) return;
        std::error_code ec;

        // Диска не было уже в прошлый раз. На системном с тех пор есть новые видео, поэтому
        // смотрим на прежние: иначе первый же перезапуск прятал бы предупреждение
        const auto known = static_cast<long long>(setting_double(kMissingKey, 0));
        if (known > 0) {
            if (!archive_returned(known)) {
                missing_up_to_id_ = known;
                spdlog::error("archive: прежних видео на диске всё ещё нет, проверьте, подключён ли диск с архивом");
                return;
            }
            save_missing(0);
            spdlog::info("archive: прежние видео снова на месте");
        }
        for (fs::recursive_directory_iterator it(recordings_path_, ec), end; !ec && it != end;
             it.increment(ec))
            if (storage::is_segment(it->path().lexically_relative(recordings_path_).generic_string())) return;
        missing_up_to_id_ = last_id;
        save_missing(last_id);
        spdlog::error("archive: на диске нет ни одного прежнего видео, проверьте, подключён ли диск с архивом");
    } catch (const std::exception& e) {
        spdlog::error("archive check failed: {}", e.what());
    }
}

// Есть ли на диске хоть одно видео из записей не новее id (или таких записей уже нет)
bool StorageManager::archive_returned(long long id) {
    const auto old = db_.tx([&](pqxx::work& w) {
        std::vector<std::string> paths;
        for (const auto& row : w.exec_params("SELECT file_path FROM recordings WHERE id <= $1 "
                                             "AND ended_at IS NOT NULL ORDER BY id DESC", id))
            paths.push_back(row[0].as<std::string>());
        return paths;
    });
    return old.empty() || std::any_of(old.begin(), old.end(), [&](const std::string& p) {
        std::error_code ec;
        return fs::exists(fs::path(recordings_path_) / p, ec);
    });
}

void StorageManager::save_missing(long long id) {
    db_.tx([&](pqxx::work& w) {
        w.exec_params("INSERT INTO system_settings (key, value) VALUES ($1, to_jsonb($2::bigint)) "
                      "ON CONFLICT (key) DO UPDATE SET value=EXCLUDED.value, updated_at=now()",
                      kMissingKey, id);
    });
}

bool StorageManager::forget_missing() {
    const long long id = missing_up_to_id_;
    if (id == 0) return true;
    if (archive_returned(id)) {  // диск подключили, пока страница была открыта
        save_missing(0);
        missing_up_to_id_ = 0;
        return false;
    }
    const auto rows = db_.tx([&](pqxx::work& w) {
        return w.exec_params("DELETE FROM recordings WHERE id <= $1 AND ended_at IS NOT NULL", id).affected_rows();
    });
    save_missing(0);
    missing_up_to_id_ = 0;
    spdlog::warn("archive: прежний архив забыт, записей удалено: {}", rows);
    cleanup_old_events(true);
    return true;
}

void StorageManager::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

double StorageManager::setting_double(const char* key, double fallback) {
    try {
        return db_.tx([&](pqxx::work& w) {
            return std::stod(
                w.exec_params("SELECT value::text FROM system_settings WHERE key=$1", key)[0][0]
                    .as<std::string>());
        });
    } catch (...) {
        return fallback;
    }
}

StorageManager::Stats StorageManager::collect() {
    Stats s;
    s.archive_missing = missing_up_to_id_ != 0;
    struct statvfs vfs {};
    if (statvfs(recordings_path_.c_str(), &vfs) != 0) return s;

    s.total_bytes = static_cast<std::uint64_t>(vfs.f_blocks) * vfs.f_frsize;
    s.free_bytes  = static_cast<std::uint64_t>(vfs.f_bavail) * vfs.f_frsize;
    s.used_bytes  = s.total_bytes - s.free_bytes;
    s.usage_percent = s.total_bytes ? static_cast<double>(s.used_bytes) / s.total_bytes : 0;

    try {
        db_.tx([&](pqxx::work& w) {
            // видео с неподключённого диска здесь места не занимают
            const auto r = w.exec_params(
                "SELECT COALESCE(SUM(file_size) FILTER (WHERE id > $1),0) AS archive, "
                "  to_char(MIN(started_at) AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"') AS oldest, "
                "  to_char(MAX(started_at) AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"') AS newest "
                "FROM recordings", missing_up_to_id_.load());
            s.archive_bytes = r[0]["archive"].as<long long>();
            if (!r[0]["oldest"].is_null()) s.oldest_recording = r[0]["oldest"].as<std::string>();
            if (!r[0]["newest"].is_null()) s.newest_recording = r[0]["newest"].as<std::string>();
        });
    } catch (const std::exception& e) {
        spdlog::error("storage stats failed: {}", e.what());
    }
    return s;
}

StorageManager::Stats StorageManager::stats() {
    return collect();
}

// Circular overwrite (ТЗ §20): удаляем старые сегменты, пока не освободим место.
// Приоритет — непрерывность записи.
// Триггер — ЛЮБОЕ из: usage >= max_storage_usage ИЛИ free < min_free_space (ТЗ §648).
void StorageManager::enforce_limit(const Stats& s) {
    const double max_usage = setting_double("max_storage_usage", 0.9);
    const double min_free = setting_double("min_free_space", 0.1);
    const double threshold = std::min(max_usage, 1.0 - min_free);

    const auto overwrite_enabled = [&] {
        try {
            return db_.tx([](pqxx::work& w) {
                return w.exec("SELECT value::text FROM system_settings WHERE key='overwrite_enabled'")[0][0]
                           .as<std::string>() == "true";
            });
        } catch (...) {
            return true;
        }
    }();

    if (!overwrite_enabled || s.usage_percent < threshold) {
        // периодический debug-снимок: помогает понять, почему очистка (не) сработала
        spdlog::debug("storage: занято {:.1f}% (архив {:.1f} ГБ), порог {:.0f}%",
                      s.usage_percent * 100, s.archive_bytes / 1073741824.0, threshold * 100);
        nothing_to_delete_ = false;
        return;
    }

    if (!nothing_to_delete_)  // иначе одна и та же строка каждые 10 секунд
        spdlog::warn("storage limit reached ({:.0f}%, threshold {:.0f}%), deleting oldest segments",
                     s.usage_percent * 100, threshold * 100);

    int deleted = 0, errors = 0;
    // Место считаем по удалённым файлам, а не по диску: btrfs и ZFS освобождают
    // его с задержкой, и цикл успевал бы снести лишнее
    double usage = s.usage_percent;
    const double archive_usage =
        s.total_bytes ? static_cast<double>(s.archive_bytes) / static_cast<double>(s.total_bytes) : 0;
    const double cleanup_target = threshold - std::min(kCleanupHysteresis, archive_usage * kCleanupArchiveShare);
    while (running_ && usage > cleanup_target && deleted < 1000 && errors < kMaxDeleteErrors) {
        // самый старый закрытый сегмент (текущий не трогаем: ended_at IS NOT NULL).
        // Записи с неподключённого диска места здесь не занимают, а диск ещё вернётся
        auto oldest = db_.tx([&](pqxx::work& w) -> std::optional<std::pair<long long, std::string>> {
            const auto r = w.exec_params(
                "SELECT id, file_path FROM recordings "
                "WHERE camera_id=1 AND ended_at IS NOT NULL AND id > $2 "
                "AND ($3::float8 = 0 OR started_at <= to_timestamp($3::float8)) "
                "ORDER BY started_at, id LIMIT 1 OFFSET $1",
                errors, missing_up_to_id_.load(), adopted_until_);
            if (r.empty()) return std::nullopt;
            return std::make_pair(r[0]["id"].as<long long>(),
                                  r[0]["file_path"].as<std::string>());
        });
        if (!oldest) break;  // больше нечего удалять

        const auto file = fs::path(recordings_path_) / oldest->second;
        std::error_code ec;
        const auto size = fs::file_size(file, ec);
        const bool had_file = !ec;
        fs::remove(file, ec);  // файла уже нет — не ошибка
        if (ec) {
            // видео на месте, значит и строка нужна: без неё архив пропал бы из вида,
            // а места не прибавилось бы
            spdlog::error("storage: не удаляется {}: {}", oldest->second, ec.message());
            ++errors;
            continue;
        }

        db_.tx([&](pqxx::work& w) {
            // события движения, ссылающиеся на сегмент, отвязываются (ON DELETE SET NULL)
            w.exec_params("DELETE FROM recordings WHERE id=$1", oldest->first);
        });
        ++deleted;
        if (had_file && s.total_bytes)
            usage -= static_cast<double>(size) / static_cast<double>(s.total_bytes);
    }

    nothing_to_delete_ = deleted == 0 && errors == 0;
    if (deleted > 0)
        spdlog::info("storage cleanup: {} segments deleted, usage now {:.1f}%",
                     deleted, usage * 100);
}

// Ретенция событий = ретенция архива: событие без видео бесполезно,
// а его thumbnail на диске — мусор. Удаляем события старше самого старого
// живого сегмента. Если записей нет совсем, события удаляем, только когда архив убрали нарочно.
void StorageManager::cleanup_old_events(bool archive_gone) {
    try {
        const auto thumbs = db_.tx([&](pqxx::work& w) {
            const auto r = w.exec_params(
                "DELETE FROM motion_events WHERE COALESCE(ended_at, started_at) < "
                "COALESCE((SELECT MIN(started_at) FROM recordings WHERE camera_id=1), CASE WHEN $1 THEN now() END) "
                "RETURNING thumbnail_path", archive_gone);
            std::vector<std::string> out;
            for (const auto& row : r)
                if (!row["thumbnail_path"].is_null())
                    out.push_back(row["thumbnail_path"].as<std::string>());
            return out;
        });
        int removed = 0;
        for (const auto& t : thumbs) {
            // защита от path traversal на всякий случай (значения из БД)
            if (t.find("..") != std::string::npos || t.find('/') != std::string::npos) continue;
            std::error_code ec;
            fs::remove(fs::path(thumbnails_path_) / t, ec);
            if (!ec) ++removed;
        }
        if (!thumbs.empty())
            spdlog::info("events cleanup: {} старых событий удалено ({} thumbnails с диска)",
                         thumbs.size(), removed);
    } catch (const std::exception& e) {
        spdlog::error("events cleanup failed: {}", e.what());
    }
}

void StorageManager::cleanup_hls_sessions() {
    try {
        std::error_code ec;
        if (!fs::exists(hls_path_, ec)) return;
        const auto now = fs::file_time_type::clock::now();
        int removed = 0;
        std::vector<std::pair<fs::file_time_type, fs::path>> sessions;
        for (const auto& entry : fs::directory_iterator(hls_path_, ec)) {
            std::error_code ec2;
            const auto t = entry.last_write_time(ec2);
            if (!ec2) sessions.emplace_back(t, entry.path());
        }
        // сессия — это копия видео: держим только свежие, иначе активное
        // листание архива за пару часов съедает десятки гигабайт
        std::sort(sessions.rbegin(), sessions.rend());
        for (size_t i = 0; i < sessions.size(); ++i) {
            if (i < kMaxHlsSessions && now - sessions[i].first < std::chrono::hours(2)) continue;
            std::error_code ec2;
            fs::remove_all(sessions[i].second, ec2);
            if (!ec2) ++removed;
        }
        if (removed > 0) spdlog::info("hls cleanup: {} устаревших сессий архива удалено", removed);
    } catch (const std::exception& e) {
        spdlog::error("hls cleanup failed: {}", e.what());
    }
}

// Видео без строки в БД возвращаем в архив. Раньше такие файлы удалялись, и
// восстановление из бэкапа стирало всё, что записано после него, а потеря тома
// PostgreSQL стирала архив целиком. Лишнее уберёт обычная перезапись по месту
void StorageManager::adopt_orphan_files() {
    adopt_more_ = false;
    adopt_waiting_ = false;
    adopted_until_ = 0;
    double last_started = 0;
    try {
        std::unordered_set<std::string> known;
        const bool has_camera = db_.tx([&](pqxx::work& w) {
            known.clear();
            for (const auto& row : w.exec("SELECT file_path FROM recordings"))
                known.insert(row["file_path"].as<std::string>());
            return !w.exec("SELECT 1 FROM camera WHERE id=1").empty();
        });
        if (!has_camera) {  // мастер установки ещё не пройден
            adopt_waiting_ = true;
            return;
        }

        // Файл, который сейчас пишется, меняется каждые несколько секунд. Дата из
        // будущего (часы сервера спешили) свежестью не считается
        const auto now = fs::file_time_type::clock::now();
        std::vector<std::string> orphans;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(recordings_path_, ec), end; !ec && it != end;
             it.increment(ec)) {
            std::error_code ec2;
            // Ссылка могла бы вывести за пределы архива, и очистка удалила бы чужой файл
            if (it->is_symlink(ec2) || !it->is_regular_file(ec2) || ec2) continue;
            const auto rel = it->path().lexically_relative(recordings_path_).generic_string();
            if (!storage::is_segment(rel) || known.count(rel)) continue;
            const auto changed = it->last_write_time(ec2);
            if (ec2 || (changed >= now - kOrphanAge && changed <= now + kOrphanAge)) continue;
            orphans.push_back(rel);
        }
        // в имени дата: старые возвращаются первыми, и если места мало, удалятся тоже они
        std::sort(orphans.begin(), orphans.end());

        int adopted = 0, broken = 0;
        for (const auto& rel : orphans) {
            if (!running_) return;
            if (adopted + broken >= kAdoptPerCycle) {
                adopt_more_ = true;
                // Дальше по времени лежат видео, о которых база ещё не знает. Удалять то, что
                // новее, рано: стёрли бы свежую запись при живой старой
                adopted_until_ = std::max(last_started, 1.0);
                break;
            }

            const auto path = fs::path(recordings_path_) / rel;
            struct stat st {};
            if (stat(path.c_str(), &st) != 0) continue;
            media::VideoInfo info;
            const int rc = media::probe_file(path.generic_string(), info, true);
            if (rc == AVERROR_INVALIDDATA || rc == AVERROR_STREAM_NOT_FOUND || rc == AVERROR_EOF ||
                (rc == 0 && info.duration <= 0)) {
                // видео внутри нет. Файл, который не удаляется, не считаем: полтысячи таких
                // не дали бы дойти до остальных и навсегда остановили бы очистку
                if (!fs::remove(path, ec)) continue;
                spdlog::warn("archive: в файле нет видео, удаляем: {}", rel);
                ++broken;
                continue;
            }
            if (rc != 0) continue;  // ошибка чтения диска — не повод удалять

            const double started = storage::segment_start(rel, static_cast<double>(st.st_mtime) - info.duration);
            last_started = started;
            db_.tx([&](pqxx::work& w) {
                w.exec_params(
                    "INSERT INTO recordings (camera_id, started_at, ended_at, duration, file_path, "
                    "file_size, codec, width, height) "
                    "SELECT 1, to_timestamp($1), to_timestamp($1) + make_interval(secs => $2), "
                    "  make_interval(secs => $2), $3, $4, $5, $6, $7 "
                    "WHERE NOT EXISTS (SELECT 1 FROM recordings WHERE file_path=$3)",
                    started, info.duration, rel, static_cast<long long>(st.st_size), info.codec, info.width,
                    info.height);
            });
            ++adopted;
        }
        if (adopted > 0) spdlog::warn("archive: возвращено файлов, которых не было в БД: {}", adopted);
        if (broken > 0) spdlog::warn("archive: удалено нечитаемых файлов: {}", broken);
    } catch (const std::exception& e) {
        spdlog::error("orphan files check failed: {}", e.what());
    }
}

// Запас для PostgreSQL. Диск может забить и что-то постороннее, например сборка образов при
// обновлении. База без места падает и не поднимается, а без неё не очистить и архив. Файл
// на 64 МБ лежит рядом с базой, и в последний момент мы отдаём это место ей
void StorageManager::keep_reserve() {
    const auto file = fs::path(thumbnails_path_) / ".reserve";
    std::error_code ec;
    const auto space = fs::space(thumbnails_path_, ec);
    if (ec) return;
    const bool exists = fs::exists(file, ec);
    if (exists && space.available < static_cast<std::uintmax_t>(kReserveFile)) {
        fs::remove(file, ec);
        spdlog::error("storage: диск заполнен, базе отдан неприкосновенный запас");
    } else if (!exists && space.available > 16ull * kReserveFile) {
        const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) return;
        if (::posix_fallocate(fd, 0, kReserveFile) != 0) fs::remove(file, ec);
        ::close(fd);
    }
}

void StorageManager::run() {
    while (running_) {
        // исключение, вышедшее из потока, — это std::terminate всего backend'а
        // (так он и падал при каждом рестарте PostgreSQL)
        try {
            check();
        } catch (const std::exception& e) {
            spdlog::error("storage check failed: {}", e.what());
        }
        // файлы, о которых база не знает, возвращаем без пауз: пока это не сделано,
        // очистка не видит настоящих старых видео
        const int wait_sec = adopt_more_ ? 1 : kCheckIntervalSec;
        for (int i = 0; i < wait_sec * 10 && running_; ++i) {
            if (i % 50 == 0) keep_reserve();
            // место кончилось и запись стоит: очистку не откладываем
            if (i == 100 && !media::can_record(recordings_path_)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void StorageManager::check() {
    ++cycle_count_;
    // До очистки: иначе после потери базы самыми старыми считались бы только что
    // записанные видео, и на полном диске удалялись бы именно они
    if (cycle_count_ % 10 == 1 || adopt_more_ || adopt_waiting_) adopt_orphan_files();
    const Stats s = collect();

    // I1: протухшие сессии чистятся не только при новом логине
    try {
        db_.tx([](pqxx::work& w) {
            w.exec("DELETE FROM sessions WHERE expires_at < now()");
        });
        if (sessions_fn_) sessions_fn_();
    } catch (...) {}

    // уведомления storage.warning / storage.critical (ТЗ §41) — один раз на переход
    const double max_usage = setting_double("max_storage_usage", 0.9);
    const std::string payload =
        "{\"percent\":" + std::to_string(static_cast<int>(s.usage_percent * 100)) + "}";

    if (s.usage_percent >= max_usage && !critical_) {
        critical_ = true;
        if (event_fn_) event_fn_("storage.critical", payload);
    } else if (s.usage_percent >= kWarnThreshold && !warned_) {
        warned_ = true;
        if (event_fn_) event_fn_("storage.warning", payload);
    } else if (s.usage_percent < kWarnThreshold) {
        warned_ = critical_ = false;
    }

    enforce_limit(s);
    // пока архив разобран не весь, самая старая запись ещё неизвестна
    if (!adopt_more_) cleanup_old_events();
    cleanup_hls_sessions();
}

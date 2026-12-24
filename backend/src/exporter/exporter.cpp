#include "exporter.hpp"

#include <spdlog/spdlog.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

#include "../api/common.hpp"
#include "../media/archive_range.hpp"

namespace fs = std::filesystem;

namespace {
// потолок на один экспорт: зависший ffmpeg не должен навсегда блокировать очередь
constexpr int kExportTimeoutSec = 30 * 60;
}  // namespace

Exporter::Exporter(db::Database& db, std::string recordings_path, std::string exports_path)
    : db_(db),
      recordings_path_(std::move(recordings_path)),
      exports_path_(std::move(exports_path)) {}

void Exporter::start() {
    if (running_.exchange(true)) return;
    std::error_code ec;
    fs::create_directories(exports_path_, ec);
    // файлы-сироты: бэкап упал посреди ffmpeg — частичный export_*.mp4
    // остаётся на диске навсегда (cleanup удаляет только READY). Убираем.
    try {
        const auto ready = db_.tx([](pqxx::work& w) {
            std::unordered_set<std::string> files;
            const auto r = w.exec(
                "SELECT file_path FROM exports WHERE status='READY' AND file_path IS NOT NULL");
            for (const auto& row : r) files.insert(row["file_path"].as<std::string>());
            return files;
        });
        std::error_code ec2;
        if (fs::exists(exports_path_, ec2))
            for (const auto& entry : fs::directory_iterator(exports_path_, ec2)) {
                if (!entry.is_regular_file(ec2)) continue;
                const auto name = entry.path().filename().string();
                if (name.rfind("export_", 0) == 0 && name.ends_with(".mp4") && !ready.count(name)) {
                    fs::remove(entry.path(), ec2);
                    spdlog::info("export recovery: удалён файл-сирота {}", name);
                }
            }
    } catch (const std::exception& e) {
        spdlog::error("export orphan sweep failed: {}", e.what());
    }
    thread_ = std::thread([this] { run(); });
    spdlog::info("exporter started");
}

void Exporter::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

Exporter::Created Exporter::create(const std::string& start_iso, const std::string& end_iso) {
    // Валидация и создание задачи — приведение типов делает PostgreSQL
    try {
        db_.tx([&](pqxx::work& w) {
            const auto r = w.exec_params(
                "SELECT $2::timestamptz > $1::timestamptz "
                "  AND $2::timestamptz - $1::timestamptz <= interval '24 hours'",
                start_iso, end_iso);
            if (!r[0][0].as<bool>())
                throw std::invalid_argument("Конец должен быть позже начала, период не больше суток");
        });
        const auto range = media::find_range(db_, recordings_path_, start_iso, end_iso);
        if (!media::has_space(exports_path_, range.bytes() * 2))
            throw std::invalid_argument("На сервере мало места на диске, выберите период короче");
        const double next = range.next_wall;
        const auto id = db_.tx([&](pqxx::work& w) {
            return w.exec_params(
                        "INSERT INTO exports (camera_id, start_time, end_time, status, expires_at) "
                        "VALUES (1, $1::timestamptz, "
                        "  CASE WHEN $3::float8 > 0 THEN to_timestamp($3::float8) ELSE $2::timestamptz END, "
                        "  'QUEUED', now() + interval '1 hour') RETURNING id",
                        start_iso, end_iso, next)[0][0]
                .as<long long>();
        });
        return {id, next};
    } catch (const pqxx::data_exception&) {
        throw std::invalid_argument("Некорректный период времени");
    }
}

std::optional<Exporter::ExportInfo> Exporter::get(long long id) {
    return db_.tx([&](pqxx::work& w) -> std::optional<ExportInfo> {
        const auto r = w.exec_params(
            "SELECT id, status, file_path, " + api::iso("start_time") + ", " + api::iso("end_time") +
            " FROM exports WHERE id=$1", id);
        if (r.empty()) return std::nullopt;
        ExportInfo info;
        info.id = r[0]["id"].as<long long>();
        info.status = r[0]["status"].as<std::string>();
        if (!r[0]["file_path"].is_null()) info.file_name = r[0]["file_path"].as<std::string>();
        info.start_time = r[0]["start_time"].as<std::string>();
        info.end_time = r[0]["end_time"].as<std::string>();
        return info;
    });
}

void Exporter::process(long long id, const std::string& start_iso, const std::string& end_iso) {
    const std::string payload = "{\"id\":" + std::to_string(id) + "}";
    auto emit = [&](const char* event) {
        if (event_fn_) event_fn_(event, payload);
    };
    const std::string out_name = "export_" + std::to_string(id) + ".mp4";
    const auto out_path = fs::path(exports_path_) / out_name;

    try {
        db_.tx([&](pqxx::work& w) {
            w.exec_params("UPDATE exports SET status='PROCESSING' WHERE id=$1", id);
        });
        emit("export.started");

        const auto range = media::find_range(db_, recordings_path_, start_iso, end_iso);
        if (range.parts.empty()) throw std::runtime_error("no segments in range");

        // экспорт не должен забить диск и остановить запись. x2 — faststart
        // переписывает файл вторым проходом
        if (!media::has_space(exports_path_, range.bytes() * 2))
            throw std::runtime_error("not enough disk space");

        const std::string list = exports_path_ + "/list_" + std::to_string(id) + ".txt";
        if (!media::render(range, list, {"-movflags", "+faststart", out_path.generic_string()},
                           kExportTimeoutSec, "export " + std::to_string(id), &running_))
            throw std::runtime_error("ffmpeg failed");

        // час на скачивание — с момента готовности, а не постановки в очередь
        db_.tx([&](pqxx::work& w) {
            w.exec_params(
                "UPDATE exports SET status='READY', file_path=$1, expires_at=now() + interval '1 hour' "
                "WHERE id=$2", out_name, id);
        });
        spdlog::info("export {} ready ({} segments)", id, range.parts.size());
        emit("export.completed");
    } catch (const std::exception& e) {
        spdlog::error("export {} failed: {}", id, e.what());
        // частичный файл не должен копиться: cleanup_expired удаляет только READY
        std::error_code ec;
        fs::remove(out_path, ec);
        try {
            db_.tx([&](pqxx::work& w) {
                w.exec_params("UPDATE exports SET status='FAILED' WHERE id=$1", id);
            });
        } catch (const std::exception& e2) {
            spdlog::error("export {}: {}", id, e2.what());
        }
        emit("export.failed");
    }
}

void Exporter::cleanup_expired() {
    try {
        const auto expired = db_.tx([](pqxx::work& w) {
            const auto r = w.exec(
                "UPDATE exports SET status='EXPIRED' "
                "WHERE status='READY' AND expires_at < now() "
                "RETURNING file_path");
            std::vector<std::string> files;
            for (const auto& row : r)
                if (!row["file_path"].is_null()) files.push_back(row["file_path"].as<std::string>());
            return files;
        });
        for (const auto& f : expired) {
            std::error_code ec;
            fs::remove(fs::path(exports_path_) / f, ec);
        }
    } catch (const std::exception& e) {
        spdlog::error("export cleanup failed: {}", e.what());
    }
}

bool Exporter::process_next() {
    const auto task = db_.tx([](pqxx::work& w) -> std::optional<std::tuple<long long, std::string, std::string>> {
        // Очередь разбирает один поток, и сейчас он свободен: всё, что числится в
        // работе, осталось от убитого backend'а или от сбоя БД в конце задачи
        w.exec("UPDATE exports SET status='FAILED' WHERE status='PROCESSING'");
        const auto r = w.exec(
            "SELECT id, start_time::text, end_time::text FROM exports "
            "WHERE status='QUEUED' ORDER BY created_at LIMIT 1");
        if (r.empty()) return std::nullopt;
        return std::make_tuple(r[0]["id"].as<long long>(), r[0]["start_time"].as<std::string>(),
                               r[0]["end_time"].as<std::string>());
    });
    if (!task) return false;
    const auto& [id, start, end] = *task;
    process(id, start, end);
    return true;
}

void Exporter::run() {
    bool db_ok = true;
    while (running_) {
        // Исключение отсюда — std::terminate всего backend'а: раньше любой
        // рестарт PostgreSQL ронял и запись, и live
        bool busy = false;
        try {
            busy = process_next();
            cleanup_expired();  // и при полной очереди: старым файлам пора освободить место
            db_ok = true;
        } catch (const std::exception& e) {
            if (db_ok) spdlog::error("exporter: {}", e.what());  // не спамим каждые 2 с
            db_ok = false;
        }
        for (int i = 0; !busy && i < 20 && running_; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

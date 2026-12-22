#include "archive_range.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <stdexcept>

extern "C" {
#include <libavformat/avformat.h>
}

#include "../common/process.hpp"

namespace fs = std::filesystem;

namespace media {
namespace {

// Файл открывается и в нём есть видео? (только что открытый сегмент ещё пуст,
// после отключения питания хвост может быть нечитаем)
bool playable(const std::string& path) {
    AVFormatContext* ctx = nullptr;
    if (avformat_open_input(&ctx, path.c_str(), nullptr, nullptr) < 0) return false;
    const bool ok = av_find_best_stream(ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0) >= 0;
    avformat_close_input(&ctx);
    return ok;
}

}  // namespace

double ArchiveRange::duration() const {
    double d = 0;
    for (const auto& p : parts) d += p.out - p.in;
    return d;
}

long long ArchiveRange::bytes() const {
    long long b = 0;
    for (const auto& p : parts) b += p.size;
    return b;
}

ArchiveRange find_range(db::Database& db, const std::string& recordings_path,
                        const std::string& start, const std::string& end) {
    ArchiveRange range;
    std::vector<RangePart> found;
    try {
        found = db.tx([&](pqxx::work& w) {
            std::vector<RangePart> out;
            const auto r = w.exec_params(
                "SELECT file_path, "
                "  EXTRACT(EPOCH FROM GREATEST(started_at, $1::timestamptz))::float8 AS wall, "
                "  EXTRACT(EPOCH FROM GREATEST($1::timestamptz - started_at, interval '0'))::float8 AS t_in, "
                "  EXTRACT(EPOCH FROM LEAST(COALESCE(ended_at, now()), $2::timestamptz) - started_at)::float8 AS t_out "
                "FROM recordings WHERE camera_id=1 AND started_at < $2::timestamptz "
                "  AND COALESCE(ended_at, now()) > $1::timestamptz ORDER BY started_at",
                start, end);
            for (const auto& row : r)
                out.push_back({(fs::path(recordings_path) / row["file_path"].as<std::string>()).generic_string(),
                               row["t_in"].as<double>(), row["t_out"].as<double>(),
                               row["wall"].as<double>(), 0});
            return out;
        });
    } catch (const pqxx::data_exception&) {
        throw std::invalid_argument("Некорректный период времени");
    }

    for (auto& p : found) {
        if (p.out - p.in < 0.2) continue;  // стык соседних сегментов
        std::error_code ec;
        const auto size = fs::file_size(p.path, ec);
        if (ec || !playable(p.path)) {
            spdlog::warn("archive: сегмент отсутствует или повреждён, пропускаем: {}", p.path);
            continue;
        }
        p.size = static_cast<long long>(size);
        range.parts.push_back(std::move(p));
    }
    return range;
}

bool render(const ArchiveRange& range, const std::string& list_file,
            const std::vector<std::string>& output_args, int timeout_sec, const std::string& log_tag,
            const std::atomic<bool>* keep_running) {
    {
        std::ofstream f(list_file);
        f << std::fixed << std::setprecision(3);
        for (const auto& p : range.parts) {
            f << "file '" << p.path << "'\n";
            if (p.in > 0) f << "inpoint " << p.in << "\n";
            // граница нужна всегда: активный сегмент растёт прямо во время чтения
            f << "outpoint " << p.out << "\n";
        }
        if (!f) return false;
    }
    std::vector<std::string> args = {"ffmpeg", "-loglevel", "error", "-y", "-f", "concat",
                                     "-safe", "0", "-i", list_file, "-c", "copy"};
    args.insert(args.end(), output_args.begin(), output_args.end());
    const bool ok = proc::run(args, timeout_sec, log_tag, keep_running);
    std::error_code ec;
    fs::remove(list_file, ec);
    return ok;
}

}  // namespace media

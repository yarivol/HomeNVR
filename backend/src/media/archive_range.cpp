#include "archive_range.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <stdexcept>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}

#include "../common/process.hpp"

namespace fs = std::filesystem;

namespace media {

constexpr double kMinPartSec = 0.2;
constexpr double kReserveBytes = 300.0 * 1024 * 1024;
constexpr double kFragmentSec = 5;  // длиннее фрагментов в наших файлах не бывает, см. SegmentWriter

namespace {
// Конец последнего видеокадра, сек. Отрицательное — код ошибки чтения
double video_end(AVFormatContext* ctx, int stream) {
    // даже один кадр — это уже видео
    constexpr double kOneFrame = 0.04;
    AVStream* st = ctx->streams[stream];
    const double tb = av_q2d(st->time_base);
    // при открытии ffmpeg проходит все фрагменты, и метки кадров уже известны
    if (const int n = avformat_index_get_entries_count(st); n > 0) {
        const auto last = avformat_index_get_entry(st, n - 1)->timestamp;
        const auto frame = n > 1 ? last - avformat_index_get_entry(st, n - 2)->timestamp : 0;
        return std::max(kOneFrame, static_cast<double>(last + frame) * tb);
    }

    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return AVERROR(ENOMEM);
    double end = 0;
    int rc;
    while ((rc = av_read_frame(ctx, pkt)) >= 0) {
        if (pkt->stream_index == stream && pkt->dts != AV_NOPTS_VALUE)
            end = std::max({end, static_cast<double>(pkt->dts + pkt->duration) * tb, kOneFrame});
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    // обрыв в конце файла — обычное дело после отключения питания
    if (rc == AVERROR_EOF || rc == AVERROR_INVALIDDATA || end > 0) return end;
    return rc;
}
}  // namespace

int probe_file(const std::string& path, VideoInfo& info, bool with_duration) {
    AVFormatContext* ctx = nullptr;
    // без ignidx ffmpeg при открытии обходит все фрагменты файла: на HDD проверка
    // суток архива превращалась в десятки тысяч чтений
    AVDictionary* opts = nullptr;
    if (!with_duration) av_dict_set(&opts, "fflags", "+ignidx", 0);
    int rc = avformat_open_input(&ctx, path.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (rc < 0) return rc;
    rc = av_find_best_stream(ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (rc >= 0) {
        const auto* par = ctx->streams[rc]->codecpar;
        info.codec = avcodec_get_name(par->codec_id);
        info.width = par->width;
        info.height = par->height;
        info.format = info.codec + " " + std::to_string(info.width) + "x" + std::to_string(info.height);
        const int a = av_find_best_stream(ctx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (a >= 0) {
            const auto* ap = ctx->streams[a]->codecpar;
            info.format += std::string(" ") + avcodec_get_name(ap->codec_id) + " " +
                           std::to_string(ap->sample_rate) + "/" + std::to_string(ap->ch_layout.nb_channels);
        }
        const double end = with_duration ? video_end(ctx, rc) : 0;
        info.duration = std::max(0.0, end);
        rc = end < 0 ? static_cast<int>(end) : 0;
    }
    avformat_close_input(&ctx);
    return rc;
}

double keyframe_before(const std::string& path, double sec) {
    AVFormatContext* ctx = nullptr;
    if (avformat_open_input(&ctx, path.c_str(), nullptr, nullptr) < 0) return sec;
    double key = sec;
    const int v = av_find_best_stream(ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const auto ts = static_cast<std::int64_t>(sec * AV_TIME_BASE);
    AVPacket* pkt = av_packet_alloc();
    // так же перематывает и сам ffmpeg при склейке кусков (inpoint)
    if (pkt && v >= 0 && avformat_seek_file(ctx, -1, INT64_MIN, ts, ts, 0) >= 0)
        while (av_read_frame(ctx, pkt) >= 0) {
            const bool found = pkt->stream_index == v && pkt->pts != AV_NOPTS_VALUE;
            if (found) key = std::clamp(static_cast<double>(pkt->pts) * av_q2d(ctx->streams[v]->time_base), 0.0, sec);
            av_packet_unref(pkt);
            if (found) break;
        }
    av_packet_free(&pkt);
    avformat_close_input(&ctx);
    return key;
}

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

void ArchiveRange::limit_bytes(long long max) {
    for (std::size_t i = 0; i < parts.size(); ++i) {
        auto& p = parts[i];
        if (p.size <= max) {
            max -= p.size;
            continue;
        }
        const double len = (p.out - p.in) * static_cast<double>(max) / static_cast<double>(p.size);
        next_wall = p.wall_start + len;
        p.out = p.in + len;
        p.size = max;
        // огрызок в долю секунды не нужен, его начнёт следующий кусок
        if (i > 0 && len < kMinPartSec) {
            next_wall = p.wall_start;
            parts.resize(i);
        } else {
            parts.resize(i + 1);
        }
        return;
    }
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
                "  EXTRACT(EPOCH FROM LEAST(COALESCE(ended_at, now()), $2::timestamptz) - started_at)::float8 AS t_out, "
                "  EXTRACT(EPOCH FROM COALESCE(ended_at, now()) - started_at)::float8 AS total "
                "FROM recordings WHERE camera_id=1 AND started_at < $2::timestamptz "
                "  AND COALESCE(ended_at, now()) > $1::timestamptz ORDER BY started_at",
                start, end);
            for (const auto& row : r)
                out.push_back({(fs::path(recordings_path) / row["file_path"].as<std::string>()).generic_string(),
                               row["t_in"].as<double>(), row["t_out"].as<double>(),
                               row["wall"].as<double>(), row["total"].as<double>(), 0});
            return out;
        });
    } catch (const pqxx::data_exception&) {
        throw std::invalid_argument("Некорректный период времени");
    }

    for (auto& p : found) {
        if (p.out - p.in < kMinPartSec) continue;  // стык соседних сегментов
        std::error_code ec;
        const auto size = fs::file_size(p.path, ec);
        // только что открытый сегмент ещё пуст, а после отключения питания
        // файл может оказаться нечитаемым
        VideoInfo info;
        if (ec || probe_file(p.path, info) != 0) {
            spdlog::warn("archive: сегмент отсутствует или повреждён, пропускаем: {}", p.path);
            continue;
        }
        if (!range.parts.empty() && info.format != range.format) {
            if (p.wall_start - range.parts.front().wall_start >= kMinPartSec) {
                range.next_wall = p.wall_start;
                break;
            }
            // записи перекрываются, и новая начинается там же, откуда просили: next
            // указал бы на то же место, и просмотр ходил бы по кругу
            range.parts.clear();
        }
        range.codec = info.codec;
        range.format = info.format;
        const double share = p.total > 0 ? std::min(1.0, (p.out - p.in) / p.total) : 1.0;
        p.size = static_cast<long long>(static_cast<double>(size) * share);
        range.parts.push_back(std::move(p));
    }
    // Видео начнётся с опорного кадра, а он бывает и на 20 с раньше запрошенного:
    // указываем настоящее начало, иначе время на экране врало бы на столько же
    if (!range.parts.empty() && range.parts.front().in > 0) {
        auto& p = range.parts.front();
        const double key = keyframe_before(p.path, p.in);
        p.size = static_cast<long long>(static_cast<double>(p.size) * (p.out - key) / (p.out - p.in));
        p.wall_start -= p.in - key;
        p.in = key;
    }
    return range;
}

bool has_space(const std::string& dir, long long need) {
    std::error_code ec;
    const auto space = fs::space(dir, ec);
    return ec || static_cast<double>(space.available) >= static_cast<double>(need) + kReserveBytes;
}

bool can_record(const std::string& dir, bool resume) {
    std::error_code ec;
    const auto space = fs::space(dir, ec);
    if (ec) return true;  // пусть решает сама запись файла
    const double reserve = std::min(kReserveBytes, static_cast<double>(space.capacity) * 0.03);
    return static_cast<double>(space.available) >= (resume ? 1.3 * reserve : reserve);
}

bool render(const ArchiveRange& range, const std::string& list_file,
            const std::vector<std::string>& output_args, int timeout_sec, const std::string& log_tag,
            const std::atomic<bool>* keep_running) {
    {
        std::ofstream f(list_file);
        // Микросекунды: опорный кадр в 2.333333, округлённый до 2.333, оказывался позже начала,
        // и ffmpeg отматывал ещё на один интервал назад
        f << std::fixed << std::setprecision(6);
        for (const auto& p : range.parts) {
            f << "file '" << p.path << "'\n";
            if (p.in > 0) f << "inpoint " << p.in << "\n";
            // Граница нужна всегда: активный сегмент растёт прямо во время чтения. На первом же кадре
            // за ней ffmpeg бросает файл, а звук последнего фрагмента лежит после видео. Поэтому
            // читаем с запасом, а лишнее срезает -t
            f << "outpoint " << p.out + (&p == &range.parts.back() ? kFragmentSec : 0) << "\n";
        }
        if (!f) return false;
    }
    std::vector<std::string> args = {"ffmpeg", "-loglevel", "error", "-y", "-f", "concat",
                                     "-safe", "0", "-i", list_file, "-c", "copy",
                                     "-t", std::to_string(range.duration())};
    if (range.codec == "hevc") args.insert(args.end(), {"-tag:v", "hvc1"});  // hev1 не играют устройства Apple
    args.insert(args.end(), output_args.begin(), output_args.end());
    const bool ok = proc::run(args, timeout_sec, log_tag, keep_running);
    std::error_code ec;
    fs::remove(list_file, ec);
    return ok;
}

}  // namespace media

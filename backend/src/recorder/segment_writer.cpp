#include "segment_writer.hpp"

#include <spdlog/spdlog.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <unordered_set>

extern "C" {
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
}

#include "../media/archive_range.hpp"

namespace fs = std::filesystem;

namespace {

// столько ошибок записи подряд — диск полон/отвалился, продолжать бессмысленно
constexpr int kMaxWriteErrors = 25;
// больше — это уже не накопившийся буфер, а врущие метки времени камеры
constexpr double kMaxStartFixSec = 10;
// Через столько после открытия файла накопившийся буфер уже разобран, и начало сегмента известно
// точно. Считать это по меткам кадров нельзя: у камеры с молчащим микрофоном в буфере 5 с видео
constexpr auto kStartSettled = std::chrono::seconds(3);
// видео закончилось раньше закрытия файла: камера молчала до таймаута чтения
constexpr double kMaxTailSec = 2;
constexpr double kFrameSec = 0.04;  // длина последнего кадра, она нигде не записана

double unix_now() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Меняется, только когда часы сервера перевели
double clock_offset() {
    return unix_now() - std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::tm local_now() {
    const std::time_t now = std::time(nullptr);
    std::tm t{};
    localtime_r(&now, &t);
    return t;
}

std::string hour_dir(const std::tm& t) {
    char dir[64];
    std::snprintf(dir, sizeof(dir), "camera/%04d/%02d/%02d/%02d", t.tm_year + 1900, t.tm_mon + 1,
                  t.tm_mday, t.tm_hour);
    return dir;
}

// Путь сегмента (ТЗ §19): camera/YYYY/MM/DD/HH/HHMM.mp4. Занятые имена неизвестны (all_known = false):
// тогда сразу с добавкой, которая не повторится
std::string make_segment_path(const std::string& root, const std::unordered_set<std::string>& taken, bool all_known) {
    const std::tm t = local_now();
    const std::string dir = hour_dir(t);
    std::error_code ec;
    fs::create_directories(fs::path(root) / dir, ec);

    for (long long suffix = all_known ? 0 : std::llround(unix_now() * 1000);; ++suffix) {
        char name[32];
        if (suffix == 0)
            std::snprintf(name, sizeof(name), "%02d%02d.mp4", t.tm_hour, t.tm_min);
        else
            std::snprintf(name, sizeof(name), "%02d%02d_%lld.mp4", t.tm_hour, t.tm_min, suffix);
        const auto rel = (fs::path(dir) / name).generic_string();
        if (!fs::exists(fs::path(root) / rel, ec) && !taken.contains(rel)) return rel;
    }
}

void save_row(db::Database& db, const std::string& root, const SegmentIndex::Row& row) {
    bool existed = false;
    if (row.ended > 0) {
        existed = db.tx([&](pqxx::work& w) {
            return !w.exec_params("SELECT 1 FROM recordings WHERE file_path=$1", row.path).empty();
        });
        // Пока строка ждала базу, файл могла вернуть в архив и тут же стереть очистка
        std::error_code ec;
        if (!existed && !fs::exists(fs::path(root) / row.path, ec) && !ec) return;
    }
    db.tx([&](pqxx::work& w) {
        if (row.gone) {
            w.exec_params("DELETE FROM recordings WHERE file_path=$1", row.path);
            return;
        }
        // Строка уже есть, если файл вернул в архив StorageManager, пока база лежала, или
        // если связь пропала сразу после прошлого сохранения
        const auto known = w.exec_params("SELECT max(id) FROM recordings WHERE file_path=$1", row.path);
        long long id = known[0][0].is_null() ? 0 : known[0][0].as<long long>();
        if (id == 0 && existed) return;  // очистка стёрла его только что
        if (id == 0)
            id = w.exec_params(
                      "INSERT INTO recordings (camera_id, started_at, file_path, codec, width, height) "
                      "VALUES (1, to_timestamp($1), $2, $3, $4, $5) RETURNING id",
                      row.started, row.path, row.codec, row.width, row.height)[0][0]
                     .as<long long>();
        if (row.ended > 0)
            w.exec_params(
                "UPDATE recordings SET started_at=to_timestamp($4), ended_at=to_timestamp($1), "
                "file_size=$2, duration=to_timestamp($1) - to_timestamp($4) WHERE id=$3",
                row.ended, row.size, id, row.started);
        else
            w.exec_params("UPDATE recordings SET started_at=to_timestamp($1) WHERE id=$2", row.started, id);
    });
}

}  // namespace

SegmentWriter::SegmentWriter(db::Database& db, std::string recordings_path)
    : db_(db), root_(std::move(recordings_path)), syncer_((fs::path(root_) / "camera").generic_string()),
      index_([this](const SegmentIndex::Row& row) { save_row(db_, root_, row); }) {}

// По монотонным часам: перевод системного времени назад иначе остановил бы
// нарезку, и сегмент рос бы часами
double SegmentWriter::elapsed_sec() const {
    if (!out_) return 0;
    return lead_sec_ + std::chrono::duration<double>(std::chrono::steady_clock::now() - opened_).count();
}

bool SegmentWriter::clock_changed() const {
    return out_ && std::abs(clock_offset() - clock_offset_) > kMaxStartFixSec;
}

void SegmentWriter::free_output() {
    if (!out_) return;
    if (out_->pb) avio_closep(&out_->pb);
    avformat_free_context(out_);
    out_ = nullptr;
    audio_.reset();
}

// Имя может быть занято видео с диска, который сейчас не подключён: файла не видно, а строка есть.
// Пока часы идут вперёд, минуты не повторяются. Поэтому имена от текущего часа и дальше берём из
// базы только после запуска и перевода часов: ждать её ответа на каждом файле нельзя
std::string SegmentWriter::new_path() {
    const double offset = clock_offset();
    const auto known = [&] { return names_checked_ && std::abs(offset - *names_checked_) <= kMaxStartFixSec; };
    if (!known()) try {
        taken_ = db_.tx([](pqxx::work& w) {
            std::unordered_set<std::string> names;
            for (const auto& r : w.exec_params("SELECT file_path FROM recordings WHERE file_path COLLATE \"C\" >= $1",
                                               hour_dir(local_now())))
                names.insert(r[0].as<std::string>());
            return names;
        });
        names_checked_ = offset;
    } catch (const std::exception& e) {  // писать всё равно надо, спросим на следующем файле
        spdlog::warn("recorder: занятые имена файлов не прочитаны: {}", e.what());
    }
    return make_segment_path(root_, taken_, known());
}

bool SegmentWriter::open(AVFormatContext* in, int video_idx, int audio_idx, double lead_sec) {
    close();

    in_ = in;
    video_idx_ = video_idx;
    audio_idx_ = audio_idx;
    out_audio_ = -1;
    started_ = false;
    start_saved_ = false;
    video_end_us_ = 0;
    lead_sec_ = lead_sec;
    opened_ = std::chrono::steady_clock::now();
    clock_offset_ = clock_offset();
    write_errors_ = 0;

    meta_ = {};
    meta_.path = new_path();
    const std::string full = (fs::path(root_) / meta_.path).generic_string();

    if (avformat_alloc_output_context2(&out_, nullptr, "mp4", full.c_str()) < 0 || !out_) {
        spdlog::error("recorder: cannot create output context");
        out_ = nullptr;
        return false;
    }

    const auto* vpar = in->streams[video_idx]->codecpar;
    AVStream* vs = avformat_new_stream(out_, nullptr);
    if (!vs || avcodec_parameters_copy(vs->codecpar, vpar) < 0) {
        free_output();
        return false;
    }
    // H.265 по умолчанию помечается hev1, а такой файл не открывают iPhone и QuickTime
    vs->codecpar->codec_tag = vpar->codec_id == AV_CODEC_ID_HEVC ? MKTAG('h', 'v', 'c', '1') : 0;
    vs->time_base = in->streams[video_idx]->time_base;

    if (audio_idx >= 0) {
        const auto* apar = in->streams[audio_idx]->codecpar;
        // AAC тоже перекодируется, хотя mp4 его умеет: только так паузы заполняются тишиной
        audio_ = std::make_unique<AudioTranscoder>();
        if (!audio_->init(apar)) {
            spdlog::warn("recorder: звук {} не поддерживается, пишем без звука", avcodec_get_name(apar->codec_id));
            audio_.reset();
            audio_idx_ = -1;
        } else {
            AVStream* as = avformat_new_stream(out_, nullptr);
            if (!as || avcodec_parameters_from_context(as->codecpar, audio_->encoder()) < 0) {
                free_output();
                return false;
            }
            as->codecpar->codec_tag = 0;
            as->time_base = audio_->time_base();
            out_audio_ = as->index;
        }
    }
    last_dts_.assign(out_->nb_streams, AV_NOPTS_VALUE);

    // фрагментированный MP4: файл читаем даже при обрыве записи.
    // delay_moov: заголовок пишется вместе с первым фрагментом — только так
    // сохраняется сдвиг звука относительно видео
    av_opt_set(out_->priv_data, "movflags", "+frag_keyframe+empty_moov+default_base_moof+delay_moov", 0);
    // У «умных» кодеков (H.264+, H.265+) опорный кадр бывает раз в 10-20 с. Ждать его
    // нельзя: столько же видео терялось бы при отключении питания
    av_opt_set_int(out_->priv_data, "frag_duration", 2'000'000, 0);

    // без этого готовые фрагменты лежат в буфере ffmpeg (256 КБ — десятки секунд
    // спокойной картинки) и пропадают при отключении питания
    out_->flags |= AVFMT_FLAG_FLUSH_PACKETS;

    if (avio_open(&out_->pb, full.c_str(), AVIO_FLAG_WRITE) < 0 ||
        avformat_write_header(out_, nullptr) < 0) {
        spdlog::error("recorder: cannot open segment file");
        syncer_.mark_failed();
        free_output();
        std::error_code ec;
        fs::remove(full, ec);
        return false;
    }
    syncer_.follow(full);
    // шаг времени mp4 выбирает при записи заголовка
    smoother_ = DtsSmoother(av_rescale_q(1, {1, 1}, vs->time_base));

    meta_.started = unix_now() - lead_sec;
    meta_.codec = avcodec_get_name(vpar->codec_id);
    meta_.width = vpar->width;
    meta_.height = vpar->height;
    index_.put(meta_);
    spdlog::info("segment opened: {}", meta_.path);
    return true;
}

bool SegmentWriter::write_out(AVPacket* pkt, int out_index) {
    AVStream* os = out_->streams[out_index];
    // mp4 требует строго растущих dts
    auto& last = last_dts_[out_index];
    if (last != AV_NOPTS_VALUE && pkt->dts <= last) pkt->dts = last + 1;
    if (pkt->pts < pkt->dts) pkt->pts = pkt->dts;
    last = pkt->dts;
    pkt->stream_index = os->index;
    pkt->pos = -1;

    if (av_interleaved_write_frame(out_, pkt) >= 0) {
        write_errors_ = 0;
        return true;
    }
    if (++write_errors_ == 1) spdlog::warn("recorder: write frame failed");
    if (write_errors_ < kMaxWriteErrors) return true;
    spdlog::error("recorder: запись в файл невозможна (диск?)");
    syncer_.mark_failed();
    return false;
}

bool SegmentWriter::write_audio(AVPacket* pkt) {
    if (pkt->dts < 0) return true;  // разгон кодера AAC
    av_packet_rescale_ts(pkt, audio_->time_base(), out_->streams[out_audio_]->time_base);
    return write_out(pkt, out_audio_);
}

bool SegmentWriter::write(const AVPacket* src) {
    if (!out_) return false;
    const bool is_video = src->stream_index == video_idx_;
    if (!is_video && src->stream_index != audio_idx_) return true;

    const AVRational tb = in_->streams[src->stream_index]->time_base;
    const std::int64_t dts = src->dts != AV_NOPTS_VALUE ? src->dts : src->pts;
    if (dts == AV_NOPTS_VALUE) return true;

    if (!started_) {
        if (!is_video || !(src->flags & AV_PKT_FLAG_KEY)) return true;
        base_us_ = av_rescale_q(dts, tb, AV_TIME_BASE_Q);
        started_ = true;
    }

    const std::int64_t rel_us = av_rescale_q(dts, tb, AV_TIME_BASE_Q) - base_us_;
    if (rel_us < 0) return true;  // звук, предшествующий первому кадру

    // Реальное начало: пока открывался поток, кадры копились в буфере и пришли
    // пачкой, поэтому «время открытия файла» опаздывает на секунду-две.
    // Точнее всего самый быстрый пакет: момент прихода минус его метка
    if (is_video) {
        const double start = unix_now() - rel_us / 1e6;
        if (start < meta_.started && meta_.started - start < kMaxStartFixSec) meta_.started = start;
        video_end_us_ = std::max(video_end_us_, rel_us);
        if (!start_saved_ && std::chrono::steady_clock::now() - opened_ >= kStartSettled) {
            start_saved_ = true;
            index_.put(meta_);
        }
    }

    bool ok = true;
    const auto sink = [&](AVPacket* p) { ok = write_audio(p) && ok; };
    if (!is_video) {
        audio_->push(src, rel_us, sink);
        return ok;
    }
    if (audio_) audio_->keep_up(rel_us, sink);

    AVPacket* pkt = av_packet_clone(src);
    if (!pkt) return true;
    const std::int64_t base = av_rescale_q(base_us_, AV_TIME_BASE_Q, tb);
    pkt->pts = (src->pts != AV_NOPTS_VALUE ? src->pts : dts) - base;
    pkt->dts = dts - base;
    av_packet_rescale_ts(pkt, tb, out_->streams[0]->time_base);
    const std::int64_t shift = smoother_.shift(pkt->dts);
    pkt->dts += shift;
    pkt->pts += shift;
    ok = write_out(pkt, 0) && ok;
    av_packet_free(&pkt);
    return ok;
}

void SegmentWriter::close() {
    if (!out_) return;
    if (audio_ && started_) audio_->finish(video_end_us_, [&](AVPacket* p) { write_audio(p); });
    av_write_trailer(out_);
    free_output();
    syncer_.follow("");

    const auto full = fs::path(root_) / meta_.path;
    std::error_code ec;
    const auto size = fs::file_size(full, ec);
    const bool gone = ec == std::errc::no_such_file_or_directory;
    if (gone || !started_ || (!ec && size == 0)) {
        // Ни одного кадра — пустышка в архиве не нужна. Другая ошибка диска не повод удалять видео
        fs::remove(full, ec);
        meta_.gone = true;
        index_.put(meta_);
        return;
    }
    meta_.size = ec ? 0 : static_cast<long long>(size);
    meta_.ended = unix_now();
    // Камера пропала: файл закрывается через десятки секунд после последнего
    // кадра, и архив обещал бы видео, которого нет
    const double video_end = meta_.started + video_end_us_ / 1e6 + kFrameSec;
    if (std::abs(meta_.ended - video_end) > kMaxTailSec) meta_.ended = video_end;
    index_.put(meta_);
    spdlog::info("segment closed: {}", meta_.path);
}

void SegmentWriter::recover_unfinished(db::Database& db, const std::string& recordings_path) {
    struct Row {
        long long id;
        std::string path;
        double started;
    };
    const auto rows = db.tx([](pqxx::work& w) {
        std::vector<Row> out;
        for (const auto& r : w.exec("SELECT id, file_path, EXTRACT(EPOCH FROM started_at)::float8 AS started "
                                    "FROM recordings WHERE ended_at IS NULL"))
            out.push_back({r["id"].as<long long>(), r["file_path"].as<std::string>(), r["started"].as<double>()});
        return out;
    });
    for (const auto& row : rows) {
        struct stat st {};
        const auto path = (fs::path(recordings_path) / row.path).generic_string();
        const bool exists = stat(path.c_str(), &st) == 0;
        // Длина самого видео надёжнее времени файла: если часы сервера перевели уже после
        // начала записи, архив обещал бы часы видео, которых нет
        media::VideoInfo info;
        double duration = 0;
        if (exists) duration = media::probe_file(path, info, true) == 0 && info.duration > 0
                                   ? info.duration
                                   : std::max(0.0, static_cast<double>(st.st_mtime) - row.started);
        db.tx([&](pqxx::work& w) {
            if (!exists || st.st_size == 0)
                w.exec_params("DELETE FROM recordings WHERE id=$1", row.id);
            else
                w.exec_params(
                    "UPDATE recordings SET file_size=$2, "
                    "ended_at=started_at + make_interval(secs => $3), duration=make_interval(secs => $3) "
                    "WHERE id=$1",
                    row.id, static_cast<long long>(st.st_size), duration);
        });
    }
    if (!rows.empty())
        spdlog::info("recovery: закрыто записей, оставшихся с прошлого запуска: {}", rows.size());
}

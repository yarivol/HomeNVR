#pragma once
// Один сегмент архива: MP4-файл + строка в recordings (ТЗ §19, §36).
// Общий для обоих режимов записи (постоянная / по движению).
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
}

#include "../db/database.hpp"
#include "dts_smoother.hpp"
#include "file_syncer.hpp"
#include "audio_transcoder.hpp"

class SegmentWriter {
public:
    SegmentWriter(db::Database& db, std::string recordings_path);
    ~SegmentWriter() { close(); }

    // lead_sec — сколько секунд видео уже лежит в pre-buffer: сегмент
    // начинается раньше текущего момента, это обязано попасть в started_at
    bool open(AVFormatContext* in, int video_idx, int audio_idx, double lead_sec);

    // Первым в сегмент попадает видео-кейфрейм, всё до него отбрасывается.
    // false — писать дальше нельзя (диск полон, поток разорван): сегмент закрыть
    bool write(const AVPacket* pkt);

    void close();
    // Сегмент закрылся, пока база лежала. Следующего можно ждать часами (запись по движению),
    // и всё это время архив показывал бы, что запись ещё идёт
    void flush_pending();
    bool is_open() const { return out_ != nullptr; }
    bool disk_failed() const { return syncer_.failed(); }  // видео не доходит до диска
    bool disk_stuck() const { return syncer_.stuck(); }    // и даже не отвечает
    double elapsed_sec() const;  // длительность сегмента к этому моменту
    bool clock_changed() const;  // часы сервера перевели уже после начала сегмента

    // Записи, не закрытые из-за падения/отключения питания: конец берём по длине
    // самого видео, а не «сейчас» (иначе после ночного простоя сегмент «длился» всю ночь)
    static void recover_unfinished(db::Database& db, const std::string& recordings_path);

private:
    struct Meta {
        long long id = 0;  // 0 — INSERT ещё не прошёл
        std::string path;
        double started = 0, ended = 0;  // unix-время, 0 = не закончен
        long long size = 0;
        std::string codec;
        int width = 0, height = 0;
    };

    bool save(Meta& m);     // INSERT/UPDATE; false — БД недоступна
    void retry_pending();   // БД ожила — дописываем накопившееся
    bool write_out(AVPacket* pkt, int out_index);
    bool write_audio(AVPacket* pkt);  // пакет от перекодировщика
    void free_output();

    db::Database& db_;
    std::string root_;
    FileSyncer syncer_;

    AVFormatContext* in_ = nullptr;
    AVFormatContext* out_ = nullptr;
    std::unique_ptr<AudioTranscoder> audio_;
    int video_idx_ = -1, audio_idx_ = -1;
    int out_audio_ = -1;
    bool started_ = false;
    bool start_saved_ = false;          // уточнённое начало уже записано в БД
    std::int64_t base_us_ = 0;          // время первого кейфрейма во входном потоке
    std::int64_t video_end_us_ = 0;     // метка последнего кадра от начала файла
    double lead_sec_ = 0;
    std::chrono::steady_clock::time_point opened_{};
    double clock_offset_ = 0;  // часы сервера минус монотонные при открытии
    std::vector<std::int64_t> last_dts_;  // по выходным потокам
    DtsSmoother smoother_;  // видео
    int write_errors_ = 0;

    Meta meta_;
    std::vector<Meta> pending_;  // закрытые сегменты, не попавшие в БД
    std::chrono::steady_clock::time_point next_flush_{};
};

#pragma once
// Проверка RTSP-потока через libavformat (ТЗ §28).
#include <atomic>
#include <string>

namespace rtsp {

enum class Audio { None, Silent, Playing };

// Пытается открыть RTSP-поток и прочитать несколько кадров.
// timeout_sec — таймаут подключения (TCP).
// Возвращает true, если поток открылся и удалось получить видеопакет.
// keep_running — прервать проверку, как только флаг станет false.
// codec — сюда записать название видеокодека (h264, hevc).
// audio — есть ли звук на самом деле: бывает, что он объявлен, а микрофон выключен.
// rejected — камера ответила, но логин или пароль ей не подошёл.
// error — код ошибки подключения из libav, 0 — подключиться удалось. Код 403 двусмысленный:
// одни камеры отвечают им на неверный пароль, другие, когда у них кончились места, см. no_places().
bool probe(const std::string& url, int timeout_sec = 10,
           const std::atomic<bool>* keep_running = nullptr, std::string* codec = nullptr,
           bool* rejected = nullptr, Audio* audio = nullptr, int* error = nullptr);

}  // namespace rtsp

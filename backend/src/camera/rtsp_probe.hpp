#pragma once
// Проверка RTSP-потока через libavformat (ТЗ §28).
#include <atomic>
#include <string>

namespace rtsp {

// Пытается открыть RTSP-поток и прочитать несколько кадров.
// timeout_sec — таймаут подключения (TCP).
// Возвращает true, если поток открылся и удалось получить видеопакет.
// keep_running — прервать проверку, как только флаг станет false.
// codec — сюда записать название видеокодека (h264, hevc).
// rejected — камера ответила, но логин или пароль ей не подошёл.
bool probe(const std::string& url, int timeout_sec = 10,
           const std::atomic<bool>* keep_running = nullptr, std::string* codec = nullptr,
           bool* rejected = nullptr);

}  // namespace rtsp

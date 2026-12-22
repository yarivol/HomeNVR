#pragma once
// Проверка RTSP-потока через libavformat (ТЗ §28).
#include <atomic>
#include <string>

namespace rtsp {

// Пытается открыть RTSP-поток и прочитать несколько кадров.
// timeout_sec — таймаут подключения (TCP).
// Возвращает true, если поток открылся и удалось получить видеопакет.
// keep_running — прервать проверку, как только флаг станет false.
bool probe(const std::string& url, int timeout_sec = 10,
           const std::atomic<bool>* keep_running = nullptr);

}  // namespace rtsp

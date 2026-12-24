#pragma once
// Запуск внешних процессов (ffmpeg): live HLS, архивные сессии, экспорт.
#include <sys/types.h>

#include <atomic>
#include <string>
#include <vector>

namespace proc {

// Запускает argv[0] из PATH. Возвращает pid или -1.
// stderr_fd >= 0 — дескриптор, куда направить stderr процесса; stdin_fd >= 0 — откуда его stdin.
//
// Почему posix_spawn, а не fork+exec: между fork и exec у ребёнка обработчики
// сигналов и сигнальный pipe asio ОБЩИЕ с backend'ом. SIGTERM, посланный
// ребёнку в этот момент, доезжал до Crow, и backend выключался целиком.
pid_t spawn(const std::vector<std::string>& argv, int stderr_fd = -1, int stdin_fd = -1);

// SIGTERM, ожидание до grace_ms, затем SIGKILL. Процесс гарантированно собран.
void terminate(pid_t pid, int grace_ms = 2000);

// Запустить и дождаться. true — процесс завершился с кодом 0.
// Прерывается по таймауту или когда *keep_running станет false.
// Хвост stderr пишется в лог (credentials маскируются).
bool run(const std::vector<std::string>& argv, int timeout_sec, const std::string& log_tag,
         const std::atomic<bool>* keep_running = nullptr);

// Неблокирующе вычитывает fd и пишет строки в лог (credentials маскируются)
void drain_to_log(int fd, const std::string& log_tag, std::string& partial);

// rtsp://user:pass@host -> rtsp://***@host (ТЗ §58: секреты не попадают в логи)
std::string mask_credentials(const std::string& text);

}  // namespace proc

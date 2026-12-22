# DEVELOPMENT.md — Запуск и разработка

## Требования

- Debian 13 (или любой Linux/Windows с Docker)
- Docker + Docker Compose plugin

## Первый запуск

```bash
# 1. Переменные окружения
cp .env.example .env
# отредактируйте .env — задайте надёжный POSTGRES_PASSWORD

# 2. Секрет для шифрования паролей камеры (AES-GCM, ТЗ §39)
mkdir -p data/config
openssl rand -hex 32 > data/config/secret_key
chmod 600 data/config/secret_key

# 3. Запуск всей системы
docker compose up -d --build

# 4. Проверка
curl http://localhost/health        # через nginx -> backend
curl http://localhost/api/system/status
```

Откройте http://<ip-сервера> — при первом запуске показывается
мастер настройки (setup wizard, ТЗ §73.5).

## Структура

| Путь | Что это |
|---|---|
| `backend/` | C++20 backend (Crow, CMake) |
| `backend/db/migrations/` | SQL-миграции, применяются backend'ом при старте |
| `frontend/` | Next.js + TypeScript + Tailwind |
| `nginx/nginx.conf` | Единственная внешняя точка входа (порт 80) |
| `data/` | Persistent volumes: postgres, recordings, thumbnails, exports, config |

## Полезные команды

```bash
docker compose logs -f backend      # логи backend
docker compose ps                   # статус контейнеров
docker compose down                 # остановить
docker compose up -d --build backend  # пересобрать только backend
docker compose restart nginx        # применить изменения nginx.conf
```

## Troubleshooting (опыт первого развёртывания)

| Проблема | Причина | Решение |
|---|---|---|
| Пустая страница в браузере | CSP `script-src 'self'` блокирует inline-скрипты Next.js | `'unsafe-inline'` в script-src (уже исправлено) |
| `/health` отдаёт 404 от frontend | nginx не имел маршрута /health | добавлен `location = /health` |
| Internal compiler error при сборке | Мало RAM в VM при `-j$(nproc)` | сборка с `-j2` |
| Изменения nginx.conf не действуют | Конфиг смонтирован в контейнер, но nginx его не перечитал | `docker compose restart nginx` |
| В Debian 13 нет пакета `docker-compose-v2` | В репозитории Debian он называется `docker-compose` (это v2) | `apt install docker-compose` |
| **Весь backend завис (все потоки)** | Вложенный `db.tx()`: `MotionDetector::save_event` вызывал `min_event_sec()` внутри лямбды транзакции → самодедлок на `Database::mutex_` | исправлено; добавлена защита: вложенный `tx()` бросает исключение вместо зависания; диагностика: `gdb -p 1 -batch -ex 'thread apply all bt'` в контейнере |
| VM не отвечает во время `docker compose build` | Компиляция C++ + работающие контейнеры съедают всю RAM → swap thrash | swap-файл/раздел; не собирать под нагрузкой; `-j2` |
| Видео не играет в Chromium (readyState 0) | `canPlayType('application/vnd.apple.mpegurl')` отвечает "maybe", но нативно HLS не играет | HlsPlayer: приоритет hls.js (MSE), нативный — только fallback |
| Circular overwrite не удаляет сегменты | Цель очистки была фиксированная 85% — при лимите <85% цикл не запускался | гистерезис: чистим до `max_storage_usage - 5%` |
| Frontend в restart-loop от autoheal | Next standalone слушает на `$HOSTNAME` (id контейнера), healthcheck на 127.0.0.1 не проходил | `ENV HOSTNAME=0.0.0.0` в frontend Dockerfile |
| nginx/frontend healthcheck fail | `localhost` резолвится в ::1, wget туда не ходит | healthcheck на `127.0.0.1` |
| В режиме «по движению» запись не останавливается | reload детектора посреди активного события терял `motion.ended` | детектор завершает событие при закрытии сессии |
| Архив/экспорт свежего (ещё пишущегося) сегмента — 404 или ffmpeg «не кончается» | SQL исключал активный сегмент; без `-t` ffmpeg читает растущий fMP4 до его закрытия | `COALESCE(ended_at, now())` в выборке + `-t <длительность>` в ffmpeg |

### Устойчивость к зависаниям (аудит 2026-10)

| Проблема | Причина | Решение |
|---|---|---|
| Запись молча умирает при «тихой» смерти сети (NAT timeout, half-open TCP) | Опция RTSP `stimeout` удалена в FFmpeg 7 — таймаут не действовал | `timeout` (FF≥5) + `stimeout` (FF<5) + `interrupt_callback` (avx::Interrupt) с дедлайнами open/read |
| После рестарта в БД копились записи с `ended_at IS NULL` | SIGTERM не обрабатывался — close_segment не выполнялся | recovery при старте + SIGTERM/SIGINT → `app.stop()` → graceful stop + `stop_grace_period: 30s` |
| Очередь экспортов зависала навсегда | `waitpid` без таймаута | потолок 10 мин (WNOHANG-поллинг), SIGKILL, удаление частичных файлов; sweep файлов-сирот при старте |
| Один запрос с неверным типом JSON мог уронить backend | `.i()`/`.b()`/`.s()` бросают исключение, Crow его не ловит | все разборы — через try/catch → 400 (routes_auth/setup/camera/admin/stream) |
| Настройки принимали любые значения (segment=0 → флуд сегментов, max_usage=0 → стирание архива) | whitelist был только на имена ключей | таблица правил с диапазонами (routes_admin.cpp kSettingsRules) |
| Файлы записей без строки в БД копились вечно | INSERT в open_segment мог упасть после создания файла | StorageManager::cleanup_orphan_files (раз в 10 циклов, файлы старше 1 ч) |
| Мёртвый live-плейлист при замершем RTSP | ffmpeg без таймаутов ввода | `-timeout`/`-rw_timeout` 15 с в live_stream |
| Долгие архивные сессии (до 60 с) исчерпывали пул Crow на 2-ядерной VM → ложный unhealthy → рестарт | `multithreaded()` = hardware_concurrency = 2 | `multithreaded(4)` |
| Диск заполнен «не архивом» — чистка стирала записи впустую | usage считается по всему диску | `non_archive_bytes` в /api/storage + предупреждение в UI |

### Падения, потери записей и UI (2026-12)

| Проблема | Причина | Решение |
|---|---|---|
| **Сохранение настроек камеры роняло весь backend** | LiveStream убивал ffmpeg сразу после `fork`: SIGTERM попадал в ещё общий с родителем signal-pipe asio, и backend честно завершался сам | `posix_spawn` со сбросом обработчиков и маски сигналов (`common/process`); флаг reload сбрасывается |
| При остановке backend убивал все процессы контейнера | `kill(pid)` вызывался с pid = -1 | `proc::terminate` не принимает pid <= 0 |
| **Камера со звуком G.711 не писалась вообще** | MP4 не поддерживает PCM A-law/mu-law, файл не открывался | звук перекодируется в AAC, видео по-прежнему без перекодирования |
| Рестарт PostgreSQL ронял backend | исключение из потока экспорта/хранилища — `std::terminate` | потоки ловят исключения; закрытие сегмента повторяется, когда БД вернулась |
| В режиме «по движению» после рестарта писалось всё подряд | «последнее движение» = `time_point::min()`, вычитание переполнялось | монотонные миллисекунды, 0 = движения ещё не было |
| Спокойно идущий человек не замечался | разница соседних кадров — только узкие полоски по краям объекта, меньше порога площади | сравнение с фоном, см. «Motion pipeline» в DESIGN |
| При отключении питания пропадали последние десятки секунд | готовые фрагменты ждали в буфере ffmpeg (256 КБ) | `AVFMT_FLAG_FLUSH_PACKETS`: на диск каждые 1-2 с |
| Архив и события сдвинуты на 1-10 с | `started_at` не учитывал pre-buffer и кадры, накопленные при подключении | начало вычисляется по меткам кадров |
| Экспорт/архив начинались не с того места | у первого сегмента не учитывалось смещение внутри файла | `inpoint`/`outpoint` на каждый кусок (`media/archive_range`) |
| Ночью (00:00-03:00) архив и события «пустые» | сутки считались по UTC | `?from=&to=`, границы суток задаёт браузер |
| Дата в архиве прыгала обратно | параметр `?date=` применялся при каждой смене даты | `?at=` читается один раз и убирается из адреса |
| Чёрный экран до F5 сразу после старта | плейлиста ещё нет (404), hls.js не повторяет загрузку манифеста | HlsPlayer повторяет сам, про неподдержанный H.265 пишет словами |
| ONVIF: изменение видео не применялось | в `SetVideoEncoderConfiguration` уходил `<Configurations>` без объявленных префиксов, а менялся первый профиль, часто это суб-поток | правильный элемент с xmlns; профили отсортированы, первый — основной |
| ONVIF: NotAuthorized при верном пароле | часы камеры расходятся с сервером | метка времени берётся по часам камеры (`GetSystemDateAndTime`) |
| `/stream/` отдавался без CSP и прочих заголовков | `add_header` в `location` отменяет унаследованные | убран, `Cache-Control` ставит backend |

**Стенд без камеры и Docker.** Backend собирается на голом Debian 13 (пакеты из `backend/Dockerfile`):
`cmake -B build && cmake --build build -j2`, запуск с переменными из `docker-compose.yml` и
`MIGRATIONS_PATH=backend/db/migrations`. Камеру заменяет mediamtx с двумя ffmpeg-издателями.
В WSL1 nginx обрывает ответы больше ~70 КБ (ошибка WSL, повторяется с любым апстримом):
для проверок там нужны большие `proxy_buffers`.

## Backup и восстановление (ТЗ §68, Phase 7)

```bash
./scripts/backup.sh     # создаёт data/backups/homenvr-backup-<дата>.tar.gz
                        # (PostgreSQL dump + конфиги + ключи; записи не входят)
./scripts/restore.sh data/backups/homenvr-backup-XXX.tar.gz   # восстановление
```

Хранятся последние 7 бэкапов. Для регулярного бэкапа добавить в cron:
`0 3 * * * /home/user/HomeNVR/scripts/backup.sh`

## Recovery (Phase 7)

- Все контейнеры: `restart: unless-stopped` (автозапуск после reboot).
- Healthchecks у всех сервисов; контейнер `autoheal` перезапускает любой
  unhealthy-контейнер автоматически (защита от зависаний).
- Логи docker: ротация json-file 10MB × 3; backend пишет также в
  `data/logs/backend.log` (spdlog rotating, 10MB × 3).
- Просмотр логов из UI: админка → вкладка «Логи» (`GET /api/admin/logs`, только ADMIN).
- Уровень логов backend: env `LOG_LEVEL` (`debug`/`info`/`warn`/`error`, по умолчанию `info`).
  Для подробной отладки: `LOG_LEVEL=debug` в `docker-compose.yml` у backend + recreate.

## После перезагрузки сервера

Все контейнеры имеют `restart: unless-stopped` (ТЗ §55) —
система поднимается автоматически.

## Безопасность

- `data/` и `.env` в `.gitignore` — секреты не попадают в Git
- PostgreSQL не опубликован наружу (нет `ports:` у сервиса)
- Наружу смотрит только nginx (порт 80)

## CI (GitHub Actions)

- `.github/workflows/backend-ci.yml` — на каждый push/PR в `main`, затрагивающий
  `backend/**`: сборка backend-образа (`docker/build-push-action`, эквивалент
  `docker compose build backend`) с кэшем слоёв `type=gha` — повторные сборки
  занимают минуты вместо полной перекомпиляции. Падение сборки = красный пайплайн.
- `.github/workflows/frontend-ci.yml` — на изменения `frontend/**`:
  `npm ci` + `next build` (включает полную проверку типов TypeScript),
  кэш npm. Зависимости фиксированы в `frontend/package-lock.json` —
  его обязательно коммитим при обновлении пакетов (`npm install` локально).

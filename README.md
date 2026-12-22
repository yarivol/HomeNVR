# myMediaCombain

Домашняя WEB-система видеонаблюдения / NVR для **одной IP-камеры**.

Полное техническое задание: [docs/TZ.txt](docs/TZ.txt) (v2.1).

## Что делает система

Пользователь через браузер (desktop и mobile) может:

- смотреть камеру в реальном времени (HLS; WebRTC — в следующей версии);
- просматривать архив на шкале времени: переход к любому моменту, масштаб 24/6/1 ч, скорость 0.5x-8x;
- находить события движения (motion detection) и сразу открывать нужный момент;
- скачивать в MP4 любой фрагмент или отдельное событие.

## Роли

| Роль | Возможности |
|---|---|
| **USER** | live view, архив, события, скачивание |
| **ADMIN** | всё, что USER + настройки камеры, записи, motion, storage, пользователи |

## Технологический стек

| Слой | Технологии |
|---|---|
| Frontend | Next.js, TypeScript, React, Tailwind CSS |
| Backend | C++20+, REST API, WebSocket, FFmpeg/libav, OpenCV, ONVIF |
| База данных | PostgreSQL (только metadata) |
| Reverse proxy | Nginx (единственная внешняя точка входа) |
| Платформа | Debian 13, Docker, Docker Compose |

## Архитектура

```
Browser → Nginx ─┬─→ Next.js (UI)
                 └─→ C++ Backend ─┬─→ ONVIF/RTSP → IP Camera
                                  ├─→ PostgreSQL (metadata)
                                  └─→ /data/recordings (видео на диске)
```

## Структура репозитория

```
myMediaCombain/
├── docs/
│   ├── TZ.txt            # Техническое задание v2.1
│   ├── DESIGN.md         # Архитектура
│   └── DEVELOPMENT.md    # Запуск и разработка
├── README.md             # Этот файл (в корне — показывается на GitHub)
├── frontend/             # Next.js приложение
├── backend/              # C++ backend
├── nginx/                # Конфигурация Nginx
├── scripts/              # Бэкап, восстановление, обход API
├── tests/e2e/            # Сквозной тест всей системы с тестовой камерой
├── docker-compose.yml    # Оркестрация контейнеров
└── data/                 # Persistent volumes (postgres, recordings, config)
```

## Ключевые принципы

- Одна камера, только WEB-интерфейс
- RTSP не покидает backend; браузеру отдаётся WebRTC/HLS
- Видео хранится на диске сегментами 1–5 минут
- Режимы записи: постоянная (continuous) или по движению (motion) с pre-buffer 10 с
- Циклическая перезапись: при заполнении диска удаляются самые старые сегменты
- Простой интерфейс для пользователя без IT-навыков (русский язык)

## Этапы разработки (roadmap)

- [x] **Phase 1** — Infrastructure ✅ проверено на Debian 13
- [x] **Phase 2** — Camera (ONVIF/RTSP/reconnect) + auth (argon2id, сессии, rate limit) + setup wizard ✅ API проверено
- [x] **Phase 3** — Recording: сегментная запись (stream copy, fMP4), circular overwrite, /api/storage, запись по движению (pre-buffer + cooldown) ✅ проверено
- [x] **Phase 4** — Motion: OpenCV pipeline, зоны detect/ignore, события, thumbnails, /api/events ✅ код собран
- [x] **Phase 5** — Web UI: setup wizard, login, live (hls.js), архив, события, скачивание ✅ UI рендерится
- [x] **Phase 6** — Admin panel: камера, видео (ONVIF), запись, motion, хранилище, пользователи, система, логи ✅ код собран
- [x] **Phase 7** — Hardening: health checks + autoheal (recovery), ротация логов (docker + spdlog), backup/restore скрипты ✅ (HTTPS — при привязке домена, ТЗ §73.6)

## Статус развёртывания

Система **развёрнута и полностью протестирована** на Debian 13 (VirtualBox):
smoke-тест 31/31 PASS — auth (argon2id, сессии, rate limit 429), RBAC (USER/ADMIN),
камера (RTSP reconnect, вкл/выкл), запись сегментов с ротацией (continuous и
по движению с pre-buffer), live HLS, motion-события с thumbnails и зонами,
архивный HLS (включая активный сегмент и дыры от circular overwrite),
экспорт MP4, circular overwrite (max_storage_usage + min_free_space),
WS-realtime в UI, autoheal (SIGSTOP-тест: автоперезапуск за ~90 с), backup/restore.
Soak: 0 ошибок backend за 30 мин под нагрузкой.

**Аудит (2026-10):** полный ручной аудит backend/frontend/infra, закрыты:
типобезопасный разбор JSON во всех роутах (исключение не покидает handler),
RTSP-таймауты под FFmpeg 7 + interrupt_callback (мёртвая сеть не вешает запись),
серверная валидация значений настроек, recovery «осиротевших» записей при старте
+ SIGTERM-graceful stop, потолок ожидания ffmpeg в экспорте, чистка файлов-сирот,
честные длительность/время motion-событий (фильтр коротких срабатываний),
лимит тела запроса в nginx, no-new-privileges для контейнеров, UI для лимитов
хранилища и pre-buffer.

Тестирование без реальной камеры: `bash tests/e2e/run.sh` в чистой копии репозитория,
см. раздел «Тесты» в [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

**Доработка (2026-12):** исправлены падения и потери записей (полный список с причинами в
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)), добавлены автопоиск потоков камеры через ONVIF,
шкала времени в архиве, редактор зон движения, смена пароля и роли пользователей.
Проверено на стенде (PostgreSQL 17, mediamtx, имитация ONVIF-камеры, Chrome):
мастер настройки, запись со звуком G.711, запись по движению, обрыв и возврат камеры,
рестарт PostgreSQL, SIGKILL backend'а, просмотр и скачивание архива.

Второй проход: детектор движения настроен на настоящих видео (пешеходы, трасса, листва, снег),
восстановление из бэкапа больше не теряет видео, при перезапуске базы интерфейс ждёт, а не
выкидывает на вход, исправлен звук AAC, H.265 отдаётся в формате, который понимают устройства Apple. Всё это закрыто
модульными тестами и сквозным тестом на настоящих образах, оба запускаются в CI.

Третий проход: «неудобные» камеры. Второй поток не открывается или в MJPEG, смена разрешения и
звука на ходу, неверный адрес в ответах ONVIF: эфир, события и архив теперь это переживают, а
сохранение настроек движения не прерывает запись.

⏳ Осталось проверить: Safari на настоящем iPhone, а с реальной камерой ONVIF-автообнаружение профилей
и запись видео-параметров (вкладка «Видео» реализована: чтение конфигурации/опций,
SetVideoEncoderConfiguration с проверкой применения; пока проверено только на
имитации ONVIF-камеры, а реальные модели отклоняются от стандарта каждая по-своему).

## Запуск

См. [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

```bash
cp .env.example .env
mkdir -p data/config && openssl rand -hex 32 > data/config/secret_key
docker compose up -d --build
```

## Документация

Документация ведётся параллельно с кодом: каждое изменение кода сопровождается обновлением README и документов в `docs/`.

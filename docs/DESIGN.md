# DESIGN.md — Архитектура myMediaCombain NVR

Основано на ТЗ v2.1 ([TZ.txt](TZ.txt)).

## 1. Компоненты

| Контейнер | Образ/стек | Назначение |
|---|---|---|
| `nginx` | nginx:alpine с нашим конфигом | Единственная внешняя точка входа, reverse proxy, отдача файлов |
| `frontend` | Next.js + TS + Tailwind | UI: setup wizard, login, live, архив, события, admin panel |
| `backend` | C++20, CMake, Crow | Работа с камерой (ONVIF/RTSP), запись, motion detection, REST API, WebSocket, HLS, экспорт |
| `postgres` | postgres:16 | Metadata: пользователи, камера, записи, события, экспорты, настройки |

## 2. Схема потоков

```
                    INTERNET (опционально, HTTPS)
                        |
                      NGINX  :80/:443
                        |
        +---------------+----------------+
        | /              | /api, /ws      | /download
        v                v                v
     Next.js         C++ Backend      Video Storage
                         |
        +---------+------+------+--------+
        |         |             |        |
      ONVIF     RTSP       Motion Det.  Export
        |         |        (OpenCV)   (FFmpeg)
        +----+----+             |
             |                  |
          IP CAMERA      PostgreSQL
                         /data/recordings
                         /data/thumbnails
                         /data/exports
```

## 3. Backend (C++) — модули

```
backend/
├── CMakeLists.txt
├── Dockerfile
├── db/migrations/    # SQL-миграции, применяются при старте
├── tests/            # модульные тесты (детектор движения, адреса RTSP, шифрование, запуск процессов, даты)
└── src/
    ├── main.cpp          # точка входа, роутинг, сборка компонентов
    ├── api/              # REST API: auth, setup wizard, camera, storage (ТЗ §40)
    ├── auth/             # argon2id хеширование, сессии (HttpOnly cookie), require_user/require_admin
    ├── camera/           # ONVIF-клиент (WS-Security, при ответе 401 — HTTP Digest; время берёт
    │                     # с часов камеры), discovery (поиск потоков), RTSP probe (libavformat),
    │                     # CameraManager: state machine + exponential backoff reconnect (ТЗ §57)
    ├── recorder/         # SegmentRecorder (чтение потока, режимы) + SegmentWriter (файл и
    │                     # строка в БД) + AudioTranscoder (любой звук → AAC, паузы → тишина).
    │                     # RTSP → MP4 сегменты 5 мин, stream copy,
    │                     # ротация на кейфрейме, fMP4 (файл читаем даже при обрыве), metadata в БД.
    │                     # Режимы записи (ТЗ §18): continuous (всегда) | motion (pre-buffer
    │                     # кольцевой буфер 10с + запись пока есть движение + cooldown 10с,
    │                     # события от MotionDetector)
    ├── stream/           # LiveStream: ffmpeg RTSP→HLS под супервизором (ТЗ §73.1)
    ├── media/            # archive_range: выборка куска архива по времени (общая для
    │                     # просмотра и экспорта), обрезка по inpoint/outpoint
    ├── exporter/         # Exporter: очередь экспортов, concat сегментов → MP4 (stream copy),
    │                     # TTL 1 час, статусы QUEUED/PROCESSING/READY/FAILED/EXPIRED (ТЗ §38)
    ├── motion/           # MotionAnalyzer: сам алгоритм (кадр → оценка), без камеры и БД;
    │                     # MotionDetector: чтение суб-потока и события (ТЗ §21),
    │                     # зоны detect/ignore (ТЗ §23), cooldown + min duration (ТЗ §22),
    │                     # thumbnails JPEG (ТЗ §26), события в motion_events (ТЗ §24)
    ├── storage/          # StorageManager: circular overwrite (ТЗ §20), statvfs,
    │                     # удаление старейших сегментов до 85%, storage.warning/critical в WS,
    │                     # чистка motion_events + thumbnails старше архива (ретенция событий = архиву),
    │                     # чистка HLS-сессий архива старше 2 часов, возврат в архив видео,
    │                     # которых нет в БД (см. «Файлы без строки в БД»)
    ├── ws/               # WebSocket-хаб, broadcast событий (ТЗ §41), авторизация по сессии
    ├── db/               # libpqxx: подключение с retry, миграции; при обрыве связь
    │                     # восстанавливает отдельный поток, запросы ждут не больше секунды
    └── common/           # конфиг из env, AES-256-GCM для секретов камеры (ТЗ §39),
                          # process: запуск ffmpeg (чистая маска сигналов, таймауты, лог)
```

### Reconnect state machine (ТЗ §57)

```
CONNECTED → DISCONNECTED → RECONNECTING → CONNECTED
```

Каждый переход публикует WebSocket-событие `camera.*`.

### Live view и архив (ТЗ §73.1, §73.2)

- **Live:** backend запускает FFmpeg (RTSP → HLS, видео stream copy, звук в AAC) с суб-потока, если он есть, и отдаёт плейлист/сегменты через `/stream/live/`. Задержка 2–5 сек. WebRTC — post-MVP.
- **Архив:** `POST /api/archive/session {start, end}` (до 2 ч) — HLS-плейлист из записанных сегментов на лету (remux MP4→HLS со stream copy — дёшево). В ответе `url` и `parts: [{at, offset, duration}]`: какому реальному времени (мс) соответствует секунда плеера, с учётом дыр в записи. Если внутри периода у камеры сменился формат (кодек, разрешение или звук), кусок обрывается на стыке, а поле `next` говорит, откуда просить следующий. Так же обрезается кусок больше 300 МБ (у 4K это 2-3 минуты), чтобы просмотр начинался без долгого ожидания. UI просит куски по 10 минут и подгружает следующий сам.
- **H.265:** HLS в fMP4 с меткой `hvc1` (иначе не играют Safari и iPhone), H.264 остаётся в MPEG-TS.
- **Скачивание:** только здесь сегменты склеиваются в единый MP4 (export). На смене формата файл заканчивается, `next` работает так же, как у архива, и UI скачивает следующий файл сам.
- **Другие кодеки (MJPEG, MPEG-4):** видео не перекодируется, а браузер их не играет. Запись, события и скачивание работают, вместо эфира и просмотра архива UI объясняет, что включить в камере (`unplayable_codec` в `/api/camera`).

### Суб-поток (ТЗ §73.3)

Если камера отдаёт второй RTSP-поток: motion detection и live preview работают на суб-потоке (низкое разрешение), запись — на основном. Два RTSP URL в настройках камеры. Fallback — уменьшенная копия основного потока (320×180).

Если суб-поток есть в настройках, но не открывается два раза подряд при живом основном, live и движение переходят на основной. Live переходит на основной и тогда, когда суб-поток в MJPEG.

### Motion pipeline (ТЗ §21, §60)

Кадры берутся из суб-потока (или уменьшенной копии основного) — минимальная нагрузка на CPU.
Движение = кадр отличается от фона (плавно обновляемого среднего; даёт силуэт объекта целиком)
И внутри силуэта что-то меняется между соседними кадрами (иначе «движением» были бы
припаркованная машина и включённый свет). Поддержка зон detection/ignore, pre-buffer (кольцевой буфер кадров ~10 сек).

- Площадь, с которой начинается движение, зависит от чувствительности логарифмически:
  от 2% кадра (0.0) до 0.1% (1.0), по умолчанию 0.45%. Это человек в глубине двора.
- У каждого пикселя свой порог. Там, где картинка постоянно дрожит (листва, снег, вода),
  порог за 20-30 секунд поднимается, и место перестаёт давать события.
- Мгновенная смена яркости всего кадра (свет, переход на ИК-подсветку) движением не считается.
- Событие, которое не удалось сохранить (база перезапускается), ждёт в очереди и пишется позже.

### Запись

- FFmpeg, stream copy (без перекодирования для H.264)
- Аудио записывается, если камера его отдаёт (ТЗ §73.7)
- Сегменты 5 минут (дефолт): `/data/recordings/camera/YYYY/MM/DD/HH/mmss.mp4`
- Длительность файла считается по монотонным часам: перевод времени на сервере её не ломает
- **Файлы без строки в БД.** Появляются после восстановления из бэкапа (база старая, видео новые)
  или если база была недоступна при открытии файла. StorageManager не удаляет такие видео, а
  возвращает их в архив: время начала берёт из даты файла минус длительность. Удаляются только
  файлы, которые не открываются или в которых нет ни одного кадра. Проверка идёт при старте и раз в 10 циклов, до 500 файлов за раз
- Circular overwrite: при достижении `MAX_STORAGE_USAGE` (90%) удаляются самые старые сегменты (приоритет — непрерывность записи)

## 4. Библиотеки backend (ТЗ §73.4)

| Задача | Библиотека |
|---|---|
| HTTP/WebSocket | Crow |
| JSON | nlohmann/json |
| PostgreSQL | libpqxx |
| Логирование | spdlog |
| Password hashing | libargon2 |
| Видео | FFmpeg (libav*) |
| Motion | OpenCV |
| Зависимости | apt-пакеты Debian 13 внутри Docker-образа |

## 4. База данных (PostgreSQL)

Таблицы (ТЗ §31–38): `users`, `roles`, `camera`, `camera_profiles`, `recordings`, `motion_events`, `exports`, `system_settings`.

- Пароли пользователей — только hash (argon2/bcrypt)
- Пароли камеры и RTSP URL — зашифрованы (AES-GCM, ключ из Docker secret)
- Миграции — SQL-файлы, применяются backend'ом при старте

## 5. API (REST)

См. ТЗ §40. Аутентификация — сессия (HttpOnly cookie). Каждый защищённый endpoint проверяет роль. `/api/admin/*` — только ADMIN.

Дополнительно: `GET /api/admin/logs?lines=N` — хвост файлового лога backend (для вкладки «Логи»).

| Endpoint | Что делает |
|---|---|
| `GET /api/recordings?from=&to=`, `GET /api/events?from=&to=` | Период в миллисекундах: границы суток считает браузер в своём поясе. `?date=ГГГГ-ММ-ДД` — сутки UTC, для скриптов |
| `POST /api/camera/test` | Проверка без сохранения; пустой пароль — взять сохранённый, пустые адреса потоков при том же IP — проверить сохранённые, оба. Доступен без входа, пока не создан первый пользователь (мастер настройки) |
| `POST /api/camera/autodetect` | Найти потоки через ONVIF и сохранить: запись — самый крупный профиль, live и движение — самый мелкий |

Время во всех ответах — ISO 8601 UTC.

Коды ошибок: `400` неверные данные (в том числе тело не JSON-объект), `401` нет сессии,
`403` не хватает прав, `503` база временно недоступна. На `503` и обрыв связи интерфейс
не выкидывает на страницу входа, а показывает «Сервер не отвечает» и повторяет запрос каждые 3 с.

Видео-параметры камеры (ТЗ §29/§45): `GET /api/camera/video` (текущие + опции) и
`PATCH /api/camera/video` (resolution/FPS/bitrate через ONVIF SetVideoEncoderConfiguration
с полным resend конфигурации и перечитыванием-проверкой; без ONVIF — понятная ошибка).

WebSocket (`/ws`): realtime события `camera.*`, `motion.*`, `recording.*`, `storage.*`, `export.*` (ТЗ §41).

## 6. Frontend (Next.js)

Страницы (реализовано):

```
/setup            — мастер первого запуска: создание админа, настройка камеры (ТЗ §73.5)
/login            — авторизация (username + password)
/                 — главная: live HLS-плеер, статус камеры, последние события, WS-realtime
/archive          — шкала времени за день (записи + события), просмотр с любого момента, скорость,
                    скачивание фрагмента; ?at=<ISO> — открыть момент события
/events           — события движения за выбранный день с thumbnails, просмотр и скачивание
/admin            — 8 вкладок: камера, видео, запись, motion, хранилище, пользователи, система, логи
```

Ключевые файлы: `lib/api.ts` (fetch + редирект на 401), `lib/useAuth.ts` (guard + setup-check),
`lib/time.ts` (сутки в поясе браузера), `components/HlsPlayer.tsx` (hls.js, нативный HLS в Safari),
`components/Timeline.tsx` (шкала архива), `components/ZoneEditor.tsx` (зоны движения).

- Локализация: русские строки инлайн в страницах (locales/ — удалён как мёртвый код)
- Аутентификация: HttpOnly session cookie, срок 7 дней
- Responsive, mobile-first, touch-friendly
- Стиль: минимализм, крупные кнопки, без технических деталей для USER

## 7. Docker Compose

```yaml
services:
  nginx:     # порт 80, единственный опубликованный (HTTP в локалке, ТЗ §73.6)
  frontend:  # Next.js
  backend:   # C++ (Crow)
  postgres:  # не публикуется наружу
volumes:     # ./data/postgres, ./data/recordings, ./data/config
```

- `restart: unless-stopped` везде (автозапуск после reboot)
- nginx ищет `backend` и `frontend` через DNS Docker при работе, а не один раз при старте:
  после пересоздания контейнера с новым адресом перезапускать nginx не нужно
- Health checks для backend (`GET /health`) и postgres
- Секреты через `.env` / Docker secrets (не в Git)
- HTTPS (443) добавляется при привязке домена — post-MVP

## 8. Безопасность (чеклист)

Безопасность — приоритет с первых фаз, а не «допилим потом».

- [x] password hashing (argon2id: 64 МБ, 3 итерации)
- [x] HttpOnly + SameSite=Lax session cookies (флаг Secure — при включении HTTPS)
- [x] rate limit на логин: 5 неудач → блокировка 60 сек
- [x] RTSP credentials никогда не уходят во frontend (в БД — AES-256-GCM)
- [x] PostgreSQL не опубликован наружу (нет `ports:` в compose)
- [x] секреты не в Git (.env, data/ в .gitignore; ключ — Docker secret)
- [x] проверка роли на каждом защищённом endpoint (require_user / require_admin)
- [x] setup wizard закрывается после создания первого админа (нет дефолтных паролей)
- [x] nginx: server_tokens off, X-Content-Type-Options, X-Frame-Options, Referrer-Policy, CSP
  - ⚠️ `script-src` включает `'unsafe-inline'` — иначе не работает гидратация Next.js
    App Router (inline-скрипты). Для LAN-приложения приемлемо; при переходе на HTTPS
    стоит перейти на nonce-based CSP.
- [x] параметризованные SQL-запросы (exec_params) — защита от SQL injection
- [x] секреты не попадают в логи (RTSP URL никогда не логируется)
- [x] авторизация download endpoints (X-Accel-Redirect: backend проверяет, nginx отдаёт)
- [ ] HTTPS при публикации в Интернет (post-MVP)

## 9. Расширения за пределами MVP

Архитектура допускает (без изменения ядра): AI-детектор (отдельный контейнер), GPU acceleration (NVDEC/QSV), уведомления (Telegram/email), расписание записи, английский язык.

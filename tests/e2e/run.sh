#!/usr/bin/env bash
# Сквозной тест: поднимает настоящую систему (docker compose) с тестовой камерой
# и проходит путь пользователя, а потом аварии. Около 40 минут без учёта сборки.
#
# Запускать на чистой копии репозитория, где нет data/ и работающего HomeNVR:
#   git clone … /tmp/nvr && cd /tmp/nvr && bash tests/e2e/run.sh
# KEEP=1 — не останавливать систему после теста.
set -u
cd "$(dirname "$0")/../.."
if [ -e data ] || [ -e .env ]; then
  echo "Здесь уже есть data/ или .env. Тест перезаписывает данные, нужна чистая копия."
  exit 2
fi
if docker ps -a --format '{{.Names}}' | grep -q '^homenvr-'; then
  echo "На этой машине уже есть контейнеры homenvr-*. Тест их не трогает и не запускается."
  exit 2
fi

BASE=http://localhost
JAR=$(mktemp)
passed=0 failed=0
dc() { docker compose -f docker-compose.yml -f tests/e2e/docker-compose.test.yml "$@"; }
api() { curl -s -m 90 -b "$JAR" -c "$JAR" -H 'Content-Type: application/json' "$@"; }
code() { curl -s -m 30 -b "$JAR" -o /dev/null -w '%{http_code}' "$@"; }
sql() { docker exec homenvr-postgres psql -U homenvr homenvr -Atc "$1"; }
back() { docker exec homenvr-backend "$@"; }
check() { # check <описание> <команда…>
  local what="$1"; shift
  if "$@" >/dev/null 2>&1; then echo "PASS  $what"; passed=$((passed + 1))
  else echo "FAIL  $what"; failed=$((failed + 1)); fi
}
until_ok() { # until_ok <секунд> <команда…>
  local end=$((SECONDS + $1)); shift
  until "$@" >/dev/null 2>&1; do [ $SECONDS -lt $end ] || return 1; sleep 1; done
}
login() { api -X POST $BASE/api/auth/login -d '{"username":"admin","password":"password1"}' | grep -q '"ok":true'; }
status_is() { api $BASE/api/system/status | grep -q "\"$1\":\"$2\""; }
code_is() { [ "$(code "$BASE$1")" = "$2" ]; }
sql_is() { [ "$(sql "$1")" = "$2" ]; }
sql_ge() { [ "$(sql "$1")" -ge "$2" ]; }
body_has() { api "$BASE$1" | grep -q "$2"; }
segments() { sql "SELECT count(*) FROM recordings"; }
# "monotonically" — не битые данные, а округление меток самим ffmpeg при проверке
decodes() { [ -z "$(back ffmpeg -v error -i "$1" -f null - 2>&1 | grep -v 'monotonically\|repeated')" ]; }
# сколько кадров слиплось: шаг меньше четверти нормального (12-15 к/с)
stuck() { back ffprobe -v error -select_streams v -show_entries packet=dts_time -of csv=p=0 "$1" |
  tr -d , | awk 'NR > 1 && $1 - p < 0.016 { n++ } { p = $1 } END { print n + 0 }'; }
# эфир не просто отвечает, а идёт: за 12 секунд появился новый кусок
last_chunk() { api $BASE/stream/live/index.m3u8 | grep -v '^#' | tail -1; }
live_moves() { local a; a=$(last_chunk); sleep 12; [ -n "$a" ] && [ "$(last_chunk)" != "$a" ]; }
# насколько начало события расходится с тем, когда в самой записи что-то сдвинулось, с.
# Смотрим два последних: движение могло начаться раньше детектора или на стыке файлов
event_shift() {
  local file at
  sql "SELECT r.file_path, extract(epoch FROM e.started_at - r.started_at) FROM motion_events e JOIN recordings r
       ON r.started_at <= e.started_at AND coalesce(r.ended_at, now()) > e.started_at ORDER BY e.id DESC LIMIT 2" |
    while IFS='|' read -r file at; do
      docker exec homenvr-backend ffmpeg -hide_banner -nostdin -i "/data/recordings/$file" -an -vf freezedetect=n=0.001:d=0.5 \
        -f null - 2>&1 </dev/null | sed -n 's/.*freeze_end: \([0-9.]*\).*/\1/p' | awk -v at="$at" '{ print (at > $1 ? at - $1 : $1 - at) }'
    done | sort -g | head -1
}
# самый большой промежуток между кадрами в видео, записанных после $1, с. Файлы длиннее 20 с.
# Нечитаемый файл считается дырой
biggest_hole() {
  sql "SELECT file_path FROM recordings WHERE ended_at > '$1' AND duration > interval '20 s'" | while read -r file; do
    back ffprobe -v error -select_streams v -show_entries packet=dts_time -of csv=p=0 "/data/recordings/$file" </dev/null |
      tr -d , | awk 'NR > 1 && $1 - p > m { m = $1 - p } { p = $1 } END { print (NR > 200 ? m + 0 : 999) }'
  done | sort -g | tail -1
}
writes() { [ -n "$(back find /data/recordings/camera -name '*.mp4' -newermt '6 seconds ago')" ]; }
db_frozen() { [ "$(docker inspect -f '{{.State.Paused}}' homenvr-postgres)" = "$1" ]; }
next_of() { sed -n 's/.*"next":\([0-9]*\).*/\1/p'; }
finish() {
  if [ $failed -gt 0 ]; then
    echo "--- backend"; docker logs --tail 60 homenvr-backend 2>&1
    echo "--- nginx"; docker logs --tail 10 homenvr-nginx 2>&1
  fi
  [ "${KEEP:-}" = 1 ] || dc down -t 30 >/dev/null 2>&1
  rm -f "$JAR" "$JAR".*
}
trap finish EXIT

echo "=== запуск"
# надёжный пароль со всем, что ломает адреса и bash-скрипты
{ grep -v PASSWORD= .env.example; echo "POSTGRES_PASSWORD='p@s/w#r%d\$x&(1'"; } > .env
mkdir -p data/config && openssl rand -hex 32 > data/config/secret_key
dc up -d --build || exit 1
check "система поднялась" until_ok 180 code_is /health 200
until_ok 60 curl -sf $BASE/api/setup/status
until_ok 60 docker exec homenvr-test-camera ffprobe -v error -rtsp_transport tcp rtsp://127.0.0.1:8554/main

echo "=== мастер настройки: адрес, логин и пароль, потоки ищутся сами"
CAM='"ip":"onvif","onvif_port":8899,"username":"cam","password":"p@ss#1&x"'
check "неверный пароль камеры не выдаётся за молчание" grep -q '"rejected":true' \
  <(api -X POST $BASE/api/camera/test -d "{${CAM/p@ss/wrong}}")
check "проверка камеры до первого входа" grep -q '"streams_found":true' <(api -X POST $BASE/api/camera/test -d "{$CAM}")
check "камера найдена через ONVIF" grep -q '"camera_found":true' \
  <(api -X POST $BASE/api/setup -d "{\"username\":\"admin\",\"password\":\"password1\",\"camera\":{\"name\":\"Двор\",$CAM}}")
check "без входа статус закрыт" code_is /api/system/status 401
check "вход" login
check "камера подключена" until_ok 60 status_is camera connected
check "адреса потоков в базе зашифрованы" sql_is "SELECT count(*) FROM camera_profiles WHERE rtsp_url_encrypted LIKE '%rtsp%'" 0
api -X PATCH $BASE/api/admin/settings -d '{"segment_duration_sec":60,"motion_min_event_sec":2,"motion_cooldown_sec":5}' >/dev/null
check "запись идёт" until_ok 60 status_is recording running
check "ONVIF: варианты настроек только для H.264" grep -q '"fps_max":25' <(api $BASE/api/camera/video)
COUNT=$(segments)
check "битрейт вне диапазона камеры отклоняется" grep -q 'Битрейт вне диапазона' \
  <(api -X PATCH $BASE/api/camera/video -d '{"bitrate_kbps":9000}')
# страница присылает все поля, а прежний битрейт «без ограничения» в диапазон камеры не входит
check "камера применила не всё: сказано, что на ней теперь" grep -q 'Сейчас на ней 1280x720, 20 fps"' \
  <(api -X PATCH $BASE/api/camera/video -d '{"fps":25,"bitrate_kbps":2147483647}')
check "и поток открыт заново" until_ok 30 sql_ge "SELECT count(*) FROM recordings" $((COUNT + 1))
check "видео на камере меняется через ONVIF" grep -q '"ok":true' <(api -X PATCH $BASE/api/camera/video -d '{"fps":12,"bitrate_kbps":2048}')
check "есть закрытый сегмент" until_ok 150 sql_ge "SELECT count(*) FROM recordings WHERE ended_at IS NOT NULL AND duration > interval '50 s'" 1
FILE=$(sql "SELECT file_path FROM recordings WHERE ended_at IS NOT NULL ORDER BY duration DESC LIMIT 1")
check "в файле H.264 и AAC (звук камеры G.711)" test "$(back ffprobe -v error -show_entries stream=codec_name -of csv=p=0 "/data/recordings/$FILE" | tr '\n' ' ')" = "h264 aac "
COUNT=$(segments)
api -X PATCH $BASE/api/admin/settings -d '{"motion_sensitivity":0.55,"segment_duration_sec":60}' >/dev/null
sleep 3
check "настройка движения не прерывает запись" test "$(segments)" = "$COUNT"
COUNT=$(segments)
api -X PATCH $BASE/api/camera -d "{\"name\":\"Калитка\",$CAM}" >/dev/null
sleep 3
check "новое название камеры не прерывает запись" test "$(segments)" = "$COUNT"
check "событие движения с картинкой" until_ok 90 sql_ge "SELECT count(*) FROM motion_events WHERE thumbnail_path IS NOT NULL AND recording_id IS NOT NULL" 1

echo "=== долгий запрос не мешает остальным"
# камеры по этому адресу нет, проверка ждёт её секунд двадцать
api -X POST $BASE/api/camera/test -d '{"ip":"10.255.255.1","onvif_port":80,"username":"a","password":"b","rtsp_url":"rtsp://10.255.255.1/x"}' >/dev/null &
sleep 1
check "живое видео в это время не ждёт" bash -c "for i in \$(seq 30); do curl -sf -m 3 -b $JAR -o /dev/null $BASE/stream/live/index.m3u8 || exit 1; done"
wait $!

echo "=== обход всего API"
bash scripts/smoke_test.sh admin password1 | grep -E 'FAIL|ИТОГ'
check "smoke_test.sh" test "${PIPESTATUS[0]}" = 0
check "настройки без входа отправляют на страницу входа" test "$(curl -s -o /dev/null -w '%{http_code}' $BASE/api/admin/users)" = 401
# пробел в конце дописывает автоподстановка на телефоне
api -X POST $BASE/api/admin/users -d '{"username":"Ваня ","password":"password2","role":"USER"}' >/dev/null
guest() { curl -s -b "$JAR.guest" -c "$JAR.guest" -H 'Content-Type: application/json' "$@"; }
check "вход с пробелом после имени" grep -q '"ok":true' <(guest -X POST $BASE/api/auth/login -d '{"username":"Ваня ","password":"password2"}')
check "обычный пользователь: настройки закрыты" test "$(guest -o /dev/null -w '%{http_code}' $BASE/api/admin/users)" = 403
OTHER=$(sql "SELECT id FROM users WHERE username = 'Ваня'")
token() { awk '/homenvr_session/ { print $7 }' "$1"; }
python3 tests/e2e/ws_revoked.py "$(token "$JAR.guest")" "$(token "$JAR")" 30 >"$JAR.pages" 2>&1 &
PAGES=$!
until_ok 20 grep -q ready "$JAR.pages"
api -X PATCH $BASE/api/admin/users/$OTHER -d '{"password":"password3"}' >/dev/null
check "ему сменили пароль: прежний вход не действует" test "$(guest -o /dev/null -w '%{http_code}' $BASE/api/auth/me)" = 401
check "и открытая страница закрыта, а чужая нет" wait $PAGES
guest -X POST $BASE/api/auth/login -d '{"username":"Ваня","password":"password3"}' >/dev/null
api -X PATCH $BASE/api/admin/users/$OTHER -d '{"enabled":false}' >/dev/null
api -X PATCH $BASE/api/admin/users/$OTHER -d '{"enabled":true}' >/dev/null
check "отключили и включили: старый вход не оживает" test "$(guest -o /dev/null -w '%{http_code}' $BASE/api/auth/me)" = 401
# двое администраторов одновременно снимают права друг с друга
ADMIN_ROLE="(SELECT id FROM roles WHERE name = 'ADMIN')"
one_admin_left() {
  local i one two
  for i in 1 2 3 4 5; do
    sql "UPDATE users SET role_id = $ADMIN_ROLE" >/dev/null
    guest -X POST $BASE/api/auth/login -d '{"username":"Ваня","password":"password3"}' >/dev/null
    api -o /dev/null -w '%{http_code}' -X PATCH $BASE/api/admin/users/$OTHER -d '{"role":"USER"}' >"$JAR.one" &
    two=$(guest -o /dev/null -w '%{http_code}' -X PATCH $BASE/api/admin/users/1 -d '{"role":"USER"}')
    wait $!
    one=$(cat "$JAR.one")
    # второму отказ: он уже не администратор (403) или остался последним (409)
    case "$one $two" in "200 403" | "200 409" | "403 200" | "409 200") ;; *) return 1 ;; esac
    sql_is "SELECT count(*) FROM users WHERE role_id = $ADMIN_ROLE" 1 || return 1
  done
}
check "один администратор остаётся" one_admin_left
sql "UPDATE users SET role_id = $ADMIN_ROLE WHERE id = 1" >/dev/null
api -X DELETE $BASE/api/admin/users/$OTHER >/dev/null
api -X PATCH $BASE/api/admin/users/1 -d '{"password":"password1"}' >/dev/null
check "сменил пароль себе: вход остался" code_is /api/auth/me 200

echo "=== камера с H.265 и звуком AAC"
T0=$(date -u +%FT%TZ)
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://camera:8554/hevc","rtsp_sub_url":""}' >/dev/null
check "запись H.265 идёт" until_ok 60 sql_ge "SELECT count(*) FROM recordings WHERE codec='hevc' AND started_at < now() - interval '25 s'" 1
check "прямой эфир в fMP4 (иначе не играет Safari)" until_ok 60 body_has /stream/live/index.m3u8 EXT-X-MAP
T1=$(date -u -d '-20 sec' +%FT%TZ) T2=$(date -u -d '-5 sec' +%FT%TZ)
ID=$(api -X POST $BASE/api/export -d "{\"start\":\"$T1\",\"end\":\"$T2\"}" | tr -dc 0-9)
check "скачивание готово" until_ok 40 body_has "/api/export/$ID" READY
check "в файле hvc1 и звук" test "$(back ffprobe -v error -show_entries stream=codec_tag_string -of csv=p=0 "/data/exports/export_$ID.mp4" | tr '\n' ' ')" = "hvc1 mp4a "
URL=$(api -X POST $BASE/api/archive/session -d "{\"start\":\"$T1\",\"end\":\"$T2\"}" | sed 's/.*"url":"\([^"]*\)".*/\1/')
check "архив в fMP4" body_has "$URL" EXT-X-MAP
# период на стыке кодеков: просмотр обрывается на стыке, скачивание объясняет почему
T3=$(date -u -d "$T0 -20 sec" +%FT%TZ)
check "смена кодека: просмотр до стыка" grep -q '"next":' <(api -X POST $BASE/api/archive/session -d "{\"start\":\"$T3\",\"end\":\"$T2\"}")
R=$(api -X POST $BASE/api/export -d "{\"start\":\"$T3\",\"end\":\"$T2\"}")
ID=$(sed 's/.*"id":\([0-9]*\).*/\1/' <<<"$R")
check "смена кодека: первый файл до стыка" until_ok 40 body_has "/api/export/$ID" READY
check "смена кодека: дальше нужен второй файл" test -n "$(next_of <<<"$R")"

echo "=== камера сменила разрешение и звук, кодек прежний"
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://camera:8554/main","rtsp_sub_url":""}' >/dev/null
sleep 25
T0=$(date -u +%FT%TZ)
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://camera:8554/other","rtsp_sub_url":""}' >/dev/null
check "запись 960x540 идёт" until_ok 60 sql_ge "SELECT count(*) FROM recordings WHERE height=540 AND started_at < now() - interval '15 s'" 1
START=$(date -u -d "$T0 -10 sec" +%FT%TZ) END=$(date -u -d '-3 sec' +%FT%TZ)
for part in 1 2; do
  R=$(api -X POST $BASE/api/archive/session -d "{\"start\":\"$START\",\"end\":\"$END\"}")
  TOKEN=$(sed 's#.*/archive/\([0-9a-f]*\)/.*#\1#' <<<"$R")
  check "просмотр, кусок $part без битого звука" decodes "/data/hls/$TOKEN/index.m3u8"
  R=$(api -X POST $BASE/api/export -d "{\"start\":\"$START\",\"end\":\"$END\"}")
  ID=$(sed 's/.*"id":\([0-9]*\).*/\1/' <<<"$R")
  until_ok 40 body_has "/api/export/$ID" READY
  check "скачивание, файл $part без битого звука" decodes "/data/exports/export_$ID.mp4"
  NEXT=$(next_of <<<"$R")
  [ $part = 1 ] && START=$(date -u -d "@${NEXT%???}.${NEXT: -3}" +%FT%T.%3NZ)
done
check "после стыка период закончился" test -z "$NEXT"
check "кадры не слипаются после уточнения времени камерой" test "$(stuck "/data/exports/export_$ID.mp4")" = 0

echo "=== второй поток не работает, основной живой"
EVENTS=$(sql "SELECT count(*) FROM motion_events")
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://camera:8554/main","rtsp_sub_url":"rtsp://camera:8554/nosuch"}' >/dev/null
check "прямой эфир идёт с основного" until_ok 90 code_is /stream/live/index.m3u8 200
check "проверка камеры говорит о втором потоке" grep -q '"rtsp_sub":{"ok":false}' <(api -X POST $BASE/api/camera/test -d '{}')
check "движение ищется в основном" until_ok 150 sql_ge "SELECT count(*) FROM motion_events" $((EVENTS + 1))

echo "=== камера с кодеком, который браузер не играет"
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://camera:8554/old","rtsp_sub_url":""}' >/dev/null
check "причина видна вместо чёрного экрана" until_ok 60 body_has /api/camera '"unplayable_codec":"MPEG-4"'
check "проверка камеры тоже предупреждает" grep -q '"unplayable_codec"' <(api -X POST $BASE/api/camera/test -d '{}')
check "запись при этом идёт" until_ok 60 sql_ge "SELECT count(*) FROM recordings WHERE codec='mpeg4'" 1
api -X POST $BASE/api/camera/autodetect -d '{}' >/dev/null
check "предупреждение снято" until_ok 60 bash -c "! curl -s -b $JAR $BASE/api/camera | grep -q unplayable"
check "возврат на H.264" until_ok 60 sql_is "SELECT codec FROM recordings ORDER BY id DESC LIMIT 1" h264
sleep 5

echo "=== у камеры зависло видео, а звук идёт"
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://camera:8554/stall","rtsp_sub_url":""}' >/dev/null
check "запись началась" until_ok 60 sql_ge "SELECT count(*) FROM recordings WHERE height=360 AND width=640" 1
check "эфир начался" until_ok 60 code_is /stream/live/index.m3u8 200
check "запись заметила пропажу кадров" until_ok 120 status_is recording error
check "эфир не показывает застывшие секунды" until_ok 120 code_is /stream/live/index.m3u8 404
api -X POST $BASE/api/camera/autodetect -d '{}' >/dev/null
check "обычная камера снова пишется" until_ok 60 status_is recording running

echo "=== у камеры выключают и включают микрофон"
mic_live() { # mic_live <1|0>: есть ли звук в последнем куске эфира
  local n=$(back sh -c 'ffprobe -v error -count_packets -select_streams a -show_entries stream=nb_read_packets -of csv=p=0 "$(ls -t /data/live/*.ts | head -1)"' | grep -cE '^[1-9]')
  [ "$([ "$n" -gt 0 ] && echo 1 || echo 0)" = "$1" ] && code_is /stream/live/index.m3u8 200
}
T0=$(date -u +%FT%TZ)
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://fussy:8554/main","rtsp_sub_url":""}' >/dev/null
sleep 5
check "микрофон выключен: эфир есть" until_ok 40 mic_live 0
sleep 5
docker exec homenvr-test-fussy rm /tmp/mute
check "микрофон включили: звук в эфире появился сам" until_ok 100 mic_live 1
docker exec homenvr-test-fussy touch /tmp/mute
check "выключили на ходу: эфир продолжается без звука" until_ok 40 mic_live 0
api -X POST $BASE/api/camera/autodetect -d '{}' >/dev/null
sleep 5
# дыра в звуке длиннее десятой секунды: на ней браузер останавливает и видео
holes() { for f in $(sql "SELECT file_path FROM recordings WHERE ended_at IS NOT NULL AND started_at > '$T0' AND ended_at - started_at > interval '5 s'"); do
  back ffprobe -v error -select_streams a -show_entries packet=pts_time -of csv=p=0 "/data/recordings/$f" |
    tr -d , | awk 'NR > 1 && $1 - p > 0.1 { print "дыра", p } { p = $1 } END { if (NR < 100) print "звука нет" }'
done; }
check "в архиве звук без дыр, вместо пауз тишина" test -z "$(holes)"
check "и файлы за это время есть" sql_ge "SELECT count(*) FROM recordings WHERE ended_at IS NOT NULL AND started_at > '$T0'" 2
check "обычная камера снова пишется" until_ok 60 status_is recording running

echo "=== камера пускает мало подключений"
for limit in all 2 one 1; do
  PORT=856$limit WHAT="подключений $limit"
  [ $limit = all ] && PORT=8554 WHAT="подключений сколько угодно"
  [ $limit = one ] && PORT=8571 WHAT="новое подключение выбивает прежнее"
  EVENTS=$(sql "SELECT count(*) FROM motion_events")
  T0=$(date -u +%FT%TZ)
  api -X PATCH $BASE/api/camera -d "{\"rtsp_url\":\"rtsp://fussy:$PORT/main\",\"rtsp_sub_url\":\"\"}" >/dev/null
  sleep 5
  check "$WHAT: запись идёт" until_ok 120 sql_ge "SELECT count(*) FROM recordings WHERE started_at > '$T0' AND started_at < now() - interval '20 s' AND ended_at IS NULL" 1
  check "$WHAT: эфир идёт" until_ok 60 code_is /stream/live/index.m3u8 200
  check "$WHAT: движение ищется" until_ok 180 sql_ge "SELECT count(*) FROM motion_events WHERE recording_id IS NOT NULL AND thumbnail_path IS NOT NULL" $((EVENTS + 2))
  SHIFT=$(event_shift)
  check "$WHAT: время события верное (расходится на ${SHIFT:-?} с)" awk "BEGIN { exit !(${SHIFT:-99} < 1.5) }"
  check "$WHAT: всё идёт одновременно" bash -c "for i in \$(seq 10); do sleep 2; curl -sf -b $JAR -o /dev/null $BASE/stream/live/index.m3u8 && curl -s -b $JAR $BASE/api/system/status | grep -q '\"recording\":\"running\"' || exit 1; done"
  check "$WHAT: эфир не стоит на месте" live_moves
  T1=$(date -u +%FT%TZ)
  check "$WHAT: проверка камеры не пугает" grep -q '"rtsp":{[^}]*"ok":true' <(api -X POST $BASE/api/camera/test -d '{}')
  sleep 8
  check "$WHAT: и не рвёт запись" sql_is "SELECT count(*) FROM (SELECT started_at, started_at - lag(ended_at) OVER (ORDER BY id) AS gap FROM recordings) x WHERE started_at > '$T1' AND gap > interval '1 s'" 0
  check "$WHAT: после неё запись идёт" status_is recording running
done
check "неверный новый пароль такая проверка не хвалит" grep -q '"rtsp":{[^}]*"ok":false' <(api -X POST $BASE/api/camera/test -d '{"password":"не тот"}')
# место у камеры одно, и занять его первой должна запись
T0=$(date -u +%FT%TZ)
for kind in backend test-camera; do
  docker restart -t 30 homenvr-$kind >/dev/null
  T1=$(date -u +%FT%TZ)
  check "перезапуск $kind: запись вернулась" until_ok 60 sql_ge "SELECT count(*) FROM recordings WHERE started_at > '$T1'" 1
  sleep 15
done
GAP=$(sql "SELECT coalesce(max(extract(epoch FROM gap)), 0)::int FROM (SELECT lead(started_at) OVER (ORDER BY started_at) - ended_at AS gap, ended_at FROM recordings) x WHERE ended_at > '$T0'")
check "после перезапусков запись подключается первой (пропало $GAP с)" test "$GAP" -le 8
# движение, найденное в эфире, видно позже: начало события всё равно должно попасть в запись
api -X PATCH $BASE/api/admin/settings -d '{"recording_mode":"motion","pre_buffer_sec":1,"motion_cooldown_sec":2}' >/dev/null
for limit in 1 2; do
  api -X PATCH $BASE/api/camera -d "{\"rtsp_url\":\"rtsp://fussy:856$limit/main\",\"rtsp_sub_url\":\"\"}" >/dev/null
  sleep 60
  FRESH="motion_events e WHERE e.ended_at IS NOT NULL AND e.started_at > '$(date -u +%FT%TZ)'"
  check "по движению, подключений $limit: события есть" until_ok 180 sql_ge "SELECT count(*) FROM $FRESH" 3
  check "по движению, подключений $limit: они в записи с начала" sql_is "SELECT count(*) FROM $FRESH AND NOT EXISTS (SELECT 1 FROM recordings r WHERE r.started_at <= e.started_at AND coalesce(r.ended_at, now()) > e.started_at)" 0
done
api -X PATCH $BASE/api/admin/settings -d '{"recording_mode":"continuous","pre_buffer_sec":10,"motion_cooldown_sec":5}' >/dev/null
api -X POST $BASE/api/camera/autodetect -d '{}' >/dev/null
check "обычная камера снова пишется" until_ok 60 status_is recording running

echo "=== неверный пароль камеры"
SINCE=$(date -u +%FT%TZ)
api -X PATCH $BASE/api/camera -d '{"password":"не тот"}' >/dev/null
check "причина видна в интерфейсе" until_ok 40 body_has /api/camera '"rejected":true'
check "проверка камеры называет причину" grep -q '"rejected":true' <(api -X POST $BASE/api/camera/test -d '{}')
sleep 40
# камеры блокируют адрес после нескольких неудач, раньше их набиралось больше двадцати в минуту
TRIES=$(docker logs --since "$SINCE" homenvr-backend 2>&1 | grep -cE 'cannot open|rtsp probe:')
check "к камере не ломимся ($TRIES попыток)" test "$TRIES" -le 9
api -X PATCH $BASE/api/camera -d '{"password":"p@ss#1&x"}' >/dev/null
check "с верным паролем запись сразу вернулась" until_ok 30 status_is recording running
check "предупреждение о пароле снято" body_has /api/camera '"rejected":false'

echo "=== сменился ключ шифрования"
docker stop -t 30 homenvr-backend >/dev/null
openssl rand -hex 32 > data/config/secret_key
docker start homenvr-backend >/dev/null
check "причина видна в интерфейсе" until_ok 60 body_has /api/camera '"key_changed":true'
check "проверка камеры с новым паролем работает" grep -q '"streams_found":true' <(api -X POST $BASE/api/camera/test -d "{$CAM}")
check "пароль и поиск потоков всё возвращают" grep -q '"ok":true' <(api -X POST $BASE/api/camera/autodetect -d "{$CAM}")
check "запись снова идёт" until_ok 60 status_is recording running
check "предупреждение о ключе снято" body_has /api/camera '"key_changed":false'

echo "=== у камеры сменился IP"
api -X PATCH $BASE/api/camera -d '{"ip":"fussy","rtsp_url":"rtsp://fussy:8554/main","rtsp_sub_url":""}' >/dev/null
check "камера на прежнем адресе" until_ok 60 status_is recording running
# по ONVIF потоки там находятся, но сохранится прежний путь, а его по этому адресу нет
check "проверка не хвалит адрес, который не заработает" grep -q '"rtsp":{[^}]*"ok":false' <(api -X POST $BASE/api/camera/test -d '{"ip":"onvif"}')
check "а рабочий хвалит" grep -q '"rtsp":{[^}]*"ok":true' <(api -X POST $BASE/api/camera/test -d '{"ip":"camera"}')
api -X PATCH $BASE/api/camera -d '{"ip":"camera"}' >/dev/null
docker stop -t 2 homenvr-test-fussy >/dev/null
T1=$(date -u +%FT%TZ)
check "поток ищется на новом адресе, а не на старом" until_ok 60 sql_ge "SELECT count(*) FROM recordings WHERE started_at > '$T1'" 1
docker start homenvr-test-fussy >/dev/null
api -X POST $BASE/api/camera/autodetect -d "{$CAM}" >/dev/null
sleep 5 # запись и камера ещё переподключаются
check "автопоиск всё возвращает" until_ok 60 status_is recording running
check "камера снова на связи" until_ok 60 status_is camera connected
docker pause homenvr-test-onvif >/dev/null
LATE=$(mktemp)
curl -s -m 60 -b "$JAR" $BASE/api/camera/autodetect -d "{$CAM}" > "$LATE" &
SEARCH=$!
sleep 1
api -X PATCH $BASE/api/camera -d '{"name":"Двор"}' >/dev/null
docker unpause homenvr-test-onvif >/dev/null
wait $SEARCH
check "поиск закончился позже чужих правок и их не затёр" grep -q 'изменили с другого устройства' "$LATE"
rm -f "$LATE"
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"","rtsp_sub_url":""}' >/dev/null
check "потока нет: «Сохранить» ищет его само" grep -q '"camera_found":true' <(api -X PATCH $BASE/api/camera -d "{$CAM}")
sleep 5 # запись и камера ещё переподключаются
check "и запись идёт" until_ok 60 status_is recording running
check "камера и правда на связи" until_ok 60 status_is camera connected

echo "=== рестарт PostgreSQL"
RESTARTS=$(docker inspect -f '{{.State.StartedAt}}' homenvr-backend)
DB_DOWN=$(date -u +%FT%TZ)
docker stop -t 5 homenvr-postgres >/dev/null
check "без базы ответ 503, а не «войдите заново»" until_ok 20 code_is /api/auth/me 503
sleep 32 # состояние камеры проверяется раз в 30 с
docker start homenvr-postgres >/dev/null
check "после возврата базы сессия жива" until_ok 40 code_is /api/auth/me 200
check "backend при этом не перезапускался" test "$RESTARTS" = "$(docker inspect -f '{{.State.StartedAt}}' homenvr-backend)"
check "запись не прервалась" status_is recording running
check "для страницы камера всё это время на связи" bash -c "! docker logs --since $DB_DOWN homenvr-backend 2>&1 | grep -q 'connected -> disconnected'"

echo "=== база замолчала, не разрывая соединений"
DB_DOWN=$(date -u +%FT%TZ)
docker stop -t 5 homenvr-autoheal >/dev/null # иначе он перезапустил бы базу раньше, чем backend это заметит
docker pause homenvr-postgres >/dev/null
check "сайт не виснет вместе с ней" until_ok 25 code_is /api/auth/me 503
sleep 50 # за это время запись переходит на новый файл
check "база всё это время молчала" db_frozen true
docker start homenvr-autoheal >/dev/null
check "autoheal сам перезапустил зависшую базу" until_ok 100 db_frozen false
check "база ожила: сессия жива" until_ok 60 code_is /api/auth/me 200
check "видео за это время записано" until_ok 100 sql_ge \
  "SELECT count(*) FROM recordings WHERE started_at > '$DB_DOWN' AND ended_at IS NOT NULL" 1
check "между файлами пропусков нет" sql_is "SELECT count(*) FROM (SELECT started_at, started_at - lag(ended_at) OVER
  (ORDER BY started_at) AS gap FROM recordings) s WHERE started_at > '$DB_DOWN' AND gap > interval '2 s'" 0
HOLE=$(biggest_hole "$DB_DOWN")
check "и внутри файлов тоже (самый большой промежуток $HOLE с)" awk "BEGIN { exit !(\"$HOLE\" != \"\" && $HOLE + 0 < 1) }"
docker stop -t 5 homenvr-postgres >/dev/null
T1=$(date -u +%FT%TZ)
docker restart -t 1 homenvr-test-camera >/dev/null
sleep 10
check "камера пропала, пока базы нет: запись возвращается, не дожидаясь базы" until_ok 40 writes
docker start homenvr-postgres >/dev/null
check "база вернулась: видео появилось в архиве" until_ok 60 sql_ge \
  "SELECT count(*) FROM recordings WHERE started_at > '$T1'" 1
check "сессия жива" until_ok 40 code_is /api/auth/me 200
check "backend не перезапускался" test "$RESTARTS" = "$(docker inspect -f '{{.State.StartedAt}}' homenvr-backend)"

echo "=== настройки сохранились, а backend об этом не узнал"
# так выходит, если связь с базой пропала на самом сохранении
sql "UPDATE camera SET enabled = false" >/dev/null
check "выключенная камера больше не пишется" until_ok 20 status_is recording stopped
sql "UPDATE camera SET enabled = true" >/dev/null
check "включили: запись идёт" until_ok 40 status_is recording running
# а здесь сохранилось, но прочитать новое уже не вышло: «Сохранено» значило бы, что камера выключена
sql "CREATE FUNCTION hide() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN ALTER TABLE camera_profiles RENAME TO hidden; RETURN NULL; END';
     CREATE TRIGGER hide AFTER UPDATE ON camera EXECUTE FUNCTION hide()" >/dev/null
SAVED=$(api -X PATCH $BASE/api/camera -d '{"enabled":false}')
check "не «Сохранено», если выключить камеру не вышло" bash -c "! grep -q '\"ok\":true' <<<'$SAVED'"
sql "DROP FUNCTION hide CASCADE" >/dev/null
sql "ALTER TABLE IF EXISTS hidden RENAME TO camera_profiles" >/dev/null 2>&1
check "и в базе она осталась включённой" sql_is "SELECT enabled FROM camera" t
check "запись идёт" until_ok 40 status_is recording running
COUNT=$(segments)
sleep 12
check "без изменений запись не прерывается" test "$(segments)" -le $((COUNT + 1))

echo "=== обрыв камеры"
docker stop -t 2 homenvr-test-camera >/dev/null
check "пропажа замечена" until_ok 60 status_is camera reconnecting
docker start homenvr-test-camera >/dev/null
check "запись возобновилась сама" until_ok 90 status_is recording running
check "в архиве нет видео, которого не было" sql_is \
  "SELECT count(*) FROM recordings a JOIN recordings b ON (b.started_at, b.id) > (a.started_at, a.id)
     AND b.started_at < a.ended_at - interval '1 s'" 0

echo "=== отключение питания (SIGKILL) и новый адрес контейнера"
sleep 15
docker kill homenvr-backend >/dev/null
check "nginx без backend'а исправен, и autoheal его не тронет" docker exec homenvr-nginx sh -c \
  "$(docker inspect -f '{{index .Config.Healthcheck.Test 1}}' homenvr-nginx)"
NET=$(docker inspect -f '{{range $k, $v := .NetworkSettings.Networks}}{{$k}}{{end}}' homenvr-nginx)
docker run -d --rm --name homenvr-test-squatter --network "$NET" alpine sleep 600 >/dev/null # занимает прежний адрес
docker start homenvr-backend >/dev/null
check "nginx нашёл backend по новому адресу" until_ok 60 code_is /health 200
docker rm -f homenvr-test-squatter >/dev/null
login
check "оборванные записи закрыты" until_ok 30 sql_is "SELECT count(*) FROM recordings WHERE ended_at IS NULL AND started_at < now() - interval '70 s'" 0
FILE=$(sql "SELECT file_path FROM recordings WHERE ended_at IS NOT NULL ORDER BY id DESC LIMIT 1")
check "оборванный файл читается" back ffmpeg -v error -xerror -i "/data/recordings/$FILE" -f null -
check "живое видео вернулось" until_ok 60 code_is /stream/live/index.m3u8 200

echo "=== бэкап и восстановление"
check "сбой или Ctrl+C посреди восстановления ничего не ломает" python3 tests/e2e/restore_breaks.py
check "backup.sh" ./scripts/backup.sh
BACKUP=$(docker run --rm -v "$PWD/data/backups:/b" alpine sh -c 'ls -t /b | head -1')
BEFORE=$(sql "SELECT count(*) FROM recordings")
check "после бэкапа записано ещё" until_ok 150 sql_ge "SELECT count(*) FROM recordings WHERE ended_at IS NOT NULL" $((BEFORE + 1))
api -X POST $BASE/api/admin/users -d '{"username":"later","password":"password2","role":"USER"}' >/dev/null
back find /data/recordings -name '*.mp4' -mmin +0.3 -exec touch -d '-20 min' {} +
# видео, которого в бэкапе нет: оно обязано уцелеть и вернуться со своей длительностью
FRESH=$(sql "SELECT file_path FROM recordings WHERE ended_at IS NOT NULL ORDER BY id DESC LIMIT 1")
FRESH_SEC=$(sql "SELECT round(extract(epoch FROM duration)) FROM recordings WHERE file_path='$FRESH'")
back touch -d '-20 min' "/data/recordings/$FRESH"
tar -czf data/bad.tar.gz README.md
check "чужой файл вместо бэкапа отклонён" bash -c "! (echo yes | ./scripts/restore.sh data/bad.tar.gz)"
check "и система при этом работает" code_is /health 200
# бэкап с другой базой: восстановиться он не сможет, но и сломать ничего не должен
rm -rf data/other && mkdir -p data/other && tar -xzf data/backups/$BACKUP -C data/other
sed -i 's/^POSTGRES_DB=.*/POSTGRES_DB=other/' data/other/env
tar -czf data/other.tar.gz -C data/other . && rm -rf data/other
cp .env data/env.before
check "неудачное восстановление об этом говорит" bash -c "! (echo yes | ./scripts/restore.sh data/other.tar.gz)"
check "прежние настройки на месте" cmp .env data/env.before
check "система после него работает" until_ok 90 code_is /api/auth/me 200
AGED=$(back find /data/recordings -name '*.mp4' -mmin +10 | wc -l)
check "restore.sh" bash -c "echo yes | ./scripts/restore.sh data/backups/$BACKUP"
check "система поднялась после восстановления" until_ok 90 code_is /health 200
check "вход со старым паролем" login
check "пользователь, созданный после бэкапа, пропал" sql_is "SELECT count(*) FROM users WHERE username='later'" 0
check "видео, записанное после бэкапа, вернулось в архив" until_ok 90 sql_ge "SELECT count(*) FROM recordings WHERE ended_at IS NOT NULL" "$AGED"
check "ролик после бэкапа цел ($FRESH_SEC с)" sql_is "SELECT count(*) FROM recordings WHERE file_path='$FRESH' AND abs(extract(epoch FROM duration) - $FRESH_SEC) < 3" 1
check "файлы на месте" test "$(back find /data/recordings -name '*.mp4' -mmin +10 | wc -l)" = "$AGED"
check "время возвращённых записей верное" sql_is "SELECT count(*) FROM recordings WHERE started_at < now() - interval '40 min'" 0

echo "=== запись по движению"
sql "UPDATE system_settings SET value = '\"motion\"' WHERE key = 'recording_mode'" >/dev/null
check "в тишине ждёт" until_ok 60 status_is recording armed
check "на движение включается" until_ok 60 status_is recording running
check "и выключается" until_ok 60 status_is recording armed

echo "=== камера с H.264+: опорный кадр раз в 20 секунд"
T0=$(date -u +%FT%TZ)
api -X PATCH $BASE/api/admin/settings -d '{"motion_cooldown_sec":2}' >/dev/null
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://camera:8554/smart","rtsp_sub_url":""}' >/dev/null
SMART="recordings WHERE started_at > '$T0' AND height = 720"
check "запись по движению идёт" until_ok 90 sql_ge "SELECT count(*) FROM $SMART" 1
sleep 70
check "движение между опорными кадрами не теряется" sql_is "SELECT count(*) FROM (SELECT started_at - lag(ended_at) OVER (ORDER BY id) AS gap FROM $SMART) x WHERE gap > interval '1 s'" 0
api -X PATCH $BASE/api/admin/settings -d '{"recording_mode":"continuous","motion_cooldown_sec":5}' >/dev/null
T0=$(date -u +%FT%TZ)
SMART="recordings WHERE started_at > '$T0' AND height = 720"
until_ok 120 sql_ge "SELECT coalesce(max(extract(epoch FROM now() - started_at)), 0)::int FROM $SMART" 34
AT="SELECT to_char((started_at + interval '%s s') AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.MS\"Z\"') FROM $SMART ORDER BY id LIMIT 1"
R=$(api -X POST $BASE/api/archive/session -d "{\"start\":\"$(sql "${AT/\%s/13}")\",\"end\":\"$(sql "${AT/\%s/18}")\"}")
URL=$(sed 's/.*"url":"\([^"]*\)".*/\1/' <<<"$R")
until_ok 30 body_has "$URL" ENDLIST
SAID=$(grep -o '"duration":[0-9.]*' <<<"$R" | awk -F: '{ printf "%.1f", $2 }')
SHOWN=$(api "$BASE$URL" | sed -n 's/^#EXTINF:\([0-9.]*\).*/\1/p' | awk '{ s += $1 } END { print s }')
check "время в архиве верное: обещано $SAID с, в видео $SHOWN с" awk "BEGIN { d = $SAID - $SHOWN; exit !($SHOWN > 10 && d < 1 && d > -1) }"
# питание пропало посреди группы кадров
until_ok 40 sql_is "SELECT count(*) FROM $SMART AND ended_at IS NULL AND extract(epoch FROM now() - started_at)::int % 20 BETWEEN 12 AND 16" 1
ID=$(sql "SELECT max(id) FROM $SMART")
KILLED=$(date -u +%FT%TZ)
docker kill homenvr-backend >/dev/null
# второй файл: часы сервера отставали на 5 часов, и поправили их уже посреди записи
LATE=$(sql "INSERT INTO recordings (camera_id, started_at, file_path, codec) SELECT 1, started_at - interval '5 hours', file_path || '.late', 'h264' FROM recordings WHERE id = $ID RETURNING id" | head -1)
docker run --rm -v "$PWD/data/recordings:/r" alpine cp "/r/$(sql "SELECT file_path FROM recordings WHERE id = $ID")" "/r/$(sql "SELECT file_path FROM recordings WHERE id = $LATE")"
docker start homenvr-backend >/dev/null
until_ok 60 sql_is "SELECT count(*) FROM recordings WHERE id = $ID AND ended_at IS NOT NULL" 1
check "лишних часов в архиве нет" sql_is "SELECT count(*) FROM recordings WHERE id = $LATE AND duration BETWEEN interval '5 s' AND interval '5 min'" 1
sql "DELETE FROM recordings WHERE id = $LATE" >/dev/null
check "при отключении питания теряется не больше 4 секунд" sql_is "SELECT count(*) FROM recordings WHERE id = $ID AND ended_at > '$KILLED'::timestamptz - interval '4 s'" 1
login
api -X POST $BASE/api/camera/autodetect -d '{}' >/dev/null
api -X PATCH $BASE/api/admin/settings -d '{"recording_mode":"motion"}' >/dev/null
check "обычная камера снова на месте" until_ok 60 status_is camera connected

echo "=== после перезагрузки не подключился диск с архивом"
on_disk() { docker run --rm -v "$PWD/data:/d" alpine sh -c "$1"; }
docker stop -t 30 homenvr-backend >/dev/null
on_disk 'mv /d/recordings/camera /d/away'
# сервер перезагрузился быстрее, чем за минуту: имена новых файлов совпали бы с прежними
sql "INSERT INTO recordings (camera_id, started_at, ended_at, duration, file_path, file_size, codec)
     SELECT 1, now() - interval '50 min', now() - interval '49 min', interval '1 min',
            to_char(now() AT TIME ZONE 'UTC' + n * interval '1 min', '\"camera/\"YYYY/MM/DD/HH24/HH24MI\".mp4\"'), 1, 'h264'
     FROM generate_series(0, 2) n" >/dev/null
ARCHIVED=$(segments)
sql "UPDATE system_settings SET value='0.01' WHERE key='max_storage_usage'" >/dev/null
STARTED=$(date -u +%FT%TZ)
docker start homenvr-backend >/dev/null
check "интерфейс предупреждает" until_ok 60 body_has /api/storage '"archive_missing":true'
check "место кончилось и там" until_ok 60 bash -c "docker logs --since $STARTED homenvr-backend 2>&1 | grep -q 'storage limit reached'"
check "новое видео пишется" until_ok 60 sql_ge "SELECT count(*) FROM recordings WHERE started_at >= '$STARTED'" 1
sleep 5
check "записи прежнего архива целы" sql_ge "SELECT count(*) FROM recordings WHERE started_at < '$STARTED'" "$ARCHIVED"
# после первого запуска на диске уже есть новые видео, но прежних по-прежнему нет
until_ok 90 sql_ge "SELECT count(*) FROM recordings WHERE started_at >= '$STARTED' AND ended_at IS NOT NULL" 1
docker restart -t 30 homenvr-backend >/dev/null
check "и после ещё одного перезапуска предупреждает" until_ok 60 body_has /api/storage '"archive_missing":true'
sleep 5
check "и архив не трогает" sql_ge "SELECT count(*) FROM recordings WHERE started_at < '$STARTED'" "$ARCHIVED"
sql "UPDATE system_settings SET value='0.9' WHERE key='max_storage_usage'; DELETE FROM recordings WHERE file_size = 1" >/dev/null
docker stop -t 30 homenvr-backend >/dev/null
on_disk 'mkdir -p /d/recordings/camera && cp -a /d/away/. /d/recordings/camera/ && rm -rf /d/away'
docker start homenvr-backend >/dev/null
check "диск вернулся: предупреждения нет" until_ok 60 body_has /api/storage '"archive_missing":false'
check "и прежнее видео открывается" back ffmpeg -v error -i "/data/recordings/$FRESH" -f null -

echo "=== на диске кончилось место"
OLD=$(date -u +%FT%TZ)
# каталог вместо файла: удалить его нельзя, как и файл на диске, ушедшем в «только чтение»
back sh -c 'mkdir -p /data/recordings/camera/stuck.mp4/x'
sql "INSERT INTO recordings (camera_id, started_at, ended_at, duration, file_path, file_size, codec)
     VALUES (1, now() - interval '3 hours', now() - interval '2 hours', interval '1 hour', 'camera/stuck.mp4', 1, 'h264')" >/dev/null
sql "UPDATE system_settings SET value='0.01' WHERE key='max_storage_usage'" >/dev/null
check "старые записи удалены" until_ok 90 sql_is "SELECT count(*) FROM recordings WHERE ended_at < '$OLD' AND file_path <> 'camera/stuck.mp4'" 0
check "файл не удалился: запись о нём цела" sql_is "SELECT count(*) FROM recordings WHERE file_path='camera/stuck.mp4'" 1
# записей столько, что очистка занята ими надолго
sql "INSERT INTO recordings (camera_id, started_at, ended_at, duration, file_path, file_size, codec)
     SELECT 1, now() - interval '9 days' + n * interval '1 s', now() - interval '9 days' + n * interval '1 s', interval '1 s',
            'camera/old/' || n || '.mp4', 1, 'h264' FROM generate_series(1, 5000) n" >/dev/null
OLD_ROWS="SELECT count(*) FROM recordings WHERE file_path LIKE 'camera/old/%'"
until_ok 30 sql_is "SELECT ($OLD_ROWS) < 5000" t
api -X PATCH $BASE/api/admin/settings -d '{"overwrite_enabled":false}' >/dev/null
LEFT=$(sql "$OLD_ROWS")
sleep 12
check "перезапись запретили посреди очистки: дальше не стирается" sql_is "SELECT ($OLD_ROWS) > 0 AND ($OLD_ROWS) >= $LEFT - 1" t
sql "UPDATE system_settings SET value='0.9' WHERE key='max_storage_usage'; DELETE FROM recordings WHERE file_path LIKE 'camera/old/%';
     UPDATE system_settings SET value='true' WHERE key='overwrite_enabled'" >/dev/null
check "неверная настройка объяснена словами" grep -q 'от 50 до 95' \
  <(api -X PATCH $BASE/api/admin/settings -d '{"max_storage_usage":0.1}')
api -X PATCH $BASE/api/admin/settings -d '{"recording_mode":"continuous"}' >/dev/null
# камера с одним подключением: эфир и движение живут на пакетах рекордера
api -X PATCH $BASE/api/camera -d '{"rtsp_url":"rtsp://fussy:8561/main","rtsp_sub_url":""}' >/dev/null
sleep 5
until_ok 120 code_is /stream/live/index.m3u8 200
# оставляем на диске 200 МБ и старую копию для просмотра на 500 МБ
sql "UPDATE system_settings SET value='false' WHERE key='overwrite_enabled'" >/dev/null
watch_last() { code -X POST -H 'Content-Type: application/json' $BASE/api/archive/session \
  -d "{\"start\":\"$(date -u -d '-15 sec' +%FT%TZ)\",\"end\":\"$(date -u -d '-5 sec' +%FT%TZ)\"}"; }
until_ok 60 sql_ge "SELECT extract(epoch FROM now() - started_at)::int FROM recordings WHERE ended_at IS NULL" 20
on_disk 'mkdir -p /d/hls/old && fallocate -l 500M /d/hls/old/x && touch -d "$(date -d @$(($(date +%s) - 3600)) +"%F %T")" /d/hls/old
  fallocate -l $(($(df -k /d | awk "END { print \$4 }") - 204800))K /d/fill'
check "мало места: старая копия убрана, архив открылся" test "$(watch_last)" = 200
check "старой копии нет" bash -c '! docker exec homenvr-backend test -e /data/hls/old'
on_disk 'fallocate -l 500M /d/fill2'
check "места нет совсем: просмотр отказан, база цела" test "$(watch_last)" = 503
# иначе она доела бы диск до нуля, и база бы больше не поднялась
check "запись остановлена, и об этом сказано" until_ok 20 body_has /api/storage '"disk_full":true'
sleep 15
check "а эфир на единственном подключении при этом идёт" live_moves
check "для базы держится запас" back test -s /data/thumbnails/.reserve
check "запас не раздаётся как картинка" code_is /api/thumbnails/.reserve 404
on_disk 'fallocate -l $(($(df -k /d | awk "END { print \$4 }") - 20480))K /d/fill3'
check "диск забит до конца: запас отдан базе" until_ok 20 bash -c '! docker exec homenvr-backend test -e /data/thumbnails/.reserve'
check "войти и поменять настройки можно" until_ok 20 grep -q '"ok":true' <(api -X PATCH $BASE/api/admin/settings -d '{"overwrite_enabled":false}')
on_disk 'rm -f /d/fill /d/fill2 /d/fill3'
check "место появилось: запись пошла сама" until_ok 60 status_is recording running
sql "UPDATE system_settings SET value='true' WHERE key='overwrite_enabled'" >/dev/null

echo "=== диск не принимает файлы"
on_disk 'mv /d/recordings/camera /d/away && touch /d/recordings/camera'
api -X PATCH $BASE/api/admin/settings -d '{"segment_duration_sec":120}' >/dev/null
check "об этом сказано" until_ok 40 body_has /api/storage '"disk_failed":true'
check "и в состоянии системы запись с ошибкой" status_is recording error
on_disk 'rm /d/recordings/camera && mv /d/away /d/recordings/camera'
check "диск ожил: запись пошла сама" until_ok 60 status_is recording running
check "и предупреждения больше нет" until_ok 20 body_has /api/storage '"disk_failed":false'
api -X POST $BASE/api/camera/autodetect -d '{}' >/dev/null
until_ok 60 status_is recording running

echo "=== база потеряна, а диск полон"
check "есть что возвращать" until_ok 150 sql_ge "SELECT count(*) FROM recordings WHERE ended_at IS NOT NULL" 1
docker stop -t 30 homenvr-backend >/dev/null
on_disk 'find /d/recordings -name "*.mp4" -type f -exec touch -d "$(date -d @$(($(date +%s) - 1200)) +"%F %T")" {} +'
# часы сервера когда-то спешили на сутки, и один файл остался с датой из будущего
FILES=$(on_disk 'cd /d/recordings; f=$(find . -name "*.mp4" -type f | head -1)
  touch -d "$(date -d @$(($(date +%s) + 86400)) +"%F %T")" "$f"; find . -name "*.mp4" -type f | wc -l')
# рядом с архивом лежат чужие видео: одно настоящее, другое программа прочитать не может
on_disk 'cp "$(find /d/recordings -name "*.mp4" -type f | head -1)" /d/recordings/film.mp4; echo x > /d/recordings/camera/old.mp4
  touch -d "$(date -d @$(($(date +%s) - 1200)) +"%F %T")" /d/recordings/film.mp4 /d/recordings/camera/old.mp4'
sql "DELETE FROM recordings; UPDATE system_settings SET value='0.01' WHERE key='max_storage_usage'" >/dev/null
STARTED=$(date -u +%FT%TZ)
docker start homenvr-backend >/dev/null
# иначе самыми старыми считались бы новые видео, и удалялись бы они
check "сначала файлы возвращены в базу, потом очистка" until_ok 90 bash -c "docker logs --since $STARTED homenvr-backend 2>&1 | grep -E 'возвращено файлов|storage limit reached' | head -1 | grep -q возвращено"
check "вернулись все файлы, и с датой из будущего тоже: $FILES" bash -c "docker logs --since $STARTED homenvr-backend 2>&1 | grep 'возвращено файлов' | grep -q ': $FILES$'"
sql "UPDATE system_settings SET value='0.9' WHERE key='max_storage_usage'" >/dev/null
check "чужие видео рядом с архивом целы" back test -s /data/recordings/film.mp4 -a -s /data/recordings/camera/old.mp4
check "и в архив не попали" sql_is "SELECT count(*) FROM recordings WHERE file_path IN ('film.mp4', 'camera/old.mp4')" 0

echo "=== прежнего диска больше не будет"
until_ok 150 sql_ge "SELECT count(*) FROM recordings WHERE ended_at IS NOT NULL" 1
docker stop -t 30 homenvr-backend >/dev/null
on_disk 'mv /d/recordings/camera /d/away'
STARTED=$(date -u +%FT%TZ)
docker start homenvr-backend >/dev/null
check "интерфейс предупреждает" until_ok 60 body_has /api/storage '"archive_missing":true'
on_disk 'mkdir -p /d/recordings/camera && cp -a /d/away/. /d/recordings/camera/'
check "диск вернули, пока страница была открыта: забыть архив не даёт" test "$(code -X POST $BASE/api/storage/forget)" = 409
check "записи о нём целы" sql_ge "SELECT count(*) FROM recordings WHERE ended_at < '$STARTED'" 1
check "и предупреждения больше нет" body_has /api/storage '"archive_missing":false'
docker stop -t 30 homenvr-backend >/dev/null
on_disk 'rm -rf /d/recordings/camera /d/away'
STARTED=$(date -u +%FT%TZ)
docker start homenvr-backend >/dev/null
check "диска снова нет" until_ok 60 body_has /api/storage '"archive_missing":true'
check "архив забыт" test "$(code -X POST $BASE/api/storage/forget)" = 200
check "его записей больше нет" sql_is "SELECT count(*) FROM recordings WHERE ended_at < '$STARTED'" 0
check "и событий тоже" sql_is "SELECT count(*) FROM motion_events WHERE ended_at < '$STARTED'" 0
check "запись идёт дальше" until_ok 60 status_is recording running

echo "=== обновление: новый nginx.conf"
cp nginx/nginx.conf nginx/new && echo "# новая версия" >> nginx/new && mv nginx/new nginx/nginx.conf # git тоже подменяет файл целиком
dc up -d --build nginx >/dev/null 2>&1
check "действует после docker compose up" docker exec homenvr-nginx grep -q 'новая версия' /etc/nginx/nginx.conf
check "и сайт открывается" until_ok 30 code_is /health 200

echo "=== остановка"
docker stop -t 30 homenvr-backend >/dev/null
check "все записи закрыты" sql_is "SELECT count(*) FROM recordings WHERE ended_at IS NULL" 0
check "код выхода 0" test "$(docker inspect -f '{{.State.ExitCode}}' homenvr-backend)" = 0
check "паролей в логах нет" bash -c "! docker logs homenvr-backend 2>&1 | grep -qE 'p@ss|p%40ss'"

echo
echo "=== ИТОГ: $passed passed, $failed failed"
[ $failed = 0 ]

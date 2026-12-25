#!/usr/bin/env bash
# Smoke-test HomeNVR (Phase 7): прогон всех API-функций против localhost.
# Запуск на сервере: ./scripts/smoke_test.sh [username] [password]
set -u
BASE="http://localhost"
USER="${1:-admin}"
PASS="${2:-}"
# Здесь побывают пароль и сессия администратора: папка своя и только для нас, а не общая /tmp,
# где чужая ссылка с таким же именем увела бы их в другой файл
umask 077
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
COOKIE="$TMP/cookie"
PASS_COUNT=0; FAIL_COUNT=0

t() { # t <описание> <ожидаемый код> <curl args...>
  local desc="$1" want="$2"; shift 2
  local code
  code=$(curl -s -m 30 -b "$COOKIE" -c "$COOKIE" -o "$TMP/smoke_body" -w '%{http_code}' "$@")
  if [ "$code" = "$want" ]; then
    echo "PASS  [$code] $desc"; PASS_COUNT=$((PASS_COUNT+1))
  else
    echo "FAIL  [$code != $want] $desc"; head -c 200 "$TMP/smoke_body"; echo; FAIL_COUNT=$((FAIL_COUNT+1))
  fi
}

# Кавычка или обратная косая черта в пароле не должны портить JSON
json() { local s=${1//\\/\\\\}; printf '"%s"' "${s//\"/\\\"}"; }

echo "=== базовые ==="
t "GET /health"                 200 "$BASE/health"
t "GET / (frontend)"            200 "$BASE/"
t "GET /login"                  200 "$BASE/login"
t "GET /icon.svg (favicon)"     200 "$BASE/icon.svg"
t "GET /api/system/status без авторизации -> 401" 401 "$BASE/api/system/status"

if [ -n "$PASS" ]; then
  echo "=== auth ==="
  printf '{"username":%s,"password":%s}' "$(json "$USER")" "$(json "$PASS")" > "$TMP/smoke_login.json"
  t "POST /api/auth/login"      200 -X POST "$BASE/api/auth/login" -H 'Content-Type: application/json' -d "@$TMP/smoke_login.json"
  t "GET /api/auth/me"          200 "$BASE/api/auth/me"
  t "POST /api/setup повторно -> 403" 403 -X POST "$BASE/api/setup" -H 'Content-Type: application/json' -d "@$TMP/smoke_login.json"
  printf '{"username":%s,"password":"definitely-wrong"}' "$(json "$USER")" > "$TMP/smoke_bad.json"
  t "POST login с неверным паролем -> 401" 401 -X POST "$BASE/api/auth/login" -H 'Content-Type: application/json' -d "@$TMP/smoke_bad.json"

  echo "=== система и камера ==="
  t "GET /api/system/status"    200 "$BASE/api/system/status"
  grep -q '"uptime_sec"' "$TMP/smoke_body" && { echo "PASS  статус содержит uptime_sec"; PASS_COUNT=$((PASS_COUNT+1)); } \
    || { echo "FAIL  статус: нет uptime_sec"; FAIL_COUNT=$((FAIL_COUNT+1)); }
  t "GET /api/camera"           200 "$BASE/api/camera"
  t "GET /api/storage"          200 "$BASE/api/storage"

  echo "=== записи и live ==="
  # последние сутки: так тест не зависит от часового пояса и времени запуска
  NOW=$(date +%s)
  PERIOD="from=$(( (NOW - 86400) * 1000 ))&to=$(( NOW * 1000 ))"
  t "GET /api/recordings за сутки" 200 "$BASE/api/recordings?$PERIOD"
  RECS=$(head -c 4000 "$TMP/smoke_body")
  t "GET /api/recordings без периода -> 400" 400 "$BASE/api/recordings"
  echo "$RECS" | grep -q '"id"' && echo "PASS  записи за сутки есть" && PASS_COUNT=$((PASS_COUNT+1)) \
    || { echo "FAIL  записей за сутки нет"; FAIL_COUNT=$((FAIL_COUNT+1)); }
  t "GET live playlist"         200 "$BASE/stream/live/index.m3u8"
  grep -q '#EXTM3U' "$TMP/smoke_body" && { echo "PASS  плейлист валидный m3u8"; PASS_COUNT=$((PASS_COUNT+1)); } \
    || { echo "FAIL  плейлист невалидный"; FAIL_COUNT=$((FAIL_COUNT+1)); }
  SEG=$(grep -oE '^[^# ]+\.(ts|m4s)' "$TMP/smoke_body" | tail -1)  # m4s у камер с H.265
  t "GET live, свежий кусок $SEG" 200 "$BASE/stream/live/$SEG"

  echo "=== события и архив ==="
  t "GET /api/events"           200 "$BASE/api/events"
  t "GET /api/events за сутки"  200 "$BASE/api/events?$PERIOD"
  # архивная HLS-сессия по первому закрытому сегменту
  FIRST=$(echo "$RECS" | sed 's/},{/}\n{/g' | grep ended_at | head -1)
  ST=$(echo "$FIRST" | grep -oE '"started_at":"[^"]+' | cut -d'"' -f4)
  EN=$(echo "$FIRST" | grep -oE '"ended_at":"[^"]+' | cut -d'"' -f4)
  if [ -n "$ST" ] && [ -n "$EN" ]; then
    printf '{"start":"%s","end":"%s"}' "$ST" "$EN" > "$TMP/smoke_arc.json"
    t "POST /api/archive/session" 200 -X POST "$BASE/api/archive/session" -H 'Content-Type: application/json' -d "@$TMP/smoke_arc.json"
    ARC_URL=$(grep -oE '"url":"[^"]+' "$TMP/smoke_body" | cut -d'"' -f4)
    grep -q '"parts"' "$TMP/smoke_body" && { echo "PASS  сессия отдаёт привязку ко времени"; PASS_COUNT=$((PASS_COUNT+1)); } \
      || { echo "FAIL  сессия: нет поля parts"; FAIL_COUNT=$((FAIL_COUNT+1)); }
    [ -n "$ARC_URL" ] && t "GET архивный плейлист" 200 "$BASE$ARC_URL"
    printf '{"start":"%s","end":"%s"}' "$ST" "$EN" > "$TMP/smoke_exp.json"
    t "POST /api/export"        200 -X POST "$BASE/api/export" -H 'Content-Type: application/json' -d "@$TMP/smoke_exp.json"
    EXP_ID=$(grep -oE '"id":[0-9]+' "$TMP/smoke_body" | cut -d: -f2)
    if [ -n "$EXP_ID" ]; then
      echo "  … жду готовности экспорта #$EXP_ID"
      for i in $(seq 1 30); do
        sleep 4
        ST_CODE=$(curl -s -m 10 -b "$COOKIE" -o "$TMP/smoke_exp_st" -w '%{http_code}' "$BASE/api/export/$EXP_ID")
        ST_ST=$(grep -oE '"status":"[A-Z]+' "$TMP/smoke_exp_st" | cut -d'"' -f4)
        [ "$ST_ST" = "READY" ] && break
        [ "$ST_ST" = "FAILED" ] && break
      done
      if [ "$ST_ST" = "READY" ]; then
        echo "PASS  экспорт готов"; PASS_COUNT=$((PASS_COUNT+1))
        t "GET download export" 200 "$BASE/api/export/$EXP_ID/download"
        head -c 12 "$TMP/smoke_body" | grep -q 'ftyp' && { echo "PASS  файл — валидный MP4"; PASS_COUNT=$((PASS_COUNT+1)); } \
          || { echo "FAIL  файл не MP4"; FAIL_COUNT=$((FAIL_COUNT+1)); }
      else
        echo "FAIL  экспорт не готов (status=$ST_ST)"; FAIL_COUNT=$((FAIL_COUNT+1))
      fi
    fi
  else
    echo "SKIP  нет закрытых сегментов для архива/экспорта"
  fi

  echo "=== admin ==="
  t "GET /api/admin/users"      200 "$BASE/api/admin/users"
  t "GET /api/admin/logs"       200 "$BASE/api/admin/logs?lines=20"
  grep -q '"lines"' "$TMP/smoke_body" && { echo "PASS  логи возвращают JSON со строками"; PASS_COUNT=$((PASS_COUNT+1)); } \
    || { echo "FAIL  логи: нет поля lines"; FAIL_COUNT=$((FAIL_COUNT+1)); }
  t "GET /api/camera/video"     200 "$BASE/api/camera/video"
  t "PATCH /api/camera/video с мусором -> 400" 400 -X PATCH "$BASE/api/camera/video" \
    -H 'Content-Type: application/json' -d '{"fps":"много"}'

  echo "=== неверные запросы объясняются, а не выполняются как попало ==="
  j() { t "$1" "$2" -X "$3" "$BASE$4" -H 'Content-Type: application/json' -d "$5"; }
  t "события: период без конца -> 400" 400 "$BASE/api/events?from=1"
  t "записи: конец раньше начала -> 400" 400 "$BASE/api/recordings?from=2000&to=1000"
  j "порт ONVIF 70000 -> 400" 400 PATCH /api/camera '{"onvif_port":70000}'
  j "порт ONVIF словом -> 400" 400 POST /api/camera/test '{"onvif_port":"80"}'
  j "дробные секунды -> 400" 400 PATCH /api/admin/settings '{"segment_duration_sec":60.9}'
  j "пользователя уже нет: смена пароля -> 404" 404 PATCH /api/admin/users/999999 '{"password":"password3"}'
  j "пользователя уже нет: удаление -> 404" 404 DELETE /api/admin/users/999999 '{}'
  j "пароль из 4 русских букв -> 400" 400 POST /api/admin/users '{"username":"short","password":"тест"}'
  j "просмотр дольше двух часов -> 400" 400 POST /api/archive/session '{"start":"2026-01-01T00:00:00Z","end":"2026-01-01T02:00:01Z"}'
fi

echo
echo "=== ИТОГ: $PASS_COUNT passed, $FAIL_COUNT failed ==="
[ "$FAIL_COUNT" = 0 ]

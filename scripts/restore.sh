#!/usr/bin/env bash
# HomeNVR restore (ТЗ §68): ./scripts/restore.sh data/backups/homenvr-backup-XXX.tar.gz
set -euo pipefail

[ $# -eq 1 ] && [ -f "$1" ] || { echo "usage: $0 <backup.tar.gz>"; exit 1; }
BACKUP=$(realpath "$1")  # до перехода в папку проекта: путь мог быть от текущей
cd "$(dirname "$0")/.."

# Ctrl+C в терминале получают и запущенные команды. Эту обёртку он не задевает
APART=$(command -v setsid >/dev/null && echo "setsid -w" || true)

# Запускает базу с текущим .env и берёт имя и пароль у контейнера. Том postgres мог
# быть создан с другим паролем (восстановление на новой машине): приводим его к .env
start_postgres() {
  $APART docker compose up -d postgres
  PGUSER=$(docker exec homenvr-postgres printenv POSTGRES_USER)
  PGDB=$(docker exec homenvr-postgres printenv POSTGRES_DB)
  local pass
  pass=$(docker exec homenvr-postgres printenv POSTGRES_PASSWORD)
  # По сети: пока база создаётся впервые, отвечает временный сервер, а он слушает только сокет.
  # После отключения питания база доигрывает журнал, это минуты
  for i in $(seq 1 150); do
    docker exec homenvr-postgres pg_isready -h 127.0.0.1 -U "$PGUSER" -d "$PGDB" -q && break
    sleep 2
  done
  echo "ALTER USER :\"u\" PASSWORD :'p'" |
    docker exec -i homenvr-postgres psql -q -U "$PGUSER" -d "$PGDB" -v u="$PGUSER" -v p="$pass"
}

TMP=$(mktemp -d)
STOPPED=""  # система остановлена
CHANGED=""  # настройки уже заменены, а база ещё нет
RUNNING=""  # что в конце должно работать

# Настройки ровно такими, какими были: и вернуть прежние, и убрать появившиеся из бэкапа
roll_back() {
  cp -r "$OLD/config/." data/config/ || return 1
  (cd "$TMP/config" && find . -type f) | while IFS= read -r f; do
    [ -e "$OLD/config/$f" ] || rm -f "data/config/$f"
  done
  if [ -f "$OLD/env" ]; then cp "$OLD/env" .env || return 1; else rm -f .env; fi
}

# Что бы ни сорвалось (место, база, Ctrl+C), система должна остаться как была: со старыми настройками,
# если база прежняя, и с новыми, если она уже восстановлена. Остановленную раньше не запускаем
finish() {
  local code=$?
  trap - EXIT
  trap '' INT TERM HUP  # второе нажатие Ctrl+C не должно прервать и возврат
  set +e
  if [ -n "$CHANGED" ]; then
    [ "$code" -ne 0 ] || code=1
    echo "Восстановить не удалось, возвращаю всё как было"
    if ! roll_back; then
      echo "ВНИМАНИЕ: прежние настройки вернулись не полностью (кончилось место?). Они сохранены в $OLD:"
      echo "скопируйте config в data/config, env в .env и выполните docker compose up -d"
      exit "$code"
    fi
    start_postgres
  fi
  if [ -n "$STOPPED" ]; then
    if [ -n "$RUNNING" ]; then $APART docker compose up -d $RUNNING; else $APART docker compose stop; fi
  fi
  rm -rf "$TMP"
  exit "$code"
}
trap finish EXIT
trap 'exit 130' INT TERM HUP
# проверяем до остановки: с негодным файлом система должна остаться как была
if ! tar -xzf "$BACKUP" -C "$TMP" 2>/dev/null ||
  ! tr -d '[:space:]' 2>/dev/null <"$TMP/config/secret_key" | grep -qxE '[0-9a-fA-F]{64}' ||
  [ "$(head -c 5 "$TMP/homenvr.dump" 2>/dev/null)" != PGDMP ]; then
  echo "Файл повреждён или это не бэкап HomeNVR. Ничего не изменено."
  exit 1
fi

echo "ВНИМАНИЕ: текущие данные БД и конфигурация будут ПЕРЕЗАПИСАНЫ."
read -r -p "Продолжить? [yes/N] " ans
[ "$ans" = "yes" ] || { echo "отменено"; exit 0; }

# прежние ключ и пароли: вернём их, если база не восстановится
OLD="$TMP/old"
mkdir -p "$OLD/config" data/config
cp -r data/config/. "$OLD/config/"
[ -f .env ] && cp .env "$OLD/env"

RUNNING=$(docker ps --format '{{.Names}}' --filter 'name=^homenvr-(postgres|backend|frontend|nginx)$' | sed 's/^homenvr-//')
STOPPED=1
echo "==> Останавливаю backend/frontend"
docker compose stop backend frontend nginx

echo "==> Восстанавливаю конфигурацию"
CHANGED=1
cp -r "$TMP/config/." data/config/
[ -f "$TMP/env" ] && cp "$TMP/env" .env
# nginx.conf — часть версии программы: старый из бэкапа может не подойти к
# текущим контейнерам, поэтому не перезаписываем, а кладём рядом
if [ -f "$TMP/nginx.conf" ] && ! cmp -s "$TMP/nginx.conf" nginx/nginx.conf; then
  cp "$TMP/nginx.conf" nginx/nginx.conf.from-backup
  echo "    nginx.conf в бэкапе другой, сохранён как nginx/nginx.conf.from-backup"
fi

echo "==> PostgreSQL restore"
start_postgres  # имя базы и пароль теперь из бэкапа
# Одной транзакцией: при ошибке база остаётся прежней, а не наполовину стёртой. Прервать этот шаг
# нельзя: pg_restore внутри контейнера всё равно дошёл бы до конца, и новая база осталась бы
# со старым ключом шифрования
trap '' INT TERM HUP
$APART docker exec -i homenvr-postgres pg_restore -U "$PGUSER" -d "$PGDB" --clean --if-exists --single-transaction \
  < "$TMP/homenvr.dump"
CHANGED=""
RUNNING="backend frontend nginx"
trap 'exit 130' INT TERM HUP

echo "==> Запускаю систему"
docker compose up -d
STOPPED=""
echo "OK: восстановление завершено"

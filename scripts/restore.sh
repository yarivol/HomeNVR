#!/usr/bin/env bash
# HomeNVR restore (ТЗ §68): ./scripts/restore.sh data/backups/homenvr-backup-XXX.tar.gz
set -euo pipefail
cd "$(dirname "$0")/.."

[ $# -eq 1 ] && [ -f "$1" ] || { echo "usage: $0 <backup.tar.gz>"; exit 1; }
BACKUP="$1"

load_env() {
  if [ -f .env ]; then set -a; . ./.env; set +a; fi
  PGUSER="${POSTGRES_USER:-homenvr}"
  PGDB="${POSTGRES_DB:-homenvr}"
}

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
# проверяем до остановки: с негодным файлом система должна остаться как была
if ! tar -xzf "$BACKUP" -C "$TMP" 2>/dev/null || [ ! -s "$TMP/config/secret_key" ] ||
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

echo "==> Останавливаю backend/frontend"
docker compose stop backend frontend nginx

echo "==> Восстанавливаю конфигурацию"
cp -r "$TMP/config/." data/config/
[ -f "$TMP/env" ] && cp "$TMP/env" .env
# nginx.conf — часть версии программы: старый из бэкапа может не подойти к
# текущим контейнерам, поэтому не перезаписываем, а кладём рядом
if ! cmp -s "$TMP/nginx.conf" nginx/nginx.conf; then
  cp "$TMP/nginx.conf" nginx/nginx.conf.from-backup
  echo "    nginx.conf в бэкапе другой, сохранён как nginx/nginx.conf.from-backup"
fi
load_env  # имя базы и пароль теперь из бэкапа

echo "==> PostgreSQL restore"
docker compose up -d postgres
# ждём готовности
for i in $(seq 1 30); do
  docker exec homenvr-postgres pg_isready -U "$PGUSER" -d "$PGDB" -q && break
  sleep 2
done
# том postgres мог быть создан с другим паролем (восстановление на новой
# машине) — приводим его к паролю из восстановленного .env
if [ -n "${POSTGRES_PASSWORD:-}" ]; then
  echo "ALTER USER :\"u\" PASSWORD :'p'" |
    docker exec -i homenvr-postgres psql -q -U "$PGUSER" -d "$PGDB" -v u="$PGUSER" -v p="$POSTGRES_PASSWORD"
fi
docker cp "$TMP/homenvr.dump" homenvr-postgres:/tmp/homenvr.dump
# одной транзакцией: при ошибке база остаётся прежней, а не наполовину стёртой
if ! docker exec homenvr-postgres pg_restore -U "$PGUSER" -d "$PGDB" --clean --if-exists --single-transaction /tmp/homenvr.dump; then
  echo "База не восстановилась, возвращаю прежние настройки и запускаю систему как была"
  cp -r "$OLD/config/." data/config/
  if [ -f "$OLD/env" ]; then
    cp "$OLD/env" .env
    load_env
    echo "ALTER USER :\"u\" PASSWORD :'p'" |
      docker exec -i homenvr-postgres psql -q -U "$PGUSER" -d "$PGDB" -v u="$PGUSER" -v p="$POSTGRES_PASSWORD"
  fi
  docker compose up -d
  exit 1
fi
docker exec homenvr-postgres rm -f /tmp/homenvr.dump

echo "==> Запускаю систему"
docker compose up -d
echo "OK: восстановление завершено"

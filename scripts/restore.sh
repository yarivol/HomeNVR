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

echo "ВНИМАНИЕ: текущие данные БД и конфигурация будут ПЕРЕЗАПИСАНЫ."
read -r -p "Продолжить? [yes/N] " ans
[ "$ans" = "yes" ] || { echo "отменено"; exit 0; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
tar -xzf "$BACKUP" -C "$TMP"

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
docker exec homenvr-postgres pg_restore -U "$PGUSER" -d "$PGDB" --clean --if-exists /tmp/homenvr.dump
docker exec homenvr-postgres rm -f /tmp/homenvr.dump

echo "==> Запускаю систему"
docker compose up -d
echo "OK: восстановление завершено"

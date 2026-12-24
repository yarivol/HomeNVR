#!/usr/bin/env bash
# HomeNVR backup (ТЗ §68): PostgreSQL (пользователи, настройки камеры, события,
# метаданные записей) + конфигурация + ключ шифрования.
# Запуск на сервере:  ./scripts/backup.sh
# Записи (data/recordings) НЕ входят в бэкап — их объём отдельная задача (NAS в будущем).
set -euo pipefail
umask 077  # внутри ключ шифрования и пароли — не для чужих глаз
cd "$(dirname "$0")/.."

# имя базы спрашиваем у контейнера: .env не bash-скрипт, пароль со скобкой или
# амперсандом обрывал бэкап
PGUSER=$(docker exec homenvr-postgres printenv POSTGRES_USER)
PGDB=$(docker exec homenvr-postgres printenv POSTGRES_DB)

STAMP=$(date +%Y%m%d-%H%M%S)
OUT_DIR="data/backups"
OUT="$OUT_DIR/homenvr-backup-$STAMP.tar.gz"
PART="$OUT.$$.part"  # своё имя: второй бэкап мог начаться в ту же секунду
mkdir -p "$OUT_DIR"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP" "$PART"' EXIT

echo "==> PostgreSQL dump"
# сразу сюда, а не в общий файл в контейнере: два бэкапа одновременно портили бы его друг другу
docker exec homenvr-postgres pg_dump -U "$PGUSER" -d "$PGDB" -F c > "$TMP/homenvr.dump"

echo "==> Конфигурация и ключи"
cp -r data/config "$TMP/config"
[ -f .env ] && cp .env "$TMP/env"
cp nginx/nginx.conf "$TMP/nginx.conf"

# готовое имя получает только целый файл: обрезанный (кончилось место) сошёл бы за
# свежий бэкап и вытеснил настоящий
tar -czf "$PART" -C "$TMP" .
mv "$PART" "$OUT"
echo "OK: $OUT ($(du -h "$OUT" | cut -f1))"

# храним последние 7 бэкапов
ls -t "$OUT_DIR"/homenvr-backup-*.tar.gz 2>/dev/null | tail -n +8 | xargs -r rm --

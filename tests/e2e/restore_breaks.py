"""restore.sh с подставным docker: сбои и Ctrl+C в самые неудачные моменты.

Что бы ни случилось, после восстановления система должна работать, а после неудачи остаться какой была,
и ключ шифрования подходить к базе: прежний, если она не восстановлена, и новый,
если восстановлена.
"""
import os
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# SLOW: эта команда идёт три секунды и слушается Ctrl+C, FAIL: эта не удаётся
DOCKER = """#!/bin/bash
echo "$*" >> "$LOG"
case "$*" in *printenv*) echo homenvr;; ps*) printf 'homenvr-%s\\n' $WAS_UP;; esac
if [ -n "$SLOW" ] && [[ "$*" == "$SLOW"* ]]; then
  python3 -c 'import signal, time; signal.signal(signal.SIGINT, signal.SIG_DFL); time.sleep(3)' || exit 1
fi
if [ -n "$FAIL" ] && [[ "$*" == "$FAIL"* ]]; then exit 1; fi
[ "$1 $2" != "exec -i" ] || cat > /dev/null
[[ "$*" != *pg_restore* ]] || echo восстановлена >> "$LOG"
"""
RESTORE = "exec -i homenvr-postgres pg_restore"
KEY = "a1" * 32


def case(name, new, had_env=True, slow="", fail="", sig=None, times=1, after=1.0, nginx=True, cwd=".",
         key=KEY, running="nginx frontend backend postgres"):
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        for folder in ("scripts", "nginx", "bin", "tmp", "data/config", "backup/config"):
            (d / folder).mkdir(parents=True)
        shutil.copy(ROOT / "scripts/restore.sh", d / "scripts")
        (d / "nginx/nginx.conf").write_text("nginx")
        (d / "data/config/secret_key").write_text("прежний")
        if had_env:
            (d / ".env").write_text("прежний")
        for file, text in {"config/secret_key": key + "\n", "config/extra": "x", "env": "новый", "nginx.conf": "nginx",
                           "homenvr.dump": "PGDMP"}.items():
            (d / "backup" / file).write_text(text)
        if not nginx:
            (d / "backup/nginx.conf").unlink()
        with tarfile.open(d / "backup.tar.gz", "w:gz") as tar:
            tar.add(d / "backup", ".")
        (d / "bin/docker").write_text(DOCKER)
        (d / "bin/docker").chmod(0o755)
        env = {**os.environ, "PATH": f"{d}/bin:{os.environ['PATH']}", "LOG": str(d / "log"), "SLOW": slow,
               "FAIL": fail, "TMPDIR": str(d / "tmp"), "WAS_UP": running}
        up = os.path.relpath(d, d / cwd)
        run = subprocess.Popen(["bash", f"{up}/scripts/restore.sh", f"{up}/backup.tar.gz"], cwd=d / cwd, env=env, text=True,
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               start_new_session=True)
        run.stdin.write("yes\n")
        run.stdin.flush()
        for _ in range(times if sig else 0):
            time.sleep(after)
            os.killpg(run.pid, sig)  # как Ctrl+C в терминале: сигнал получают все запущенные команды
        out = run.communicate(timeout=60)[0]
        log = (d / "log").read_text().splitlines() if (d / "log").exists() else [""]
        env_now = (d / ".env").read_text() if (d / ".env").exists() else None
        got = {"ключ": (d / "data/config/secret_key").read_text().strip(), ".env": env_now,
               "файл из бэкапа": (d / "data/config/extra").exists(), "база": "восстановлена" in log,
               "система": log[-1],
               "мусор": bool(list((d / "tmp").iterdir()))}
        want = {"ключ": key if new else "прежний", ".env": "новый" if new else "прежний" if had_env else None,
                "файл из бэкапа": new, "база": new, "мусор": False,
                "система": "" if key != KEY else "compose up -d" if new else f"compose up -d {running}" if running
                else "compose stop"}
        if got == want:
            return 0
        print(f"{name}: должно быть {want}, а вышло {got}\n{out}", *log, sep="\n  ")
        return 1


failed = sum([
    case("без сбоев", new=True),
    case("база не приняла бэкап", new=False, fail=RESTORE),
    case("то же, а .env раньше не было", new=False, had_env=False, fail=RESTORE),
    case("Ctrl+C во время pg_restore", new=True, slow=RESTORE, sig=signal.SIGINT),
    case("kill во время pg_restore", new=True, slow=RESTORE, sig=signal.SIGTERM),
    case("Ctrl+C при остановке системы", new=False, slow="compose stop", sig=signal.SIGINT),
    case("Ctrl+C дважды, пока база принимает пароль", new=False, slow="exec -i homenvr-postgres psql",
         sig=signal.SIGINT, times=2, after=0.8),
    case("в бэкапе нет nginx.conf, а путь к нему от другой папки", new=True, nginx=False, cwd="nginx"),
    case("работала одна база, и бэкап она не приняла", new=False, fail=RESTORE, running="postgres"),
    case("система была остановлена, база не приняла бэкап", new=False, fail=RESTORE, running=""),
    case("система была остановлена, Ctrl+C посреди запуска базы", new=False, slow="exec -i homenvr-postgres psql",
         sig=signal.SIGINT, running=""),
    case("система была остановлена, восстановление удалось", new=True, running=""),
    case("система была остановлена, Ctrl+C во время pg_restore", new=True, slow=RESTORE, sig=signal.SIGINT, running=""),
    case("ключ в бэкапе обрезан: систему даже не останавливаем", new=False, key=KEY[:40]),
])
sys.exit(1 if failed else 0)

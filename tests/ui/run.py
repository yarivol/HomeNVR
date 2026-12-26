#!/usr/bin/env python3
"""Проверка страниц в настоящем Chrome. Сервера нет, его ответы подставные: так можно
разыграть то, чего на живой системе не дождёшься (полночь, обрыв сети, потерянную копию видео).

    cd frontend && npm ci && npm run build && npx next start -p 3977 &
    pip install playwright && python tests/ui/run.py http://127.0.0.1:3977

Нужны Google Chrome (в Chromium нет H.264) и ffmpeg.
"""
import json
import subprocess
import sys
import tempfile
import time
import traceback
from datetime import datetime, timedelta
from pathlib import Path

from playwright.sync_api import expect, sync_playwright

BASE = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:3977"
CHUNK = 8  # длина подставного видео, с

midnight = datetime.now().replace(hour=0, minute=0, second=0, microsecond=0)
yesterday = midnight - timedelta(days=1)
ms = lambda d: int(d.timestamp() * 1000)
iso = lambda d: datetime.fromtimestamp(d.timestamp()).astimezone().isoformat()
day = lambda d: d.strftime("%Y-%m-%d")


def make_video(folder: Path) -> dict[str, bytes]:
    subprocess.run(
        ["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"testsrc=s=320x180:r=15:d={CHUNK}", "-f", "lavfi", "-i",
         f"sine=d={CHUNK}", "-c:v", "libx264", "-g", "15", "-pix_fmt", "yuv420p", "-c:a", "aac", "-f", "hls",
         "-hls_time", "2", "-hls_playlist_type", "vod", str(folder / "index.m3u8")], check=True)
    return {f.name: f.read_bytes() for f in folder.iterdir()}


class Server:
    """Подставной сервер. Тест меняет поля и смотрит в requests, что прислала страница"""

    def __init__(self, video):
        self.video = video
        self.recordings, self.events, self.requests, self.sessions = [], [], [], []
        self.custom = {}  # «МЕТОД путь» -> функция(route), вместо обычного ответа
        self.settings = {"recording_mode": "continuous", "segment_duration_sec": 300, "pre_buffer_sec": 10,
                         "motion_enabled": True, "motion_sensitivity": 0.5, "motion_min_event_sec": 3,
                         "motion_cooldown_sec": 10, "motion_zones_detect": [], "motion_zones_ignore": [],
                         "max_storage_usage": 0.9, "min_free_space": 0.1, "overwrite_enabled": True}
        self.camera = {"configured": True, "enabled": True, "name": "Двор", "status": "connected",
                       "ip_address": "10.0.0.5", "onvif_port": 80, "username": "cam",
                       "profiles": [{"is_substream": False, "width": 1920, "height": 1080},
                                    {"is_substream": True, "width": 640, "height": 360}]}

    def sent(self, what):
        return [body for name, body in self.requests if name == what]

    def handle(self, route):
        req = route.request
        path = req.url.split("//", 1)[1].split("/", 1)[1].split("?")[0]
        name = f"{req.method} /{path}"
        body = req.post_data_json if req.post_data else None
        self.requests.append((name, body))
        if name in self.custom:
            return self.custom[name](route)
        if path.startswith("stream/"):
            data = self.video.get(path.rsplit("/", 1)[1])
            return route.fulfill(status=200 if data else 404, body=data or b"")
        answers = {
            "GET /api/setup/status": {"completed": True},
            "GET /api/auth/me": {"id": 1, "username": "admin", "role": "ADMIN"},
            "GET /api/camera": self.camera,
            "GET /api/recordings": {"recordings": self.in_range(req.url, self.recordings)},
            "GET /api/events": {"events": self.in_range(req.url, self.events)},
            "GET /api/admin/settings": self.settings,
            "GET /api/storage": {"total_bytes": 10**12, "free_bytes": 5 * 10**11, "archive_bytes": 10**11,
                                 "non_archive_bytes": 10**9, "usage_percent": 50, "archive_missing": False,
                                 "disk_full": False, "disk_failed": False},
        }
        if name == "POST /api/archive/session":
            start = datetime.fromisoformat(body["start"].replace("Z", "+00:00")).timestamp()
            end = datetime.fromisoformat(body["end"].replace("Z", "+00:00")).timestamp()
            self.sessions.append((start, end))
            res = {"url": f"/stream/archive/s{len(self.sessions)}/index.m3u8",
                   "parts": [{"at": start * 1000, "offset": 0, "duration": min(CHUNK, end - start)}]}
            if end - start > CHUNK:
                res["next"] = (start + CHUNK) * 1000
            return answer(route, res)
        if name in answers:
            return answer(route, answers[name])
        return answer(route, {"ok": True} if req.method != "GET" else {"error": "нет такого"},
                      200 if req.method != "GET" else 404)

    @staticmethod
    def in_range(url, rows):
        if "from=" not in url:
            return rows
        q = dict(p.split("=") for p in url.split("?")[1].split("&"))
        a, b = int(q["from"]) / 1000, int(q["to"]) / 1000
        at = lambda s: datetime.fromisoformat(s).timestamp()
        return [r for r in rows if at(r["started_at"]) < b and at(r.get("ended_at") or r["started_at"]) >= a]


def answer(route, data, status=200):
    route.fulfill(status=status, content_type="application/json", body=json.dumps(data))


def record(n, start, end):
    return {"id": n, "started_at": iso(start), **({"ended_at": iso(end)} if end else {})}


def clock(page):
    """Время под плеером, секунд от начала суток"""
    text = page.locator("span.tabular-nums.text-lg").inner_text()[:8]
    if text.startswith("-"):
        return None
    h, m, s = map(int, text.split(":"))
    return h * 3600 + m * 60 + s


def wait(what, seconds, fn):
    end = time.time() + seconds
    while time.time() < end:
        if fn():
            return
        what_page.wait_for_timeout(100)
    raise AssertionError(what)


# ---------------------------------------------------------------- сценарии

def midnight_opens_next_day(page, srv):
    """видео дошло до полуночи: открывается следующий день"""
    srv.recordings = [record(1, yesterday + timedelta(hours=20), midnight + timedelta(minutes=20))]
    page.goto(f"{BASE}/archive?at={iso(midnight - timedelta(seconds=10)).replace('+', '%2B')}")
    expect(page.locator("input[type=date]")).to_have_value(day(yesterday))
    wait("дата не сменилась", 40, lambda: page.locator("input[type=date]").input_value() == day(midnight))
    wait("видео нового дня не пошло", 15, lambda: (clock(page) or 0) in range(1, 60))
    assert all(end <= ms(midnight) / 1000 for start, end in srv.sessions if start < ms(midnight) / 1000), srv.sessions


def finished_recording_plays_to_the_end(page, srv):
    """последние секунды законченной записи не пропускаются"""
    end = yesterday + timedelta(hours=10)
    srv.recordings = [record(1, yesterday + timedelta(hours=9), end)]
    page.goto(f"{BASE}/archive?at={iso(end - timedelta(seconds=13)).replace('+', '%2B')}")  # минус запас 5 с
    expect(page.get_by_text("Дальше записи нет")).to_be_visible(timeout=45_000)
    assert len(srv.sessions) == 3, srv.sessions


def late_answer_is_ignored(page, srv):
    """сменили дату, пока грузилось продолжение: старое видео не возвращается"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    page.goto(f"{BASE}/archive?at={iso(yesterday + timedelta(hours=10)).replace('+', '%2B')}")
    wait("видео не пошло", 15, lambda: page.evaluate("document.querySelector('video')?.currentTime > 1"))
    held = []
    srv.custom["GET /api/recordings"] = held.append
    wait("продолжение не запрошено", 20, lambda: held)
    del srv.custom["GET /api/recordings"]
    page.locator("input[type=date]").fill(day(yesterday - timedelta(days=1)))
    expect(page.get_by_text("За этот день записей нет")).to_be_visible()
    count = len(srv.sessions)
    answer(held[0], {"recordings": srv.recordings})
    page.wait_for_timeout(1500)
    assert len(srv.sessions) == count and page.locator("video").count() == 0


def new_choice_beats_the_end(page, srv):
    """выбрали другое время, а прежнее видео тем временем кончилось: играет выбранное"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    page.goto(f"{BASE}/archive?at={iso(yesterday + timedelta(hours=10)).replace('+', '%2B')}")
    wait("видео не пошло", 15, lambda: page.evaluate("document.querySelector('video')?.currentTime > 5"))
    held = []
    srv.custom["POST /api/archive/session"] = held.append
    page.get_by_role("button", name="-30 с").click()
    wait("другое время не запрошено", 5, lambda: held)
    wait("прежнее видео не кончилось", 10, lambda: page.evaluate("document.querySelector('video').ended"))
    page.wait_for_timeout(1000)
    del srv.custom["POST /api/archive/session"]
    srv.handle(held[0])
    wait("выбранное видео не пошло", 15, lambda: (clock(page) or 0) in range(35970, 35990)
         and page.evaluate("document.querySelector('video')?.currentTime > 1"))
    assert len(srv.sessions) == 2, srv.sessions


def lost_copy_continues(page, srv):
    """копию видео убрали посреди просмотра: он продолжается с того же места"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    held = []
    srv.custom["GET /stream/archive/s1/index2.ts"] = held.append
    page.goto(f"{BASE}/archive?at={iso(yesterday + timedelta(hours=10)).replace('+', '%2B')}")
    wait("видео не пошло", 15, lambda: held and page.evaluate("document.querySelector('video')?.currentTime > 2"))
    held[0].fulfill(status=404, body="")
    wait("новая копия не запрошена", 5, lambda: len(srv.sessions) == 2)
    assert 1 < srv.sessions[1][0] - srv.sessions[0][0] < 5, srv.sessions
    wait("видео не продолжилось", 15, lambda: (clock(page) or 0) > 36000)
    assert page.get_by_text("Запись больше недоступна").count() == 0


def lost_copy_is_requested_again(page, srv):
    """копия видео так и не открылась: другое время создаёт новую"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    for name in srv.video:
        if name.endswith(".ts"):
            srv.custom[f"GET /stream/archive/s1/{name}"] = lambda r: r.fulfill(status=404, body="")
    page.goto(f"{BASE}/archive?at={iso(yesterday + timedelta(hours=10)).replace('+', '%2B')}")
    expect(page.get_by_text("Запись больше недоступна")).to_be_visible(timeout=5_000)
    bar = page.get_by_role("slider").bounding_box()
    page.mouse.click(bar["x"] + 1, bar["y"] + 32)
    wait("новая копия не запрошена", 10, lambda: len(srv.sessions) == 2)
    wait("видео не пошло", 15, lambda: page.evaluate("document.querySelector('video')?.currentTime > 1"))


def same_moment_after_failure(page, srv):
    """то же, но выбран момент внутри потерянной копии"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    for name in srv.video:
        if name.endswith(".ts"):
            srv.custom[f"GET /stream/archive/s1/{name}"] = lambda r: r.fulfill(status=404, body="")
    at = yesterday + timedelta(hours=10)
    srv.events = [record(i, at + timedelta(seconds=i * 4), at + timedelta(seconds=i * 4 + 2)) for i in range(2)]
    page.goto(f"{BASE}/archive")
    page.locator("input[type=date]").fill(day(yesterday))
    page.get_by_role("button", name="Следующее событие").click()
    expect(page.get_by_text("Запись больше недоступна")).to_be_visible(timeout=20_000)
    page.get_by_role("button", name="Следующее событие").click()  # на 4 с позже, копия на 8 с
    wait("новая копия не запрошена", 10, lambda: len(srv.sessions) == 2)
    assert srv.sessions[1][0] - srv.sessions[0][0] == 4, srv.sessions
    wait("видео не пошло", 15, lambda: page.evaluate("document.querySelector('video')?.currentTime > 1"))


def network_loss_on_playlist(page, srv):
    """сеть пропала на загрузке плейлиста: видео начинается само, когда она вернулась"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    srv.custom["GET /stream/archive/s1/index.m3u8"] = lambda r: r.abort()
    page.goto(f"{BASE}/archive?at={iso(yesterday + timedelta(hours=10)).replace('+', '%2B')}")
    wait("плейлист не запрошен", 15, lambda: srv.sent("GET /stream/archive/s1/index.m3u8"))
    page.wait_for_timeout(6000)
    assert page.get_by_text("Запись больше недоступна").count() == 0
    del srv.custom["GET /stream/archive/s1/index.m3u8"]
    wait("видео не пошло", 25, lambda: page.evaluate("document.querySelector('video')?.currentTime > 1"))


def event_buttons(page, srv):
    """кнопки событий: первое событие суток не пропускается, «предыдущее» ведёт к предыдущему"""
    srv.recordings = [record(1, yesterday, yesterday + timedelta(hours=23))]
    starts = [timedelta(seconds=3), timedelta(hours=10), timedelta(hours=12)]
    srv.events = [record(i, yesterday + t, yesterday + t + timedelta(seconds=4)) for i, t in enumerate(starts)]
    page.goto(f"{BASE}/archive")
    page.locator("input[type=date]").fill(day(yesterday))
    after, before = (page.get_by_role("button", name=f"{n} событие") for n in ("Следующее", "Предыдущее"))
    after.click()
    wait("первое событие", 10, lambda: clock(page) in range(0, 5))
    after.click()
    wait("второе событие", 10, lambda: clock(page) in range(35990, 36005))
    wait("второе событие началось", 15, lambda: clock(page) in range(36001, 36005))
    before.click()
    wait("от второго к первому", 10, lambda: clock(page) in range(0, 5))
    after.click()
    after.click()
    wait("третье событие", 10, lambda: clock(page) in range(43190, 43205))


def autoplay_blocked(page, srv):
    """браузер не дал видео начаться самому: есть кнопка"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    page.add_init_script("""const real = HTMLMediaElement.prototype.play; let tapped = false;
        addEventListener('click', () => { tapped = true }, true);
        HTMLMediaElement.prototype.play = function () { return tapped ? real.call(this)
            : Promise.reject(new DOMException('нужно нажатие', 'NotAllowedError')) }""")
    page.goto(f"{BASE}/archive?at={iso(yesterday + timedelta(hours=10)).replace('+', '%2B')}")
    page.get_by_role("button", name="Включить видео").click(timeout=20_000)
    wait("видео не пошло", 15, lambda: page.evaluate("document.querySelector('video')?.currentTime > 1"))
    assert page.get_by_role("button", name="Включить видео").count() == 0


def two_part_export(srv):
    made = []

    def create(route):
        made.append(route.request.post_data_json)
        answer(route, {"id": len(made), **({"next": ms(yesterday + timedelta(hours=9, minutes=5))} if len(made) == 1 else {})})
    srv.custom["POST /api/export"] = create
    for i in (1, 2):
        srv.custom[f"GET /api/export/{i}"] = lambda r, i=i: answer(r, {"status": "READY", "download_url": f"/api/export/{i}/file"})
        srv.custom[f"GET /api/export/{i}/file"] = lambda r: r.fulfill(body=b"mp4", headers={"Content-Disposition": "attachment"})


def several_files(page, srv):
    """скачивание из двух частей: ссылки остаются на странице"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    two_part_export(srv)
    page.goto(f"{BASE}/archive")
    page.locator("input[type=date]").fill(day(yesterday))
    page.locator("#range-from").fill("09:00:00")
    page.locator("#range-to").fill("09:10:00")
    page.get_by_role("button", name="Скачать MP4").click()
    expect(page.get_by_role("link", name="Часть 2")).to_be_visible(timeout=15_000)
    assert page.get_by_role("link", name="Часть 1").get_attribute("href") == "/api/export/1/file"


def several_files_of_event(page, srv):
    """у события то же самое: обе части можно скачать руками"""
    srv.events = [record(7, midnight, midnight + timedelta(seconds=5))]
    two_part_export(srv)
    page.goto(f"{BASE}/events")
    page.get_by_role("button", name="Скачать").click()
    expect(page.get_by_role("link", name="Часть 2")).to_be_visible(timeout=15_000)


def future_interval(page, srv):
    """скачать то, чего ещё не было: причина названа прямо"""
    srv.recordings = [record(1, midnight, None)]
    page.goto(f"{BASE}/archive")
    page.locator("#range-from").fill("23:59:58")
    page.locator("#range-to").fill("23:59:59")
    page.get_by_role("button", name="Скачать MP4").click()
    expect(page.get_by_text("Это время ещё не наступило")).to_be_visible()
    assert not srv.sent("POST /api/export")


def failure_names_its_day(page, srv):
    """файл не собрался, а открыт уже другой день: видно, о каком скачивании речь"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    srv.custom["POST /api/export"] = lambda r: answer(r, {"id": 1})
    srv.custom["GET /api/export/1"] = lambda r: answer(r, {"status": "PROCESSING"})
    page.goto(f"{BASE}/archive")
    page.locator("input[type=date]").fill(day(yesterday))
    page.locator("#range-from").fill("09:00:00")
    page.locator("#range-to").fill("09:10:00")
    page.get_by_role("button", name="Скачать MP4").click()
    wait("готовность файла не спрашивают", 10, lambda: srv.sent("GET /api/export/1"))
    page.locator("input[type=date]").fill(day(midnight))
    srv.custom["GET /api/export/1"] = lambda r: answer(r, {"status": "FAILED"})
    expect(page.get_by_text(f"Скачивание за {yesterday:%d.%m.%Y}")).to_be_visible(timeout=10_000)


def keyboard_stays_in_the_day(page, srv):
    """стрелка на шкале, пока место не выбрано, не уводит на вчера"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    page.goto(f"{BASE}/archive")
    page.locator("input[type=date]").fill(day(yesterday))
    page.get_by_role("slider").press("ArrowLeft")
    wait("видео не запрошено", 10, lambda: srv.sessions)
    assert page.locator("input[type=date]").input_value() == day(yesterday)
    assert srv.sessions[0][0] == ms(yesterday + timedelta(hours=9)) / 1000, srv.sessions


def live_error_goes_away(page, srv):
    """эфир сломался и пошёл снова: сообщение об ошибке поверх видео не висит"""
    page.add_init_script("""window.broken = true;
        const append = SourceBuffer.prototype.appendBuffer;
        SourceBuffer.prototype.appendBuffer = function (data) {
          if (window.broken) throw new DOMException("сломано", "InvalidStateError");
          return append.call(this, data);
        };""")
    page.goto(BASE)
    error = page.get_by_text("Не удалось воспроизвести видео")
    expect(error).to_be_visible(timeout=60_000)
    page.evaluate("window.broken = false")
    wait("эфир не вернулся", 60, lambda: page.evaluate("document.querySelector('video').currentTime > 0.5"))
    expect(error).to_be_hidden(timeout=5_000)


def live_never_ends(page, srv):
    """у эфира нет конца: дойдя до него при обрыве связи, Safari ставит паузу и сам не продолжает"""
    playlist = srv.video["index.m3u8"].replace(b"#EXT-X-ENDLIST", b"").replace(b"#EXT-X-PLAYLIST-TYPE:VOD", b"")
    srv.custom["GET /stream/live/index.m3u8"] = lambda r: r.fulfill(
        body=playlist, content_type="application/vnd.apple.mpegurl")
    page.goto(BASE)
    wait("эфир не пошёл", 20, lambda: page.evaluate("document.querySelector('video')?.currentTime > 0.5"))
    assert page.evaluate("document.querySelector('video').duration === Infinity")


def native_player_retries(page, srv):
    """родной плеер (iPhone): связь моргнула при открытии архива, видео всё равно играет"""
    page.add_init_script("delete window.MediaSource; delete window.ManagedMediaSource; delete window.WebKitMediaSource")
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    tries = []

    def playlist(route):
        tries.append(1)
        if len(tries) == 1:
            return answer(route, {"error": "База данных временно недоступна"}, 503)
        route.fulfill(body=srv.video["index.m3u8"], content_type="application/vnd.apple.mpegurl")
    srv.custom["GET /stream/archive/s1/index.m3u8"] = playlist
    page.goto(f"{BASE}/archive?at={iso(yesterday + timedelta(hours=10)).replace('+', '%2B')}")
    wait("видео не пошло", 20, lambda: page.evaluate("document.querySelector('video')?.currentTime > 1"))
    assert len(tries) > 1


def expired_session_on_zones(page, srv):
    """сессия кончилась на вкладке с одним только видео: открывается страница входа"""
    tab(page, "Движение")
    wait("эфир не запрошен", 10, lambda: srv.sent("GET /stream/live/index.m3u8"))
    srv.custom["GET /stream/live/index.m3u8"] = lambda r: answer(r, {}, 401)
    tab(page, "Движение")
    page.wait_for_url("**/login", timeout=15_000)


def double_click_creates_one_user(page, srv):
    """двойное нажатие «Создать» не показывает ошибку поверх успеха"""
    users = [{"id": 1, "username": "admin", "role": "ADMIN", "enabled": True}]
    srv.custom["GET /api/admin/users"] = lambda r: answer(r, {"users": users})

    def create(route):
        name = route.request.post_data_json["username"]
        if any(u["username"] == name for u in users):
            return answer(route, {"error": "Пользователь уже существует"}, 409)
        users.append({"id": 2, "username": name, "role": "USER", "enabled": True})
        page.wait_for_timeout(300)
        answer(route, {"ok": True})
    srv.custom["POST /api/admin/users"] = create
    tab(page, "Пользователи")
    page.get_by_placeholder("Новый пользователь").fill("гость")
    page.get_by_placeholder("Пароль (минимум 8 символов)").fill("password2")
    page.get_by_role("button", name="Создать").dblclick()
    expect(page.get_by_text("Пользователь гость создан")).to_be_visible()
    page.wait_for_timeout(1000)
    assert len(srv.sent("POST /api/admin/users")) == 1
    expect(page.get_by_text("Пользователь гость создан")).to_be_visible()


def blank_admin_name(page, srv):
    """мастер: имя из одних пробелов не пускает дальше первого шага"""
    srv.custom["GET /api/setup/status"] = lambda r: answer(r, {"completed": False})
    page.goto(f"{BASE}/setup")
    page.get_by_placeholder("Имя пользователя").fill("   ")
    page.get_by_placeholder("Пароль (минимум 8 символов)").fill("password1")
    page.get_by_placeholder("Пароль ещё раз").fill("password1")
    page.get_by_role("button", name="Далее").click()
    expect(page.get_by_text("Укажите имя пользователя")).to_be_visible()


def sleeping_phone_gets_its_file(page, srv):
    """файл ждал очереди, а телефон спал: скачивание не срывается, про удалённый файл сказано прямо"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11))]
    srv.custom["POST /api/export"] = lambda r: answer(r, {"id": 1})
    srv.custom["GET /api/export/1"] = lambda r: answer(r, {"status": "QUEUED"})
    downloads = []
    srv.custom["GET /api/export/1/file"] = lambda r: r.fulfill(
        body=b"mp4", content_type="video/mp4", headers={"Content-Disposition": "attachment; filename=a.mp4"})
    page.on("download", lambda d: downloads.append(d.url))
    page.clock.install()
    page.goto(f"{BASE}/archive")
    page.locator("input[type=date]").fill(day(yesterday))
    page.locator("#range-from").fill("09:00:00")
    page.locator("#range-to").fill("09:10:00")
    for status in ("READY", "EXPIRED"):
        srv.custom["GET /api/export/1"] = lambda r: answer(r, {"status": "QUEUED"})
        asked = len(srv.sent("GET /api/export/1"))
        page.get_by_role("button", name="Скачать MP4").click()
        wait("готовность не спрошена", 10, lambda: len(srv.sent("GET /api/export/1")) > asked)
        page.clock.fast_forward("50:00")
        srv.custom["GET /api/export/1"] = lambda r, s=status: answer(
            r, {"status": s, **({"download_url": "/api/export/1/file"} if s == "READY" else {})})
        expect(page.get_by_role("button", name="Скачать MP4")).to_be_enabled(timeout=10_000)
        assert page.get_by_text("слишком долго").count() == 0
        wait("файл не скачан", 5, lambda: downloads == [f"{BASE}/api/export/1/file"])
        assert page.get_by_text("хранится час").count() == (status == "EXPIRED")


def logout_failure(page, srv):
    """сервер не ответил на «Выйти»: страница об этом говорит и остаётся на месте"""
    srv.custom["POST /api/auth/logout"] = lambda r: r.abort()
    page.goto(BASE)
    page.get_by_role("button", name="Выйти").click()
    expect(page.get_by_text("Выйти не получилось")).to_be_visible()
    assert "/login" not in page.url
    del srv.custom["POST /api/auth/logout"]
    page.get_by_role("button", name="Выйти").click()
    page.wait_for_url("**/login")


def events_without_websocket(page, srv):
    """без WebSocket новые события всё равно появляются"""
    page.goto(BASE)
    expect(page.get_by_text("Пока нет событий")).to_be_visible()
    srv.events = [record(1, datetime.now() - timedelta(seconds=30), datetime.now())]
    expect(page.get_by_text("Обнаружено движение")).to_be_visible(timeout=35_000)


def tab(page, name):
    page.goto(f"{BASE}/admin")
    page.get_by_role("button", name=name, exact=True).click()


def only_changed_settings_are_sent(page, srv):
    """сохраняется только то, что изменили"""
    tab(page, "Движение")
    page.get_by_label("Пауза между событиями, сек").fill("25")
    page.get_by_role("button", name="Сохранить").click()
    expect(page.get_by_text("Сохранено")).to_be_visible()
    page.get_by_label("Минимальная длительность события, сек").fill("4")
    page.get_by_role("button", name="Сохранить").click()
    wait("второе сохранение", 5, lambda: len(srv.sent("PATCH /api/admin/settings")) == 2)
    assert srv.sent("PATCH /api/admin/settings") == [{"motion_cooldown_sec": 25}, {"motion_min_event_sec": 4}]


def camera_form(page, srv):
    """форма камеры: пробел не удаляет поток, выключатель не стирает введённое"""
    page.goto(f"{BASE}/admin")
    page.get_by_label("Пароль камеры").fill("новый")
    page.get_by_label("RTSP URL основного потока").fill("  ")
    page.get_by_label("Камера включена").click()
    wait("выключатель", 5, lambda: srv.sent("PATCH /api/camera") == [{"enabled": False}])
    expect(page.get_by_label("Пароль камеры")).to_have_value("новый")
    page.get_by_label("Порт ONVIF").fill("0")
    page.get_by_role("button", name="Сохранить", exact=True).click()
    wait("сохранение", 5, lambda: len(srv.sent("PATCH /api/camera")) == 2)
    # адрес и логин могли сменить с другого устройства, пока страница была открыта
    assert srv.sent("PATCH /api/camera")[1] == {"password": "новый", "onvif_port": 0}, srv.requests


def camera_without_stream(page, srv):
    """камеру пропустили в мастере: «Сохранить» говорит, нашёлся ли поток"""
    srv.camera = {"configured": False, "status": "not_configured"}
    srv.custom["PATCH /api/camera"] = lambda r: answer(r, {"ok": True, "camera_found": False})
    page.goto(f"{BASE}/admin")
    page.get_by_label("IP-адрес").fill("10.0.0.7")
    page.get_by_role("button", name="Сохранить", exact=True).click()
    expect(page.get_by_text("поток камеры найти не удалось")).to_be_visible()
    sent = srv.sent("PATCH /api/camera")[0]
    assert sent == {"ip": "10.0.0.7"}, sent


def rtsp_only_camera(page, srv):
    """камеру, заданную одним RTSP-адресом, можно проверить повторно"""
    srv.camera |= {"ip_address": "", "username": ""}
    page.goto(f"{BASE}/admin")
    expect(page.get_by_role("button", name="Проверить", exact=True)).to_be_enabled()


def video_settings(page, srv):
    """параметры видео: ноль не отправляется, неподтверждённое так и названо"""
    config = {"encoding": "H264", "width": 1920, "height": 1080, "fps": 15, "bitrate_kbps": 2048}
    srv.custom["GET /api/camera/video"] = lambda r: answer(r, {"onvif": True, "config": config})
    srv.custom["PATCH /api/camera/video"] = lambda r: answer(r, {"ok": True, "confirmed": False, "config": config})
    tab(page, "Видео")
    fps = page.get_by_label("FPS")
    fps.fill("")
    page.get_by_role("button", name="Применить на камере").click()
    expect(page.get_by_text("больше нуля")).to_be_visible()
    assert not srv.sent("PATCH /api/camera/video")
    fps.fill("15")
    page.get_by_role("button", name="Применить на камере").click()
    expect(page.get_by_text("подтвердить изменения не смогла")).to_be_visible()


def video_no_limit(page, srv):
    """битрейт без ограничения показан словами, а камере возвращается её же число"""
    config = {"encoding": "H264", "width": 1920, "height": 960, "fps": 30, "bitrate_kbps": 2147483647}
    srv.custom["GET /api/camera/video"] = lambda r: answer(r, {"onvif": True, "config": config})
    srv.custom["PATCH /api/camera/video"] = lambda r: answer(r, {"ok": True, "confirmed": True, "config": config})
    tab(page, "Видео")
    bitrate = page.get_by_label("Битрейт")
    expect(bitrate).to_have_value("")
    expect(bitrate).to_have_attribute("placeholder", "без ограничения")
    bitrate.fill("4000")
    bitrate.fill("")
    page.get_by_role("button", name="Применить на камере").click()
    expect(page.get_by_text("битрейт без ограничения")).to_be_visible()
    assert srv.sent("PATCH /api/camera/video")[0]["bitrate_kbps"] == 2147483647


def tab_recovers(page, srv):
    """вкладка, открытая во время перезапуска сервера, оживает сама"""
    srv.custom["GET /api/admin/users"] = lambda r: answer(r, {"error": "База временно недоступна"}, 503)
    tab(page, "Пользователи")
    expect(page.get_by_text("База временно недоступна")).to_be_visible()
    srv.custom["GET /api/admin/users"] = lambda r: answer(
        r, {"users": [{"id": 1, "username": "admin", "role": "ADMIN", "enabled": True}]})
    expect(page.get_by_text("это вы")).to_be_visible(timeout=10_000)


def events_recover(page, srv):
    """страница событий, открытая во время перезапуска сервера, оживает сама"""
    srv.custom["GET /api/events"] = lambda r: answer(r, {"error": "База временно недоступна"}, 503)
    page.goto(f"{BASE}/events")
    expect(page.get_by_text("База временно недоступна")).to_be_visible()
    assert page.get_by_text("событий нет").count() == 0
    srv.events = [record(1, datetime.now() - timedelta(seconds=30), datetime.now())]
    del srv.custom["GET /api/events"]
    expect(page.get_by_role("link", name="Смотреть")).to_be_visible(timeout=10_000)
    assert page.get_by_text("База временно недоступна").count() == 0


def forget_archive(page, srv):
    """пропавший архив можно убрать из списка"""
    srv.custom["GET /api/storage"] = lambda r: answer(
        r, {"total_bytes": 10**12, "free_bytes": 5 * 10**11, "archive_bytes": 0, "non_archive_bytes": 0,
            "usage_percent": 50, "archive_missing": True, "disk_full": False, "disk_failed": False})
    page.on("dialog", lambda d: d.accept())
    tab(page, "Хранилище")
    page.get_by_role("button", name="Убрать прежний архив из списка").click()
    expect(page.get_by_text("Прежний архив убран")).to_be_visible()
    assert page.get_by_text("Прежних видео на диске нет").count() == 0
    assert len(srv.sent("POST /api/storage/forget")) == 1


def links_survive_another_day(page, srv):
    """второй файл собрался, когда открыт уже другой день: ссылки на обе части на месте"""
    srv.recordings = [record(1, yesterday + timedelta(hours=9), yesterday + timedelta(hours=11)), record(2, midnight, None)]
    two_part_export(srv)
    ready = srv.custom["GET /api/export/2"]
    srv.custom["GET /api/export/2"] = lambda r: answer(r, {"status": "PROCESSING"})
    page.goto(f"{BASE}/archive")
    page.locator("input[type=date]").fill(day(yesterday))
    page.locator("#range-from").fill("09:00:00")
    page.locator("#range-to").fill("09:10:00")
    page.get_by_role("button", name="Скачать MP4").click()
    wait("второй файл не готовится", 15, lambda: srv.sent("GET /api/export/2"))
    page.locator("input[type=date]").fill(day(midnight))
    srv.custom["GET /api/export/2"] = ready
    expect(page.get_by_role("link", name="Часть 2")).to_be_visible(timeout=10_000)
    expect(page.get_by_role("link", name="Часть 1")).to_be_visible()
    expect(page.get_by_text(f"файлов за {yesterday:%d.%m.%Y}")).to_be_visible()


def saved_but_not_reread(page, srv):
    """сохранилось, а обновить список не вышло: это не ошибка сохранения"""
    srv.custom["GET /api/admin/users"] = lambda r: answer(
        r, {"users": [{"id": 1, "username": "admin", "role": "ADMIN", "enabled": True}]})

    def create(route):
        srv.custom["GET /api/admin/users"] = lambda r: answer(r, {"error": "База данных временно недоступна"}, 503)
        answer(route, {"ok": True})
    srv.custom["POST /api/admin/users"] = create
    tab(page, "Пользователи")
    page.get_by_placeholder("Новый пользователь").fill("гость")
    page.get_by_placeholder("Пароль (минимум 8 символов)").fill("password2")
    page.get_by_role("button", name="Создать").click()
    expect(page.get_by_text("Пользователь гость создан. Обновить данные на экране не удалось")).to_be_visible()


def expired_session_on_iphone(page, srv):
    """родной плеер (iPhone): сессия кончилась, открывается страница входа"""
    page.add_init_script("delete window.MediaSource; delete window.ManagedMediaSource; delete window.WebKitMediaSource")
    srv.custom["GET /stream/live/index.m3u8"] = lambda r: answer(r, {}, 401)
    tab(page, "Движение")
    wait("эфир не запрошен", 10, lambda: srv.sent("GET /stream/live/index.m3u8"))
    srv.custom["GET /api/auth/me"] = lambda r: answer(r, {}, 401)
    page.wait_for_url("**/login", timeout=15_000)


SCENARIOS = [midnight_opens_next_day, finished_recording_plays_to_the_end, late_answer_is_ignored,
             new_choice_beats_the_end, lost_copy_continues, lost_copy_is_requested_again, same_moment_after_failure,
             network_loss_on_playlist, event_buttons,
             autoplay_blocked, several_files, sleeping_phone_gets_its_file, logout_failure, events_without_websocket,
             only_changed_settings_are_sent, camera_form, camera_without_stream, rtsp_only_camera, video_settings,
             tab_recovers, events_recover, forget_archive, several_files_of_event, future_interval, failure_names_its_day,
             keyboard_stays_in_the_day, live_error_goes_away, live_never_ends, native_player_retries, expired_session_on_zones,
             double_click_creates_one_user, blank_admin_name, links_survive_another_day, saved_but_not_reread,
             expired_session_on_iphone, video_no_limit]

if __name__ == "__main__":
    only = sys.argv[2:]
    failed = 0
    with tempfile.TemporaryDirectory() as tmp, sync_playwright() as p:
        video = make_video(Path(tmp))
        browser = p.chromium.launch(channel="chrome", args=["--autoplay-policy=no-user-gesture-required"])
        for scenario in SCENARIOS:
            if only and scenario.__name__ not in only:
                continue
            context = browser.new_context(locale="ru-RU", viewport={"width": 390, "height": 900})
            what_page = context.new_page()
            errors = []
            what_page.on("pageerror", lambda e: errors.append(str(e)))
            srv = Server(video)
            context.route("**/api/**", srv.handle)
            context.route("**/stream/**", srv.handle)
            try:
                scenario(what_page, srv)
                assert not errors, errors
                print("PASS ", scenario.__doc__, flush=True)
            except Exception as e:  # noqa: BLE001 — любой сбой сценария это его провал
                failed += 1
                print("FAIL ", scenario.__doc__, flush=True)
                traceback.print_exc(limit=-2)
            context.close()
        browser.close()
    print("ИТОГ:", "всё прошло" if not failed else f"не прошло {failed}")
    sys.exit(1 if failed else 0)

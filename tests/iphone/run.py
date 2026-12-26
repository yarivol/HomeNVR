"""Сайт в мобильном Safari: симулятор iPhone, настоящая система с тестовой камерой.

python tests/iphone/run.py <адрес сайта> <UDID симулятора> <папка для снимков>
"""
import json
import subprocess
import sys
import time
import traceback
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from threading import Thread
from urllib.request import Request, urlopen

from PIL import Image, ImageChops
from selenium import webdriver
from selenium.common.exceptions import WebDriverException
from selenium.webdriver.common.by import By
from selenium.webdriver.safari.options import Options

BASE, UDID, OUT = sys.argv[1], sys.argv[2], Path(sys.argv[3])
OUT.mkdir(parents=True, exist_ok=True)
INFO = """const v = document.querySelector('video');
return v && {t: v.currentTime, paused: v.paused, w: v.videoWidth, h: v.videoHeight, ready: v.readyState, rate: v.playbackRate,
             src: v.currentSrc.slice(0, 80), error: v.error && v.error.message, ended: v.ended, muted: v.muted,
             dur: String(v.duration), text: v.parentElement.innerText}"""
# что происходило с видео: печатается, если шаг не прошёл
WATCH = """if (!window.happened) {
  window.happened = [];
  for (const name of ['play', 'pause', 'ended', 'waiting', 'seeking', 'seeked', 'emptied', 'error', 'click'])
    document.addEventListener(name, (e) => {
      const v = document.querySelector('video');
      window.happened.push(`${new Date().toISOString().slice(14, 21)} ${name}` + (v ? ` ${v.currentTime.toFixed(1)}/${v.duration.toFixed(1)}` : ''));
    }, true);
}"""
failed = 0
driver = None


def simctl(*args):
    return subprocess.run(["xcrun", "simctl", *args], text=True, capture_output=True, timeout=120)


def shot(name):
    simctl("io", UDID, "screenshot", str(OUT / f"{name}.png"))


def video():
    return driver.execute_script(INFO)


def wait(what, sec, fn):
    end = time.time() + sec
    while True:
        try:
            got = fn()
            if got:
                return got
        except Exception as e:  # noqa: BLE001 — страница ещё открывается
            got = e
        if time.time() > end:
            raise AssertionError(f"{what} за {sec} с: {got}, видео {video()}")
        time.sleep(0.5)


def button(text):
    return wait(f"нет кнопки «{text}»", 15, lambda: driver.find_element(
        By.XPATH, f"//*[self::button or self::a][normalize-space()='{text}']"))


def tap(element):
    """Скриптом, а не пальцем: на медленном маке касание Safari принимает за долгое, а то и попадает
    им в соседнее видео"""
    driver.execute_script("arguments[0].scrollIntoView({block: 'center'}); arguments[0].click()", element)


def click(text):
    tap(button(text))


def playing(sec=30):
    """видео идёт: за две секунды время ушло вперёд, а картинка не пустая"""
    def moves():
        start = driver.find_elements(By.XPATH, "//button[normalize-space()='Включить видео']")
        if start:  # нажатие скриптом Safari не считает разрешением включить звук
            print("      Safari ждёт нажатия, прежде чем играть", flush=True)
            tap(start[0])
            driver.execute_script("const v = document.querySelector('video'); if (v.paused) { v.muted = true; v.play() }")
        a = video()
        time.sleep(2)
        b = video()
        return b and a and b["w"] > 0 and b["t"] - a["t"] > 0.8 and b
    return wait("видео не идёт", sec, moves)


def smooth(sec):
    """доля времени, пока видео действительно шло"""
    a, t = video(), time.time()
    while time.time() < t + sec:
        time.sleep(3)  # подолгу молчать нельзя: safaridriver закрывает соединение
        b = video()
    return (b["t"] - a["t"]) / (time.time() - t) / (b["rate"] or 1)


def step(name, fn):
    global failed
    try:
        note = fn()
        print(f"PASS  {name}" + (f" ({note})" if note else ""), flush=True)
    except Exception:  # noqa: BLE001 — любой сбой шага это его провал
        failed += 1
        print(f"FAIL  {name}", flush=True)
        traceback.print_exc(limit=-2)
        sys.stderr.flush()
        try:
            print("      ", " | ".join(driver.execute_script("return window.happened || []")[-40:]), flush=True)
        except Exception:  # noqa: BLE001 — робот мог и отвалиться
            pass
    shot(name.replace(" ", "_").replace("/", "")[:60])


def fill(css, text):
    driver.execute_script("""Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value').set.call(arguments[0], arguments[1]);
        arguments[0].dispatchEvent(new Event('input', {bubbles: true}))""", driver.find_element(By.CSS_SELECTOR, css), text)


def login():
    driver.get(BASE + "/login")
    wait("нет формы входа", 30, lambda: driver.find_element(By.CSS_SELECTOR, "input[type=password]"))
    print(driver.execute_script("return [navigator.userAgent, typeof ManagedMediaSource, typeof MediaSource, "
                                "document.createElement('video').canPlayType('application/vnd.apple.mpegurl')].join(' | ')"))
    fill("input[autocomplete=username]", "admin")
    fill("input[type=password]", "password1")
    click("Войти")
    button("Архив")
    driver.execute_script(WATCH)


def live():
    v = playing(60)
    part = smooth(30)
    assert part > 0.9, f"шло только {part:.0%} времени"
    return f"{v['w']}x{v['h']}, {v['src']}, шло {part:.0%} времени"


class Enter(BaseHTTPRequestHandler):
    """выдаёт обычному Safari вход: cookie у localhost общие для всех портов"""
    def do_GET(self):
        body = json.dumps({"username": "admin", "password": "password1"}).encode()
        with urlopen(Request(BASE + "/api/auth/login", body, {"Content-Type": "application/json"}), timeout=30) as r:
            cookie = r.headers["Set-Cookie"]
        self.send_response(302)
        self.send_header("Set-Cookie", cookie)
        self.send_header("Location", BASE + "/")
        self.end_headers()


def picture_moves(name, sec):
    """на экране что-то движется: в кадре тестовой камеры ездит красный квадрат"""
    end = time.time() + sec
    while time.time() < end:
        shot(name)
        a = Image.open(OUT / f"{name}.png").convert("RGB")
        time.sleep(3)
        shot(name + "_2")
        b = Image.open(OUT / f"{name}_2.png").convert("RGB")
        # часы наверху и адресная строка внизу не в счёт
        box = (0, a.height // 12, a.width, a.height * 2 // 3)
        diff = ImageChops.difference(a.crop(box), b.crop(box)).convert("L").point(lambda v: 255 * (v > 60))
        if diff.histogram()[255] > a.width * a.height // 500:
            return
    raise AssertionError(f"картинка стоит {sec} с")


def background():
    """отдельно от робота: его сеанс Safari закрывает, когда уходит с экрана"""
    server = HTTPServer(("127.0.0.1", 8099), Enter)
    Thread(target=server.serve_forever, daemon=True).start()
    simctl("openurl", UDID, "http://localhost:8099/")
    picture_moves("обычный_Safari", 120)
    simctl("launch", UDID, "com.apple.Preferences")
    time.sleep(60)
    shot("свёрнуто")
    simctl("launch", UDID, "com.apple.mobilesafari")
    picture_moves("вернулись", 60)
    server.shutdown()


def network():
    subprocess.run(["pkill", "-STOP", "cloudflared"], check=True)
    time.sleep(25)
    subprocess.run(["pkill", "-CONT", "cloudflared"], check=True)
    v = playing(60)
    return f"длина {v['dur']}"


def event():
    tap(wait("нет событий", 60, lambda: driver.find_element(By.CSS_SELECTOR, "a[href^='/archive?at=']")))
    v = playing(60)
    return f"{v['w']}x{v['h']}, длина {v['dur']}, {v['src']}"


def position():
    return driver.find_element(By.CSS_SELECTOR, "[role=slider]").get_attribute("aria-valuetext")


def seconds(hms):
    h, m, s = map(int, hms.split(":"))
    return h * 3600 + m * 60 + s


def rewind():
    before = seconds(position())
    click("-30 с")
    time.sleep(3)
    playing(45)
    after = seconds(position())
    assert -31 < after - before < 0, f"{before} -> {after}"
    return f"{after - before} с"


def speed():
    driver.execute_script("""const s = document.querySelector('select[aria-label=Скорость]');
        Object.getOwnPropertyDescriptor(HTMLSelectElement.prototype, 'value').set.call(s, '4');
        s.dispatchEvent(new Event('change', {bubbles: true}))""")
    playing(30)
    a, t = video(), time.time()
    time.sleep(6)
    b = video()
    speed_now = (b["t"] - a["t"]) / (time.time() - t)
    assert b["ended"] or speed_now > 2.5, f"скорость {speed_now:.1f}"
    return f"{speed_now:.1f}x"


def timeline():
    slider = driver.find_element(By.CSS_SELECTOR, "[role=slider]")
    driver.execute_script("arguments[0].scrollIntoView({block:'center'})", slider)
    click("Предыдущее событие")
    playing(60)
    return position()


def native():
    """старые iPhone: Media Source нет, играет сам Safari"""
    driver.execute_script("delete window.ManagedMediaSource; delete window.MediaSource; delete window.WebKitMediaSource")
    click("Назад")
    v = playing(60)
    assert v["src"].endswith(".m3u8"), v["src"]
    part = smooth(30)
    assert part > 0.9, f"шло только {part:.0%} времени"
    return f"эфир {v['w']}x{v['h']}, шло {part:.0%} времени"


def pages():
    for path, text in (("/events", "События"), ("/admin", "Настройки")):
        driver.get(BASE + path)
        wait(f"не открылась {path}", 30, lambda: text in driver.find_element(By.TAG_NAME, "h1").text)
        wide = driver.execute_script("return document.documentElement.scrollWidth - document.documentElement.clientWidth")
        shot("страница" + path.replace("/", "_"))
        assert wide <= 0, f"{path} шире экрана на {wide}"
    for tab in ("Видео", "Запись", "Движение", "Хранилище", "Пользователи", "Система", "Логи"):
        click(tab)
        time.sleep(3)
        wide = driver.execute_script("return document.documentElement.scrollWidth - document.documentElement.clientWidth")
        shot("настройки_" + tab)
        assert wide <= 0, f"вкладка {tab} шире экрана на {wide}"


options = Options()
for key, value in {"platformName": "iOS", "safari:useSimulator": True, "safari:deviceUDID": UDID}.items():
    options.set_capability(key, value)
for attempt in range(4):
    try:
        driver = webdriver.Safari(options=options)
        break
    except WebDriverException as e:  # симулятор только загрузился и ещё занят
        print("Safari не ответил:", str(e)[:200], flush=True)
        shot(f"нет_Safari_{attempt}")
        if attempt == 3:
            sys.exit(1)
driver.set_page_load_timeout(60)
try:
    step("вход", login)
    if failed:
        sys.exit(1)
    step("живое видео", live)
    step("связь пропала и вернулась", network)
    step("видео события в архиве", event)
    step("назад на 30 секунд", rewind)
    step("скорость 4x", speed)
    step("предыдущее событие", timeline)
    step("живое видео без Media Source", native)
    step("связь пропала и вернулась без Media Source", network)
    step("архив без Media Source", event)
    step("перемотка без Media Source", rewind)
    step("скорость без Media Source", speed)
    step("остальные страницы", pages)
finally:
    driver.quit()
step("вернулись из другого приложения", background)
print("ИТОГ:", "всё прошло" if not failed else f"не прошло {failed}")
sys.exit(1 if failed else 0)

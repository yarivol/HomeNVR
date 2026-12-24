"use client";

// Главная страница (ТЗ §11): live preview, статус камеры, последние события.
import HlsPlayer from "@/components/HlsPlayer";
import { PageSkeleton } from "@/components/Skeleton";
import { apiJson } from "@/lib/api";
import { unplayableText } from "@/lib/cameraTest";
import { hm, localDay } from "@/lib/time";
import type { CameraInfo, MotionEvent } from "@/lib/types";
import { useAuth, clearAuthCache } from "@/lib/useAuth";
import Link from "next/link";
import { useRouter } from "next/navigation";
import { useEffect, useState } from "react";

const REFRESH_MS = 30_000;

function cameraStatus(c: CameraInfo): { text: string; color: "green" | "red" | "gray" } {
  if (!c.configured) return { text: "Камера не настроена", color: "gray" };
  if (c.enabled === false) return { text: "Камера выключена в настройках", color: "gray" };
  if (c.status === "connected") return { text: "Подключена", color: "green" };
  if (c.key_changed) return { text: "Ключ шифрования сменился, введите пароль камеры в настройках заново", color: "red" };
  if (c.rejected) return { text: "Камера не принимает логин или пароль, проверьте их в настройках", color: "red" };
  if (c.status === "reconnecting") return { text: "Переподключение…", color: "red" };
  return { text: "Камера недоступна", color: "red" };
}

const TEXT_COLOR = { green: "text-green-700", red: "text-red-600", gray: "text-neutral-500" };
const DOT_COLOR = { green: "animate-pulse-soft bg-green-600", red: "bg-red-600", gray: "bg-neutral-400" };

// Кэш последних данных между SPA-переходами: при возврате на главную
// показываем их мгновенно (без «прыжка» пустое→полное), затем тихо обновляем.
let cachedCamera: CameraInfo | null = null;
let cachedEvents: MotionEvent[] = [];
let firstMountDone = false;

export default function HomePage() {
  const { user, loading, offline } = useAuth();
  const router = useRouter();
  const [camera, setCamera] = useState<CameraInfo | null>(cachedCamera);
  const [events, setEvents] = useState<MotionEvent[]>(cachedEvents);
  const [archiveMissing, setArchiveMissing] = useState(false);
  const [diskFull, setDiskFull] = useState(false);
  const [diskFailed, setDiskFailed] = useState(false);
  const [logoutError, setLogoutError] = useState("");
  const [eventsLoaded, setEventsLoaded] = useState(cachedEvents.length > 0);
  // анимация появления — только при самом первом заходе, не при возвратах
  const [animate] = useState(!firstMountDone);

  useEffect(() => {
    if (!user) return;
    firstMountDone = true;
    const loadCamera = () =>
      apiJson<CameraInfo>("/api/camera")
        .then((c) => { cachedCamera = c; setCamera(c); })
        .catch(() => {});
    const loadEvents = () =>
      apiJson<{ events: MotionEvent[] }>("/api/events")
        .then((r) => {
          cachedEvents = r.events.slice(0, 5);
          setEvents(cachedEvents);
        })
        .catch(() => {})
        .finally(() => setEventsLoaded(true));
    const loadStorage = () =>
      apiJson<{ archive_missing: boolean; disk_full: boolean; disk_failed: boolean }>("/api/storage")
        .then((s) => {
          setArchiveMissing(s.archive_missing);
          setDiskFull(s.disk_full);
          setDiskFailed(s.disk_failed);
        })
        .catch(() => {});
    loadCamera();
    loadEvents();
    loadStorage();
    // подстраховка на случай, если WebSocket не проходит через чужой прокси
    const poll = setInterval(() => {
      loadCamera();
      loadEvents();
      loadStorage();
    }, REFRESH_MS);

    // realtime-обновления через WebSocket (ТЗ §41), с автореконнектом —
    // backend может перезапуститься, соединение надо поднимать заново
    let ws: WebSocket | null = null;
    let closed = false;
    let retry: ReturnType<typeof setTimeout> | null = null;
    const connect = () => {
      if (closed) return;
      const proto = location.protocol === "https:" ? "wss" : "ws";
      ws = new WebSocket(`${proto}://${location.host}/ws`);
      // пока связи не было, события могли пройти мимо
      ws.onopen = () => {
        loadCamera();
        loadEvents();
        loadStorage();
      };
      ws.onmessage = (msg) => {
        try {
          const { event } = JSON.parse(msg.data);
          if (event.startsWith("camera.")) loadCamera();
          if (event === "motion.ended") loadEvents();
          if (event === "recording.error" || event === "recording.started") loadStorage();
        } catch {}
      };
      ws.onclose = () => {
        if (!closed) retry = setTimeout(connect, 5000);
      };
    };
    connect();
    return () => {
      closed = true;
      clearInterval(poll);
      if (retry) clearTimeout(retry);
      ws?.close();
    };
  }, [user]);

  if (loading || !user) return <PageSkeleton offline={offline} />;

  async function logout() {
    setLogoutError("");
    try {
      await apiJson("/api/auth/logout", { method: "POST" });
    } catch (e) {
      // вход остался в силе, и делать вид, что человек вышел, нельзя
      setLogoutError(`Выйти не получилось. ${e instanceof Error ? e.message : ""}`);
      return;
    }
    clearAuthCache();
    cachedCamera = null;
    cachedEvents = [];
    router.replace("/login");
  }

  const status = camera && cameraStatus(camera);
  const today = localDay();
  const eventTime = (iso: string) => {
    const d = new Date(iso);
    const time = hm(d.getTime());
    return localDay(d) === today
      ? time
      : `${d.toLocaleDateString("ru-RU", { day: "numeric", month: "long" })}, ${time}`;
  };

  return (
    <main className={(animate ? "animate-page " : "") + "mx-auto flex min-h-screen w-full max-w-2xl flex-col gap-6 p-4 pb-10"}>
      <header className="flex items-center justify-between pt-2">
        <h1 className="text-2xl font-semibold">{camera?.name ?? "Камера"}</h1>
        <button onClick={logout} className="text-neutral-500 active:opacity-60">
          Выйти
        </button>
      </header>
      {logoutError && <p role="alert" className="text-sm text-red-600">{logoutError}</p>}

      {status ? (
        <p className={`flex items-center gap-2 text-sm ${TEXT_COLOR[status.color]}`}>
          <span className={`shrink-0 inline-block h-2 w-2 rounded-full ${DOT_COLOR[status.color]}`} />
          {status.text}
        </p>
      ) : (
        <div className="skeleton h-5 w-32 rounded" />
      )}

      {archiveMissing && (
        <p role="alert" className="text-sm text-red-600">
          Диск с архивом не найден. Новые видео сохраняются на другой диск, прежние пока не откроются.
        </p>
      )}

      {diskFull && (
        <p role="alert" className="text-sm text-red-600">
          На диске кончилось место, запись остановлена. Освободите его
          {user.role === "ADMIN" ? " или включите в настройках удаление старых записей." : "."}
        </p>
      )}

      {diskFailed && (
        <p role="alert" className="text-sm text-red-600">
          Видео не записывается: диск с архивом не принимает файлы. Проверьте, исправен ли он.
        </p>
      )}

      {!camera ? (
        <div className="skeleton aspect-video rounded-2xl" />
      ) : camera.configured && camera.enabled !== false && camera.status === "connected" && !camera.unplayable_codec ? (
        <HlsPlayer src="/stream/live/index.m3u8" live />
      ) : (
        <div className="flex aspect-video flex-col items-center justify-center gap-2 rounded-2xl bg-neutral-200 p-6 text-center text-neutral-500">
          <span>{camera.unplayable_codec ? unplayableText(camera.unplayable_codec) : status?.text}</span>
          {!camera.configured && user.role === "ADMIN" && (
            <Link href="/admin" className="text-neutral-900 underline underline-offset-2">Настроить камеру</Link>
          )}
        </div>
      )}

      <nav className="grid grid-cols-2 gap-3">
        <Link href="/archive"
          className="card-hover rounded-2xl bg-white py-4 text-center text-lg shadow-sm active:opacity-70">
          Архив
        </Link>
        <Link href="/events"
          className="card-hover rounded-2xl bg-white py-4 text-center text-lg shadow-sm active:opacity-70">
          События
        </Link>
        {user.role === "ADMIN" && (
          <Link href="/admin"
            className="card-hover col-span-2 rounded-2xl bg-neutral-900 py-4 text-center text-lg text-white active:opacity-80">
            Настройки
          </Link>
        )}
      </nav>

      <section>
        <h2 className="mb-2 text-lg font-medium">События</h2>
        {!eventsLoaded ? (
          // скелетоны фиксированной высоты — контент не прыгает при загрузке
          <ul className="flex flex-col gap-2">
            {[0, 1, 2].map((i) => (
              <li key={i} className="flex items-center gap-3 rounded-xl bg-white p-3 shadow-sm">
                <div className="h-12 w-20 animate-pulse-soft rounded-lg bg-neutral-200" />
                <div className="h-4 w-40 animate-pulse-soft rounded bg-neutral-200" />
              </li>
            ))}
          </ul>
        ) : events.length === 0 ? (
          <p className="text-neutral-400">Пока нет событий</p>
        ) : (
          <ul className="flex flex-col gap-2">
            {events.map((e, i) => (
              <li key={e.id}
                style={animate ? { animationDelay: `${i * 60}ms` } : undefined}
                className={animate ? "animate-page" : ""}>
                <Link href={`/archive?at=${encodeURIComponent(e.started_at)}`}
                  className="flex items-center gap-3 rounded-xl bg-white p-3 shadow-sm active:opacity-70">
                  {e.thumbnail ? (
                    // eslint-disable-next-line @next/next/no-img-element
                    <img src={e.thumbnail} alt="" className="h-12 w-20 rounded-lg object-cover" />
                  ) : (
                    <div className="h-12 w-20 rounded-lg bg-neutral-200" />
                  )}
                  <span className="tabular-nums">{eventTime(e.started_at)}</span>
                  <span className="text-neutral-500">Обнаружено движение</span>
                </Link>
              </li>
            ))}
          </ul>
        )}
      </section>
    </main>
  );
}

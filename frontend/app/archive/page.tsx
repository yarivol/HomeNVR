"use client";

// Архив (ТЗ §13-15): день → шкала времени → просмотр с любого момента и скачивание MP4.
import DayPicker from "@/components/DayPicker";
import HlsPlayer from "@/components/HlsPlayer";
import { PageSkeleton } from "@/components/Skeleton";
import Timeline, { type Span } from "@/components/Timeline";
import { apiJson } from "@/lib/api";
import { downloadRange } from "@/lib/download";
import { DAY, HOUR, MIN, dayBounds, hms, localDay, timeOfDay } from "@/lib/time";
import type { MotionEvent, Recording } from "@/lib/types";
import { useAuth } from "@/lib/useAuth";
import Link from "next/link";
import { useCallback, useEffect, useMemo, useRef, useState } from "react";

// Просмотр идёт кусками: backend собирает плейлист из копии видео, готовить
// сразу сутки долго и дорого. Следующий кусок запрашивается сам
const CHUNK = 10 * MIN;
const EVENT_LEAD = 5_000; // с каким запасом до события начинать просмотр
const REFRESH = 30_000;
const LIVE_EDGE = 20_000;
const SPEEDS = [0.5, 1, 2, 4, 8];
const ZOOMS = [24, 6, 1];

interface Part {
  at: number; // реальное время, мс
  offset: number; // секунда плеера
  duration: number;
}
interface Session {
  url: string;
  parts: Part[];
  start: number; // откуда просили; само видео начинается с опорного кадра, чуть раньше
  end: number;
}

const btn =
  "transition-soft rounded-lg bg-white px-3 py-2 text-sm shadow-sm active:opacity-70 disabled:opacity-40";
const chip = (on: boolean) =>
  "transition-soft rounded-lg px-3 py-2 text-sm active:opacity-70 " +
  (on ? "bg-neutral-900 text-white" : "bg-white shadow-sm");

const toTimeInput = (ms: number | null) => (ms === null ? "" : hms(ms));

// сплошные отрезки записи: соседние сегменты склеиваем
function toSpans(recordings: Recording[]): Span[] {
  const out: Span[] = [];
  for (const r of recordings) {
    const from = Date.parse(r.started_at);
    const to = r.ended_at ? Date.parse(r.ended_at) : Date.now();
    const last = out[out.length - 1];
    if (last && from - last.to < 3000) last.to = Math.max(last.to, to);
    else out.push({ from, to });
  }
  return out;
}

export default function ArchivePage() {
  const { user, loading, offline } = useAuth();
  const [day, setDay] = useState("");
  const [recordings, setRecordings] = useState<Recording[] | null>(null);
  const [events, setEvents] = useState<MotionEvent[]>([]);
  const [loadError, setLoadError] = useState("");
  const [zoom, setZoom] = useState(24);
  const [view, setViewFrom] = useState(0);
  const [session, setSession] = useState<Session | null>(null);
  const [position, setPosition] = useState<number | null>(null);
  const [preparing, setPreparing] = useState(false);
  const [message, setMessage] = useState("");
  const [rate, setRate] = useState(1);
  const [range, setRange] = useState<{ from: number | null; to: number | null }>({ from: null, to: null });
  const [exporting, setExporting] = useState(false);
  const [files, setFiles] = useState<{ day: string; urls: string[] }>({ day: "", urls: [] });
  const videoRef = useRef<HTMLVideoElement | null>(null);
  const requestRef = useRef(0); // номер последнего запроса просмотра: поздние ответы отбрасываем
  const busyRef = useRef<Promise<unknown> | null>(null); // видео, которое сервер сейчас готовит
  const pendingRef = useRef<number | null>(null); // с какого момента играть, когда загрузится день
  const dayRef = useRef(day);
  dayRef.current = day;
  const failedRef = useRef(false); // копия видео на сервере уже не откроется

  // /archive?at=<ISO> — переход от события. Параметр читаем один раз и убираем
  // из адреса, иначе он «перебивал» бы выбор другой даты
  const initRef = useRef(false);
  useEffect(() => {
    if (initRef.current) return;
    initRef.current = true;
    const at = Date.parse(new URLSearchParams(window.location.search).get("at") ?? "");
    if (at) {
      pendingRef.current = at - EVENT_LEAD;
      window.history.replaceState(null, "", "/archive");
      setZoom(1);
    }
    setDay(localDay(at ? new Date(at) : new Date()));
  }, []);

  const bounds = useMemo(() => (day ? dayBounds(day) : null), [day]);

  const load = useCallback(async () => {
    if (!bounds) return null;
    const q = `from=${bounds.from}&to=${bounds.to}`;
    const [r, e] = await Promise.all([
      apiJson<{ recordings: Recording[] }>(`/api/recordings?${q}`),
      apiJson<{ events: MotionEvent[] }>(`/api/events?${q}`),
    ]);
    return { recordings: r.recordings, events: e.events };
  }, [bounds]);

  const recorded = useMemo(() => toSpans(recordings ?? []), [recordings]);

  const eventSpans = useMemo(
    () =>
      events
        .map((e) => ({ from: Date.parse(e.started_at), to: Date.parse(e.ended_at ?? e.started_at) + 1 }))
        .sort((a, b) => a.from - b.from),
    [events]
  );

  const play = useCallback(async (from: number, spans: Span[]) => {
    if (!bounds) return;
    const span = spans.find((s) => s.to > from + 500);
    if (!span) {
      setMessage("Дальше записи нет");
      return;
    }
    const start = Math.max(from, span.from);
    // по полуночи обрезаем: дальше уже другой день, со своей датой и событиями
    const end = Math.min(start + CHUNK, Date.now(), bounds.to);
    const request = ++requestRef.current;
    setMessage("");
    setPreparing(true);
    setPosition(start);
    // по шкале кликают несколько раз подряд, а сервер копирует видео на каждый запрос:
    // дожидаемся начатого и просим только последнее место
    while (busyRef.current) {
      await busyRef.current.catch(() => {});
      if (request !== requestRef.current) return;
    }
    try {
      const job = apiJson<{ url: string; parts: Part[]; next?: number }>("/api/archive/session", {
        method: "POST",
        body: JSON.stringify({ start: new Date(start).toISOString(), end: new Date(end).toISOString() }),
      });
      busyRef.current = job;
      const res = await job.finally(() => (busyRef.current = null));
      if (request === requestRef.current) {
        failedRef.current = false;
        setSession({ ...res, start, end: res.next ?? end });
      }
    } catch (err) {
      if (request === requestRef.current) setMessage(err instanceof Error ? err.message : "Ошибка");
    } finally {
      if (request === requestRef.current) setPreparing(false);
    }
  }, [bounds]);

  useEffect(() => {
    if (!user || !bounds) return;
    let alive = true;
    requestRef.current++;
    setRecordings(null);
    setEvents([]);
    setSession(null);
    setPosition(null);
    setPreparing(false);
    setMessage("");
    setLoadError("");
    setRange({ from: null, to: null });
    const target = pendingRef.current;
    setViewFrom(target ? Math.floor(target / HOUR) * HOUR : bounds.from);

    let retry: ReturnType<typeof setTimeout> | undefined;
    const refresh = (first: boolean) =>
      load()
        .then((d) => {
          if (!alive || !d) return;
          setLoadError("");
          setRecordings(d.recordings);
          setEvents(d.events);
          if (first) pendingRef.current = null;
          if (first && target) {
            play(target, toSpans(d.recordings));
          }
        })
        .catch((e) => {
          if (!alive || !first) return;
          setLoadError(e instanceof Error ? e.message : "Ошибка загрузки");
          retry = setTimeout(() => refresh(true), 5000);
        });
    refresh(true);
    // сегодняшний день растёт на глазах
    const timer = Date.now() < bounds.to ? setInterval(() => refresh(false), REFRESH) : undefined;
    return () => {
      alive = false;
      clearInterval(timer);
      clearTimeout(retry);
    };
  }, [user, bounds, load, play]);

  if (loading || !user || !bounds) return <PageSkeleton offline={offline} />;

  const clampView = (from: number, hours: number) =>
    hours === 24 ? bounds.from : Math.min(Math.max(from, bounds.from), bounds.to - hours * HOUR);
  const viewFrom = clampView(view, zoom);
  const viewTo = zoom === 24 ? bounds.to : viewFrom + zoom * HOUR;

  function changeZoom(hours: number) {
    const now = Date.now();
    const center =
      position ?? (now < bounds!.to ? now : recorded[0]?.from ?? bounds!.from + DAY / 2);
    // ровные границы, чтобы подписи шкалы были круглыми
    const from = Math.floor((center - (hours * HOUR) / 2) / (10 * MIN)) * (10 * MIN);
    setZoom(hours);
    setViewFrom(clampView(from, hours));
  }

  function follow(ms: number) {
    setPosition(ms);
    if (zoom < 24 && ms > viewTo && ms < bounds!.to) setViewFrom(clampView(viewFrom + zoom * HOUR, zoom));
  }

  function onTime(sec: number) {
    if (!session || preparing) return;
    const part = [...session.parts].reverse().find((p) => p.offset <= sec) ?? session.parts[0];
    if (part) follow(part.at + (sec - part.offset) * 1000);
  }

  // Момент из другого дня: открываем тот день и играем с этого места
  function openOtherDay(ms: number) {
    pendingRef.current = ms;
    setDay(localDay(new Date(ms)));
  }

  function seek(ms: number) {
    if (ms > Date.now()) {
      setMessage("Это время ещё не наступило");
      return;
    }
    if (ms < bounds!.from || ms >= bounds!.to) return openOtherDay(ms);
    // внутри загруженного куска перематываем сразу, без нового запроса
    const part = session?.parts.find((p) => ms >= p.at && ms < p.at + p.duration * 1000);
    if (part && videoRef.current && !preparing && !failedRef.current) {
      requestRef.current++; // продолжение, которое ждёт свежего списка записей, уже не нужно
      const video = videoRef.current;
      const ended = video.ended;
      video.currentTime = part.offset + (ms - part.at) / 1000;
      if (ended) video.play().catch(() => {}); // доигранное видео само с места не тронется
      setPosition(ms);
      setMessage("");
      return;
    }
    play(ms, recorded);
  }

  // кусок доигран: пока смотрели, запись шла дальше, поэтому список берём свежий
  async function playNext(from: number) {
    if (from > bounds!.to - 1000 && Date.now() >= bounds!.to) return openOtherDay(bounds!.to);
    const request = requestRef.current;
    const fresh = await load().catch(() => null);
    // пока ждали ответа, выбрали другое время или день
    if (request !== requestRef.current) return;
    if (!fresh) return play(from, recorded);
    setRecordings(fresh.recordings);
    setEvents(fresh.events);
    const spans = toSpans(fresh.recordings);
    // догнали эфир: иначе плеер крутил бы кусочки по паре секунд. У законченной записи
    // последние секунды доигрываем
    const last = spans[spans.length - 1];
    const recording = fresh.recordings.some((r) => !r.ended_at);
    if (recording && last && from >= last.from && last.to - from < LIVE_EDGE) {
      setMessage("Запись досмотрена до текущего момента");
      return;
    }
    play(from, spans);
  }

  function jumpEvent(dir: 1 | -1) {
    // Событие, которое сейчас на экране или было последним: просмотр начинаем с запасом, и
    // без его учёта «следующее» вечно возвращало бы к тому же самому
    let current = -1;
    eventSpans.forEach((e, i) => {
      if (position !== null && e.from - EVENT_LEAD <= position + 1000) current = i;
    });
    const over = current >= 0 && position! > eventSpans[current].to + EVENT_LEAD;
    const index =
      dir > 0 ? current + 1 : position === null ? eventSpans.length - 1 : over ? current : current - 1;
    const event = eventSpans[index];
    if (!event) {
      setMessage(dir > 0 ? "Дальше событий нет" : "Раньше событий нет");
      return;
    }
    const next = Math.max(event.from - EVENT_LEAD, bounds!.from);
    if (zoom < 24 && (next < viewFrom || next > viewTo))
      setViewFrom(clampView(Math.floor(next / HOUR) * HOUR, zoom));
    seek(next);
  }

  async function download() {
    if (range.from === null || range.to === null) return;
    setExporting(true);
    setMessage("");
    setFiles({ day, urls: [] });
    try {
      await downloadRange(range.from, range.to, (url) => setFiles((f) => ({ day, urls: [...f.urls, url] })));
    } catch (err) {
      const text = err instanceof Error ? err.message : "Ошибка";
      // пока файл готовился, могли открыть другой день
      setMessage(day === dayRef.current ? text : `Скачивание за ${day.split("-").reverse().join(".")}: ${text}`);
    } finally {
      setExporting(false);
    }
  }

  const rangeOk = range.from !== null && range.to !== null && range.to > range.from;
  const selection = rangeOk ? { from: range.from!, to: range.to! } : null;

  return (
    <main className="animate-page mx-auto flex min-h-screen w-full max-w-2xl flex-col gap-4 p-4 pb-10">
      <header className="flex items-center justify-between pt-2">
        <h1 className="text-2xl font-semibold">Архив</h1>
        <Link href="/" className="transition-soft text-neutral-500 active:opacity-60">Назад</Link>
      </header>

      <DayPicker day={day} onChange={setDay} />

      {session ? (
        <HlsPlayer
          src={session.url}
          rate={rate}
          startAt={Math.max(0, (session.start - session.parts[0].at) / 1000)}
          videoRef={videoRef}
          onTime={onTime}
          // пока готовится место, которое выбрали только что, прежнее видео ничего не решает
          onEnded={() => !preparing && playNext(session.end)}
          onFail={() => (failedRef.current = true)}
          onLost={() => {
            failedRef.current = true;
            if (!preparing) play(position ?? session.start, recorded);
          }}
        />
      ) : (
        <div className="flex aspect-video items-center justify-center rounded-2xl bg-neutral-200 p-6 text-center text-neutral-500">
          {preparing ? "Готовим видео…" : "Нажмите на шкалу, чтобы посмотреть запись"}
        </div>
      )}

      <div className="flex flex-wrap items-center gap-2">
        <span className="mr-auto text-lg font-medium tabular-nums">
          {position === null ? "--:--:--" : hms(position)}
          {preparing && session && <span className="ml-2 text-sm font-normal text-neutral-500">Загрузка…</span>}
        </span>
        <button className={btn} disabled={position === null} onClick={() => seek(position! - 30_000)}>-30 с</button>
        <button className={btn} disabled={position === null} onClick={() => seek(position! + 30_000)}>+30 с</button>
        <select
          aria-label="Скорость"
          value={rate}
          onChange={(e) => setRate(Number(e.target.value))}
          className="rounded-lg bg-white px-3 py-2 text-sm shadow-sm"
        >
          {SPEEDS.map((s) => (
            <option key={s} value={s}>{s}x</option>
          ))}
        </select>
      </div>

      {message && <p role="status" className="animate-fade text-sm text-red-600">{message}</p>}

      {loadError ? (
        <p className="text-sm text-red-600">{loadError}</p>
      ) : recordings === null ? (
        <div className="skeleton h-[84px] rounded-xl" aria-busy="true" aria-label="Загрузка" />
      ) : (
        <Timeline
          from={viewFrom}
          to={viewTo}
          recorded={recorded}
          events={eventSpans}
          selection={selection}
          position={position}
          onSeek={seek}
        />
      )}

      <div className="flex flex-wrap items-center gap-2">
        {ZOOMS.map((h) => (
          <button key={h} className={chip(zoom === h)} aria-pressed={zoom === h} onClick={() => changeZoom(h)}>
            {h} ч
          </button>
        ))}
        {zoom < 24 && (
          <>
            <button className={btn} disabled={viewFrom <= bounds.from}
              onClick={() => setViewFrom(clampView(viewFrom - zoom * HOUR, zoom))}>
              Левее
            </button>
            <button className={btn} disabled={viewTo >= bounds.to}
              onClick={() => setViewFrom(clampView(viewFrom + zoom * HOUR, zoom))}>
              Правее
            </button>
          </>
        )}
      </div>

      {recordings !== null && !loadError && (
        <p className="text-sm text-neutral-500">
          {recorded.length === 0
            ? "За этот день записей нет."
            : `Серым отмечена запись, жёлтым движение. Событий за день: ${eventSpans.length}.`}
        </p>
      )}

      {eventSpans.length > 0 && (
        <div className="flex gap-2">
          <button className={btn} onClick={() => jumpEvent(-1)}>Предыдущее событие</button>
          <button className={btn} onClick={() => jumpEvent(1)}>Следующее событие</button>
        </div>
      )}

      {recorded.length > 0 && (
        <section className="flex flex-col gap-3 rounded-2xl bg-white p-4 shadow-sm">
          <h2 className="font-medium">Скачать фрагмент</h2>
          <div className="grid grid-cols-2 gap-3">
            {(["from", "to"] as const).map((k) => (
              <div key={k} className="flex flex-col gap-1">
                <label htmlFor={`range-${k}`} className="text-sm text-neutral-500">
                  {k === "from" ? "Начало" : "Конец"}
                </label>
                <input
                  id={`range-${k}`}
                  type="time"
                  step={1}
                  value={toTimeInput(range[k])}
                  onChange={(e) => setRange((r) => ({ ...r, [k]: timeOfDay(day, e.target.value) }))}
                  className="rounded-xl border border-neutral-200 bg-white px-3 py-2"
                />
                <button
                  className="self-start text-sm text-neutral-600 underline underline-offset-2 disabled:opacity-40"
                  disabled={position === null}
                  onClick={() => setRange((r) => ({ ...r, [k]: Math.floor(position! / 1000) * 1000 }))}
                >
                  Взять текущий момент
                </button>
              </div>
            ))}
          </div>
          <button
            onClick={download}
            disabled={!rangeOk || exporting}
            className="transition-soft rounded-xl bg-neutral-900 py-3 text-white hover:bg-neutral-700 active:opacity-80 disabled:opacity-40"
          >
            {exporting ? "Готовим файл…" : "Скачать MP4"}
          </button>
          {files.urls.length > 1 && (
            // второй файл подряд браузер мог и не сохранить
            <p className="flex flex-wrap gap-x-4 gap-y-1 text-sm text-neutral-600">
              Камера меняла формат видео, поэтому файлов за {files.day.split("-").reverse().join(".")} несколько:
              {files.urls.map((url, i) => (
                <a key={url} href={url} download className="underline underline-offset-2">Часть {i + 1}</a>
              ))}
            </p>
          )}
        </section>
      )}
    </main>
  );
}

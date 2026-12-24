"use client";

// События движения (ТЗ §24): список за день, просмотр и скачивание момента.
import DayPicker from "@/components/DayPicker";
import { PageSkeleton, SkeletonRows } from "@/components/Skeleton";
import { apiJson } from "@/lib/api";
import { downloadRange } from "@/lib/download";
import { dayBounds, hms, localDay } from "@/lib/time";
import type { MotionEvent } from "@/lib/types";
import { useAuth } from "@/lib/useAuth";
import Link from "next/link";
import { useEffect, useState } from "react";

const PAD = 10_000; // запас до и после события в скачанном файле
const RETRY_MS = 5000;

function seconds(e: MotionEvent): number {
  return e.ended_at ? Math.max(1, Math.round((Date.parse(e.ended_at) - Date.parse(e.started_at)) / 1000)) : 0;
}

export default function EventsPage() {
  const { user, loading, offline } = useAuth();
  const [day, setDay] = useState(() => localDay());
  const [events, setEvents] = useState<MotionEvent[] | null>(null);
  const [error, setError] = useState("");
  const [exporting, setExporting] = useState<number | null>(null);

  useEffect(() => {
    if (!user) return;
    let alive = true; // ответ по прошлой дате не должен затереть новую
    let retry: ReturnType<typeof setTimeout> | undefined;
    setEvents(null);
    setError("");
    const { from, to } = dayBounds(day);
    // База или сервер перезапускаются за секунды, поэтому после ошибки пробуем снова
    const load = () =>
      apiJson<{ events: MotionEvent[] }>(`/api/events?from=${from}&to=${to}`)
        .then((r) => {
          if (!alive) return;
          setEvents(r.events);
          setError("");
        })
        .catch((e) => {
          if (!alive) return;
          setError(e instanceof Error ? e.message : "Ошибка загрузки");
          retry = setTimeout(load, RETRY_MS);
        });
    load();
    return () => {
      alive = false;
      clearTimeout(retry);
    };
  }, [user, day]);

  if (loading || !user) return <PageSkeleton offline={offline} />;

  async function download(e: MotionEvent) {
    setExporting(e.id);
    setError("");
    try {
      await downloadRange(Date.parse(e.started_at) - PAD, Date.parse(e.ended_at ?? e.started_at) + PAD);
    } catch (err) {
      setError(err instanceof Error ? err.message : "Ошибка");
    } finally {
      setExporting(null);
    }
  }

  return (
    <main className="animate-page mx-auto flex min-h-screen w-full max-w-2xl flex-col gap-4 p-4 pb-10">
      <header className="flex items-center justify-between pt-2">
        <h1 className="text-2xl font-semibold">События</h1>
        <Link href="/" className="transition-soft text-neutral-500 active:opacity-60">Назад</Link>
      </header>

      <DayPicker day={day} onChange={setDay} />

      {error && <p role="status" className="animate-fade text-sm text-red-600">{error}</p>}

      {events === null ? (
        <SkeletonRows rows={5} className="h-[88px]" />
      ) : events.length === 0 ? (
        <p className="animate-fade text-neutral-500">За этот день событий нет</p>
      ) : (
        <ul className="flex flex-col gap-2">
          {events.map((e) => (
            <li key={e.id} className="flex flex-wrap items-center gap-3 rounded-xl bg-white p-3 shadow-sm">
              {e.thumbnail ? (
                // eslint-disable-next-line @next/next/no-img-element
                <img src={e.thumbnail} alt="" loading="lazy" className="h-16 w-28 rounded-lg object-cover" />
              ) : (
                <div className="h-16 w-28 rounded-lg bg-neutral-200" />
              )}
              <div className="mr-auto">
                <div className="font-medium tabular-nums">{hms(Date.parse(e.started_at))}</div>
                <div className="text-sm text-neutral-500">
                  Движение{seconds(e) > 0 && `, ${seconds(e)} с`}
                </div>
              </div>
              <div className="flex gap-2">
                <button
                  onClick={() => download(e)}
                  disabled={exporting !== null}
                  className="transition-soft rounded-lg bg-neutral-100 px-4 py-2 text-sm hover:bg-neutral-200 active:opacity-70 disabled:opacity-40"
                >
                  {exporting === e.id ? "Готовим…" : "Скачать"}
                </button>
                <Link
                  href={`/archive?at=${encodeURIComponent(e.started_at)}`}
                  className="transition-soft rounded-lg bg-neutral-900 px-4 py-2 text-sm text-white hover:bg-neutral-700 active:opacity-80"
                >
                  Смотреть
                </Link>
              </div>
            </li>
          ))}
        </ul>
      )}
    </main>
  );
}

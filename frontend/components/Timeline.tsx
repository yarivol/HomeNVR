"use client";

// Шкала времени архива (ТЗ §13): записи, события движения, текущее положение.
import { HOUR, MIN, hm, hms } from "@/lib/time";
import { useState } from "react";

export interface Span {
  from: number;
  to: number;
}

interface Props {
  from: number; // видимый отрезок
  to: number;
  recorded: Span[];
  events: Span[];
  selection?: Span | null;
  position: number | null;
  onSeek: (ms: number) => void;
}

export default function Timeline({ from, to, recorded, events, selection, position, onSeek }: Props) {
  const [hover, setHover] = useState<number | null>(null);
  const total = to - from;
  const pct = (ms: number) => ((ms - from) / total) * 100;

  const bar = (s: Span, className: string, key: string | number, minPx = 0) => {
    const a = Math.max(s.from, from);
    const b = Math.min(s.to, to);
    if (b <= a) return null;
    return (
      <div
        key={key}
        className={`absolute ${className}`}
        style={{ left: `${pct(a)}%`, width: `${((b - a) / total) * 100}%`, minWidth: minPx }}
      />
    );
  };

  const at = (e: React.PointerEvent | React.MouseEvent) => {
    const r = e.currentTarget.getBoundingClientRect();
    return from + Math.min(1, Math.max(0, (e.clientX - r.left) / r.width)) * total;
  };

  // подписи каждые 4 часа / час / 10 минут — смотря по масштабу
  const step = total > 12 * HOUR ? 4 * HOUR : total > 2 * HOUR ? HOUR : 10 * MIN;
  const ticks: number[] = [];
  for (let t = from; t <= to; t += step) ticks.push(t);

  return (
    <div className="select-none">
      <div
        role="slider"
        tabIndex={0}
        aria-label="Время записи"
        aria-valuemin={from}
        aria-valuemax={to}
        aria-valuenow={position ?? from}
        aria-valuetext={position ? hms(position) : "не выбрано"}
        className="relative h-16 cursor-pointer overflow-hidden rounded-xl bg-neutral-200"
        onClick={(e) => onSeek(at(e))}
        onPointerMove={(e) => e.pointerType === "mouse" && setHover(at(e))}
        onPointerLeave={() => setHover(null)}
        onKeyDown={(e) => {
          const d = e.key === "ArrowLeft" ? -1 : e.key === "ArrowRight" ? 1 : 0;
          if (!d) return;
          e.preventDefault();
          onSeek(position === null ? from : position + d * MIN); // первое нажатие ставит на начало
        }}
      >
        {recorded.map((s) => bar(s, "inset-y-0 bg-neutral-400", s.from))}
        {selection && bar(selection, "inset-y-0 bg-sky-600/30", "sel", 2)}
        {events.map((s, i) => bar(s, "bottom-0 h-6 bg-amber-500", i, 3))}
        {position !== null && position >= from && position <= to && (
          <div className="absolute inset-y-0 w-0.5 bg-red-600" style={{ left: `${pct(position)}%` }} />
        )}
        {hover !== null && (
          <span className="pointer-events-none absolute right-2 top-1 rounded bg-white px-1.5 text-xs tabular-nums">
            {hms(hover)}
          </span>
        )}
      </div>
      <div className="relative mt-1 h-4 text-xs tabular-nums text-neutral-500">
        {ticks.map((t, i) => (
          <span
            key={t}
            className="absolute"
            style={{
              left: `${pct(t)}%`,
              transform: i === 0 ? undefined : t + step > to ? "translateX(-100%)" : "translateX(-50%)",
            }}
          >
            {hm(t)}
          </span>
        ))}
      </div>
    </div>
  );
}

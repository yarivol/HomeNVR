"use client";

// Редактор зон движения (ТЗ §23): прямоугольники мышью или пальцем поверх live-видео.
import HlsPlayer from "@/components/HlsPlayer";
import type { Zone } from "@/lib/types";
import { useRef, useState } from "react";

export type ZoneKind = "detect" | "ignore";
export type Zones = Record<ZoneKind, Zone[]>;

const MIN_SIZE = 0.03; // случайный клик зоной не считаем
const STYLE: Record<ZoneKind, string> = {
  detect: "border-green-500 bg-green-500/20",
  ignore: "border-red-500 bg-red-500/25",
};
const LABEL: Record<ZoneKind, string> = { detect: "Следить", ignore: "Не следить" };

const clamp = (v: number) => Math.min(1, Math.max(0, v));
const box = (z: Zone) => ({
  left: `${z.x * 100}%`, top: `${z.y * 100}%`, width: `${z.w * 100}%`, height: `${z.h * 100}%`,
});

export default function ZoneEditor({ zones, onChange }: { zones: Zones; onChange: (z: Zones) => void }) {
  const [kind, setKind] = useState<ZoneKind>("detect");
  const [draft, setDraft] = useState<Zone | null>(null);
  const start = useRef<{ x: number; y: number } | null>(null);

  const point = (e: React.PointerEvent) => {
    const r = e.currentTarget.getBoundingClientRect();
    return { x: clamp((e.clientX - r.left) / r.width), y: clamp((e.clientY - r.top) / r.height) };
  };
  const rect = (e: React.PointerEvent): Zone => {
    const p = point(e);
    const s = start.current!;
    return { x: Math.min(s.x, p.x), y: Math.min(s.y, p.y), w: Math.abs(p.x - s.x), h: Math.abs(p.y - s.y) };
  };
  const remove = (k: ZoneKind, i: number) =>
    onChange({ ...zones, [k]: zones[k].filter((_, n) => n !== i) });

  const all = (["detect", "ignore"] as const).flatMap((k) => zones[k].map((z, i) => ({ k, z, i })));

  return (
    <div className="flex flex-col gap-3">
      <div className="flex gap-2">
        {(["detect", "ignore"] as const).map((k) => (
          <button
            key={k}
            type="button"
            aria-pressed={kind === k}
            onClick={() => setKind(k)}
            className={
              "rounded-lg px-4 py-2 text-sm active:opacity-70 " +
              (kind === k ? "bg-neutral-900 text-white" : "bg-neutral-100")
            }
          >
            {LABEL[k]}
          </button>
        ))}
      </div>
      <div className="relative">
        <HlsPlayer src="/stream/live/index.m3u8" live controls={false} />
        <div
          data-testid="zones"
          className="absolute inset-0 cursor-crosshair touch-none select-none overflow-hidden rounded-2xl"
          onPointerDown={(e) => {
            e.currentTarget.setPointerCapture(e.pointerId);
            start.current = point(e);
            setDraft(null);
          }}
          onPointerMove={(e) => start.current && setDraft(rect(e))}
          onPointerUp={(e) => {
            if (!start.current) return;
            const z = rect(e);
            start.current = null;
            setDraft(null);
            if (z.w >= MIN_SIZE && z.h >= MIN_SIZE) onChange({ ...zones, [kind]: [...zones[kind], z] });
          }}
          onPointerCancel={() => {
            start.current = null;
            setDraft(null);
          }}
        >
          {all.map(({ k, z, i }, n) => (
            <div key={`${k}${i}`} className={`absolute border-2 ${STYLE[k]}`} style={box(z)}>
              <span className="bg-neutral-900/80 px-1.5 text-xs text-white">{n + 1}</span>
            </div>
          ))}
          {draft && <div className={`absolute border-2 border-dashed ${STYLE[kind]}`} style={box(draft)} />}
        </div>
      </div>
      {all.length === 0 ? (
        <p className="text-sm text-neutral-500">
          Зон нет, движение ищется по всему кадру. Чтобы добавить зону, обведите участок на видео.
        </p>
      ) : (
        <ul className="flex flex-col gap-1 text-sm">
          {all.map(({ k, i }, n) => (
            <li key={`${k}${i}`} className="flex justify-between rounded-lg bg-neutral-50 px-3 py-2">
              <span>Зона {n + 1}: {LABEL[k].toLowerCase()}</span>
              <button type="button" className="text-red-600" onClick={() => remove(k, i)}>Удалить</button>
            </li>
          ))}
        </ul>
      )}
    </div>
  );
}

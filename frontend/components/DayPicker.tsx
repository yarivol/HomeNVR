"use client";

// Выбор дня с переходом на соседние
import { localDay, shiftDay } from "@/lib/time";

const btn =
  "transition-soft rounded-xl border border-neutral-200 bg-white px-4 py-3 active:opacity-70 disabled:opacity-40";

export default function DayPicker({ day, onChange }: { day: string; onChange: (day: string) => void }) {
  const today = localDay();
  return (
    <div className="flex gap-2">
      <button type="button" className={btn} onClick={() => onChange(shiftDay(day, -1))}>
        Раньше
      </button>
      <input
        type="date"
        aria-label="Дата"
        value={day}
        max={today}
        // очистка поля даёт пустую строку — без даты запрашивать нечего
        onChange={(e) => e.target.value && onChange(e.target.value)}
        className="transition-soft min-w-0 flex-1 rounded-xl border border-neutral-200 bg-white px-4 py-3"
      />
      <button type="button" className={btn} disabled={day >= today} onClick={() => onChange(shiftDay(day, 1))}>
        Позже
      </button>
    </div>
  );
}

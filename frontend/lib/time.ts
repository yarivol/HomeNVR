// Время показываем и выбираем в часовом поясе браузера, а в API отдаём
// границы в миллисекундах. toISOString().slice(0, 10) для «сегодня» не годится:
// это дата по UTC, и ночью в Москве он даёт вчерашний день.
export const MIN = 60_000;
export const HOUR = 60 * MIN;
export const DAY = 24 * HOUR;

const pad = (n: number) => String(n).padStart(2, "0");

export function localDay(d: Date = new Date()): string {
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`;
}

export function dayBounds(day: string): { from: number; to: number } {
  const [y, m, d] = day.split("-").map(Number);
  return { from: new Date(y, m - 1, d).getTime(), to: new Date(y, m - 1, d + 1).getTime() };
}

export function shiftDay(day: string, delta: number): string {
  const [y, m, d] = day.split("-").map(Number);
  return localDay(new Date(y, m - 1, d + delta));
}

export function hm(ms: number): string {
  const d = new Date(ms);
  return `${pad(d.getHours())}:${pad(d.getMinutes())}`;
}

export function hms(ms: number): string {
  return `${hm(ms)}:${pad(new Date(ms).getSeconds())}`;
}

// значение <input type="time" step="1"> → миллисекунды выбранного дня
export function timeOfDay(day: string, value: string): number | null {
  const parts = value.split(":").map(Number);
  if (parts.length < 2 || parts.some(Number.isNaN)) return null;
  const [y, m, d] = day.split("-").map(Number);
  return new Date(y, m - 1, d, parts[0], parts[1], parts[2] ?? 0).getTime();
}

// Скачивание куска архива: backend собирает MP4 в фоне, мы ждём готовности.
// Если внутри периода у камеры сменился формат видео, файлов будет несколько.
import { apiJson } from "./api";

interface Task {
  status: string;
  download_url?: string;
}

const POLL_MS = 1500;
const MAX_FAILS = 10; // подряд: короткий перезапуск сервера скачивание не срывает
const MAX_WAIT_MS = 35 * 60_000; // backend даёт на сборку файла 30 минут

export async function downloadRange(from: number, to: number, onFile?: (url: string) => void): Promise<void> {
  const end = Math.min(to, Date.now());
  if (from >= end) throw new Error("Это время ещё не наступило");
  for (let start: number | undefined = from; start !== undefined; ) start = await downloadFile(start, end, onFile);
}

// Возвращает момент, с которого нужен следующий файл
async function downloadFile(
  from: number,
  to: number,
  onFile?: (url: string) => void
): Promise<number | undefined> {
  const task = await apiJson<{ id: number; next?: number }>("/api/export", {
    method: "POST",
    body: JSON.stringify({ start: new Date(from).toISOString(), end: new Date(to).toISOString() }),
  });
  let fails = 0;
  // Считаем только саму сборку и по числу опросов: перед нами в очереди может быть чужой
  // файл, а телефон в кармане часами не спрашивает вообще
  for (let waited = 0; waited < MAX_WAIT_MS; ) {
    await new Promise((r) => setTimeout(r, POLL_MS));
    let st: Task;
    try {
      st = await apiJson<Task>(`/api/export/${task.id}`);
      fails = 0;
    } catch (err) {
      if (++fails >= MAX_FAILS) throw err;
      continue;
    }
    if (st.status === "READY" && st.download_url) {
      const a = document.createElement("a");
      a.href = st.download_url;
      a.download = "";
      a.click();
      onFile?.(st.download_url);
      return task.next;
    }
    if (st.status === "FAILED") throw new Error("Не удалось подготовить файл. Возможно, за этот период нет записи");
    if (st.status === "EXPIRED") throw new Error("Готовый файл хранится час и уже удалён, скачайте ещё раз");
    if (st.status !== "QUEUED") waited += POLL_MS;
  }
  throw new Error("Файл готовится слишком долго, попробуйте период короче");
}

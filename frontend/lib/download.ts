// Скачивание куска архива: backend собирает MP4 в фоне, мы ждём готовности.
import { apiJson } from "./api";

interface Task {
  status: string;
  download_url?: string;
}

const POLL_MS = 1500;
const MAX_FAILS = 10; // подряд: короткий перезапуск сервера скачивание не срывает
const MAX_WAIT_MS = 30 * 60_000; // столько же backend даёт на сборку файла

export async function downloadRange(from: number, to: number): Promise<void> {
  const task = await apiJson<{ id: number }>("/api/export", {
    method: "POST",
    body: JSON.stringify({
      start: new Date(from).toISOString(),
      end: new Date(Math.min(to, Date.now())).toISOString(),
    }),
  });
  let fails = 0;
  for (const deadline = Date.now() + MAX_WAIT_MS; Date.now() < deadline; ) {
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
      return;
    }
    if (st.status === "FAILED") throw new Error("Не удалось подготовить файл. Возможно, за этот период нет записи");
  }
  throw new Error("Файл готовится слишком долго, попробуйте период короче");
}

export interface CameraTest {
  onvif?: { ok: boolean; manufacturer?: string; model?: string; streams_found?: boolean };
  rtsp?: { ok: boolean };
}

// Результат проверки камеры человеческим языком
export function cameraTestText(r: CameraTest): string {
  const device = [r.onvif?.manufacturer, r.onvif?.model].filter(Boolean).join(" ");
  const onvif = r.onvif?.ok
    ? `Камера отвечает${device ? ` (${device})` : ""}.`
    : "По ONVIF камера не отвечает: проверьте адрес, порт, логин и пароль.";
  const video = !r.rtsp
    ? "Адрес видеопотока не найден, укажите RTSP URL вручную."
    : r.rtsp.ok
      ? "Видео идёт."
      : "Видеопоток не открывается.";
  return `${onvif} ${video}`;
}

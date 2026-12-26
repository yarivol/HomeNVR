export interface CameraTest {
  onvif?: { ok: boolean; manufacturer?: string; model?: string; rejected?: boolean; streams_found?: boolean };
  rtsp?: { ok: boolean; rejected?: boolean; unplayable_codec?: string };
  rtsp_sub?: { ok: boolean };
}

// Пустое поле значит обычный порт. Опечатку не прячем: про неё скажет сервер
export const onvifPort = (text: string) => (text.trim() === "" ? 80 : Number(text));

export const unplayableText = (codec: string) =>
  `Камера отдаёт видео в формате ${codec}, браузер его не показывает. Включите в настройках самой камеры H.264 или H.265.`;

const rejectedText =
  "Логин или пароль не подходит. Если он верный, подождите полчаса: после нескольких ошибок камера могла заблокировать вход.";

// Результат проверки камеры человеческим языком
export function cameraTestText(r: CameraTest): string {
  const device = [r.onvif?.manufacturer, r.onvif?.model].filter(Boolean).join(" ");
  const onvif = r.onvif?.ok
    ? `Камера отвечает${device ? ` (${device})` : ""}.`
    : r.onvif?.rejected
      ? "Камера отвечает."
      : "По ONVIF камера не отвечает: проверьте адрес, порт, логин и пароль. " +
        "Порт обычно 80, но у Reolink 8000, у Tapo 2020, у камер с приложением XMEye 8899.";
  const video = !r.rtsp
    ? r.onvif?.rejected
      ? rejectedText
      : "Адрес видеопотока не найден, укажите RTSP URL вручную."
    : !r.rtsp.ok
      ? r.rtsp.rejected
        ? rejectedText
        : "Видеопоток не открывается."
      : r.rtsp.unplayable_codec
        ? unplayableText(r.rtsp.unplayable_codec)
        : "Видео идёт.";
  const sub =
    r.rtsp_sub?.ok === false ? " Второй поток не открывается, просмотр и движение работают с основного." : "";
  return `${onvif} ${video}${sub}`;
}

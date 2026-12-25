"use client";

// Мастер первого запуска (ТЗ §73.5):
// шаг 1 — администратор, шаг 2 — камера (можно пропустить), шаг 3 — готово.
import { cameraTestText, onvifPort, type CameraTest } from "@/lib/cameraTest";
import { apiJson } from "@/lib/api";
import { useRouter } from "next/navigation";
import { useEffect, useState } from "react";

const input = "w-full rounded-xl border border-neutral-200 px-4 py-3 outline-none focus:border-neutral-400";
const btn = "rounded-xl bg-neutral-900 py-3 text-lg text-white active:opacity-80 disabled:opacity-40";
const btnGhost = "rounded-xl bg-neutral-100 py-3 text-lg active:opacity-80 disabled:opacity-40";

export default function SetupPage() {
  const router = useRouter();
  const [step, setStep] = useState(1);
  const [busy, setBusy] = useState<"" | "test" | "save">("");
  const [error, setError] = useState("");
  const [testResult, setTestResult] = useState("");
  const [doneText, setDoneText] = useState("");

  const [username, setUsername] = useState("");
  const [password, setPassword] = useState("");
  const [password2, setPassword2] = useState("");
  const [cam, setCam] = useState({
    name: "Камера", ip: "", onvif_port: "80", username: "", password: "", rtsp_url: "", rtsp_sub_url: "",
  });

  // setup уже завершён? — на главную
  useEffect(() => {
    fetch("/api/setup/status")
      .then((r) => r.json())
      .then((s) => s.completed && router.replace("/"))
      .catch(() => {});
  }, [router]);

  const field = (k: keyof typeof cam) => ({
    value: cam[k],
    onChange: (e: React.ChangeEvent<HTMLInputElement>) => {
      setCam((c) => ({ ...c, [k]: e.target.value }));
      setTestResult("");
    },
  });
  const camera = {
    ...cam, ip: cam.ip.trim(), onvif_port: onvifPort(cam.onvif_port),
    rtsp_url: cam.rtsp_url.trim(), rtsp_sub_url: cam.rtsp_sub_url.trim(),
  };
  const hasCamera = camera.ip !== "" || camera.rtsp_url !== "";

  async function test() {
    setBusy("test");
    setError("");
    setTestResult("");
    try {
      const r = await apiJson<CameraTest>("/api/camera/test", { method: "POST", body: JSON.stringify(camera) });
      setTestResult(cameraTestText(r));
    } catch (err) {
      setError(err instanceof Error ? err.message : "Проверка не удалась");
    } finally {
      setBusy("");
    }
  }

  async function finish(withCamera: boolean) {
    setBusy("save");
    setError("");
    try {
      const r = await apiJson<{ camera_found?: boolean }>("/api/setup", {
        method: "POST",
        body: JSON.stringify({ username, password, ...(withCamera ? { camera } : {}) }),
      });
      setDoneText(
        !withCamera
          ? "Камеру можно добавить позже в настройках."
          : r.camera_found === false
            ? "Поток камеры найти не удалось. Проверьте адрес и пароль камеры в настройках или укажите там RTSP URL вручную."
            : "Камера сохранена, запись начнётся через несколько секунд."
      );
      setStep(3);
    } catch (err) {
      setError(err instanceof Error ? err.message : "Ошибка настройки");
    } finally {
      setBusy("");
    }
  }

  return (
    <main className="flex min-h-screen items-center justify-center p-6">
      <div className="animate-page flex w-full max-w-md flex-col gap-4 rounded-3xl bg-white p-8 shadow-sm">
        {step === 1 && (
          <form
            className="flex flex-col gap-4"
            onSubmit={(e) => {
              e.preventDefault();
              if (password !== password2) {
                setError("Пароли не совпадают");
                return;
              }
              // иначе отказ пришёл бы только в самом конце, на шаге с камерой
              if (!username.trim()) {
                setError("Укажите имя пользователя");
                return;
              }
              const length = [...password].length;
              if (length < 8 || length > 128) {
                setError("Пароль должен быть от 8 до 128 символов");
                return;
              }
              setError("");
              setStep(2);
            }}
          >
            <h1 className="text-2xl font-semibold">Первый запуск</h1>
            <p className="text-neutral-500">Создайте учётную запись администратора.</p>
            <input className={input} placeholder="Имя пользователя" autoComplete="username" autoCapitalize="none" required maxLength={64}
              value={username} onChange={(e) => setUsername(e.target.value)} />
            <input className={input} type="password" placeholder="Пароль (минимум 8 символов)"
              autoComplete="new-password" required minLength={8}
              value={password} onChange={(e) => setPassword(e.target.value)} />
            <input className={input} type="password" placeholder="Пароль ещё раз"
              autoComplete="new-password" required
              value={password2} onChange={(e) => setPassword2(e.target.value)} />
            {error && <p role="alert" className="text-sm text-red-600">{error}</p>}
            <button type="submit" className={btn}>Далее</button>
          </form>
        )}

        {step === 2 && (
          <>
            <h1 className="text-2xl font-semibold">Камера</h1>
            <p className="text-neutral-500">
              Обычно хватает IP-адреса, логина и пароля камеры: адрес видеопотока найдётся сам.
            </p>
            <input className={input} placeholder="Название" {...field("name")} />
            {/* не decimal: на русском iPhone в той раскладке запятая вместо точки */}
            <input className={input} placeholder="IP-адрес камеры" inputMode="url" autoCapitalize="none" {...field("ip")} />
            <input className={input} placeholder="Логин камеры" autoComplete="off" autoCapitalize="none" {...field("username")} />
            <input className={input} type="password" placeholder="Пароль камеры" autoComplete="new-password"
              {...field("password")} />
            <details className="rounded-xl bg-neutral-50 p-4">
              <summary className="cursor-pointer text-neutral-600">Дополнительно</summary>
              <div className="mt-3 flex flex-col gap-3">
                <label className="flex flex-col gap-1 text-sm text-neutral-500">
                  Порт ONVIF
                  <input className={input} inputMode="numeric" {...field("onvif_port")} />
                </label>
                <label className="flex flex-col gap-1 text-sm text-neutral-500">
                  RTSP URL основного потока
                  <input className={input} placeholder="rtsp://192.168.1.10:554/stream1" inputMode="url" autoCapitalize="none"
                    {...field("rtsp_url")} />
                </label>
                <label className="flex flex-col gap-1 text-sm text-neutral-500">
                  RTSP URL второго потока, если он есть
                  <input className={input} inputMode="url" autoCapitalize="none" {...field("rtsp_sub_url")} />
                </label>
              </div>
            </details>
            {testResult && <p role="status" className="text-sm text-neutral-600">{testResult}</p>}
            {error && <p role="alert" className="text-sm text-red-600">{error}</p>}
            <button className={btnGhost} disabled={busy !== "" || !hasCamera} onClick={test}>
              {busy === "test" ? "Проверяем…" : "Проверить подключение"}
            </button>
            <button className={btn} disabled={busy !== "" || !hasCamera} onClick={() => finish(true)}>
              {busy === "save" ? "Сохраняем…" : "Завершить настройку"}
            </button>
            <div className="flex justify-between text-neutral-500">
              <button disabled={busy !== ""} onClick={() => { setError(""); setStep(1); }}>Назад</button>
              <button disabled={busy !== ""} onClick={() => finish(false)}>Настрою позже</button>
            </div>
          </>
        )}

        {step === 3 && (
          <>
            <h1 className="text-2xl font-semibold">Готово</h1>
            <p className="text-neutral-500">{doneText} Теперь войдите с новой учётной записью.</p>
            <button className={btn} onClick={() => router.replace("/login")}>
              Перейти ко входу
            </button>
          </>
        )}
      </div>
    </main>
  );
}

"use client";

// Админ-панель (ТЗ §43-50): камера, запись, motion, хранилище, пользователи, система.
import { PageSkeleton, SkeletonRows } from "@/components/Skeleton";
import ZoneEditor, { type Zones } from "@/components/ZoneEditor";
import { apiJson } from "@/lib/api";
import { cameraTestText, onvifPort, type CameraTest } from "@/lib/cameraTest";
import type { CameraInfo } from "@/lib/types";
import { useAuth } from "@/lib/useAuth";
import Link from "next/link";
import { useRouter } from "next/navigation";
import { useCallback, useEffect, useRef, useState } from "react";

type Tab = "camera" | "video" | "recording" | "motion" | "storage" | "users" | "system" | "logs";

const TABS: { id: Tab; label: string }[] = [
  { id: "camera", label: "Камера" },
  { id: "video", label: "Видео" },
  { id: "recording", label: "Запись" },
  { id: "motion", label: "Движение" },
  { id: "storage", label: "Хранилище" },
  { id: "users", label: "Пользователи" },
  { id: "system", label: "Система" },
  { id: "logs", label: "Логи" },
];

const input =
  "w-full rounded-xl border border-neutral-200 bg-white px-4 py-3 outline-none focus:border-neutral-400";
const btn =
  "rounded-xl bg-neutral-900 px-6 py-3 text-white active:opacity-80 disabled:opacity-40";
const btnLight = "rounded-xl bg-neutral-100 px-6 py-3 active:opacity-70 disabled:opacity-40";
const card = "animate-page flex flex-col gap-3 rounded-2xl bg-white p-5 shadow-sm";

const errText = (e: unknown) => (e instanceof Error ? e.message : "Ошибка");

type Settings = Record<string, unknown>;

const RETRY_MS = 5000;

// Данные вкладки. База или сервер перезапускаются за секунды, поэтому после ошибки пробуем снова
function useLoad(load: () => Promise<unknown>): string {
  const [error, setError] = useState("");
  useEffect(() => {
    let alive = true;
    let retry: ReturnType<typeof setTimeout> | undefined;
    const attempt = () =>
      load()
        .then(() => { if (alive) setError(""); })
        .catch((e) => {
          if (!alive) return;
          setError(errText(e));
          retry = setTimeout(attempt, RETRY_MS);
        });
    attempt();
    return () => {
      alive = false;
      clearTimeout(retry);
    };
  }, [load]);
  return error;
}

// Изменение уже принято сервером. Если не вышло перечитать данные, это не ошибка сохранения
const reread = (load: () => Promise<unknown>) =>
  load().then(() => "", () => ". Обновить данные на экране не удалось, перезагрузите страницу");

// Настройки грузим до показа формы: если показать значения по умолчанию, а
// запрос упал, «Сохранить» молча затрёт ими настоящие
function useSettings(): { settings: Settings | null; error: string } {
  const [settings, setSettings] = useState<Settings | null>(null);
  const error = useLoad(useCallback(() => apiJson<Settings>("/api/admin/settings").then(setSettings), []));
  return { settings, error };
}

function Loading({ error, rows }: { error?: string; rows?: number }) {
  return (
    <div className={card}>
      {error ? <p className="text-sm text-red-600">{error}</p> : <SkeletonRows rows={rows} className="h-12" />}
    </div>
  );
}

// Сохранение части настроек с сообщением о результате. Отправляем только изменённое: страница
// могла быть открыта давно, и остальное с тех пор поменяли с другого устройства
function useSave(loaded: Settings) {
  const saved = useRef(loaded);
  const [msg, setMsg] = useState("");
  const [busy, setBusy] = useState(false);
  async function save(values: Settings) {
    setBusy(true);
    setMsg("");
    try {
      const changed = Object.fromEntries(
        Object.entries(values).filter(([k, v]) => JSON.stringify(v) !== JSON.stringify(saved.current[k]))
      );
      if (Object.keys(changed).length > 0)
        await apiJson("/api/admin/settings", { method: "PATCH", body: JSON.stringify(changed) });
      saved.current = { ...saved.current, ...changed };
      setMsg("Сохранено");
    } catch (e) {
      setMsg(errText(e));
    } finally {
      setBusy(false);
    }
  }
  return { msg, busy, save };
}

function Toggle({ label, checked, onChange }: { label: string; checked: boolean; onChange: (v: boolean) => void }) {
  return (
    <label className="flex items-center justify-between gap-4">
      <span>{label}</span>
      <input type="checkbox" className="h-6 w-6 accent-neutral-900" checked={checked}
        onChange={(e) => onChange(e.target.checked)} />
    </label>
  );
}

function Field({ label, hint, children }: { label: string; hint?: string; children: React.ReactNode }) {
  return (
    <label className="flex flex-col gap-1 text-sm text-neutral-600">
      {label}
      <span className="text-base text-neutral-900">{children}</span>
      {hint && <span className="text-xs text-neutral-500">{hint}</span>}
    </label>
  );
}

export default function AdminPage() {
  const { user, loading, offline } = useAuth();
  const router = useRouter();
  const [tab, setTab] = useState<Tab>("camera");

  useEffect(() => {
    if (!loading && user && user.role !== "ADMIN") router.replace("/");
  }, [user, loading, router]);

  if (loading || !user || user.role !== "ADMIN") return <PageSkeleton offline={offline} />;

  return (
    <main className="mx-auto flex min-h-screen w-full max-w-2xl flex-col gap-4 p-4 pb-10">
      <header className="flex items-center justify-between pt-2">
        <h1 className="text-2xl font-semibold">Настройки</h1>
        <Link href="/" className="text-neutral-500 active:opacity-60">Назад</Link>
      </header>

      <nav className="flex flex-wrap gap-2">
        {TABS.map((t) => (
          <button
            key={t.id}
            aria-pressed={tab === t.id}
            onClick={() => setTab(t.id)}
            className={
              "rounded-full px-4 py-2 text-sm active:opacity-70 " +
              (tab === t.id ? "bg-neutral-900 text-white" : "bg-white shadow-sm")
            }
          >
            {t.label}
          </button>
        ))}
      </nav>

      {tab === "camera" && <CameraTab />}
      {tab === "video" && <VideoTab />}
      {tab === "recording" && <RecordingTab />}
      {tab === "motion" && <MotionTab />}
      {tab === "storage" && <StorageTab />}
      {tab === "users" && <UsersTab />}
      {tab === "system" && <SystemTab />}
      {tab === "logs" && <LogsTab />}
    </main>
  );
}

/* ---------------- Камера (ТЗ §44) ---------------- */
function CameraTab() {
  const [info, setInfo] = useState<CameraInfo | null>(null);
  const [form, setForm] = useState({
    name: "", ip: "", onvif_port: "80", username: "", password: "", rtsp_url: "", rtsp_sub_url: "",
  });
  const [msg, setMsg] = useState("");
  const [busy, setBusy] = useState(false);

  const loaded = useRef(form); // что пришло с сервера

  const load = useCallback(async () => {
    const c = await apiJson<CameraInfo>("/api/camera");
    setInfo(c);
    loaded.current = {
      name: c.name ?? "Камера", ip: c.ip_address ?? "", onvif_port: String(c.onvif_port ?? 80),
      username: c.username ?? "", password: "", rtsp_url: "", rtsp_sub_url: "",
    };
    setForm(loaded.current);
  }, []);
  const loadError = useLoad(load);

  if (!info) return <Loading error={loadError} rows={6} />;

  const field = (k: keyof typeof form) => ({
    className: input,
    value: form[k],
    onChange: (e: React.ChangeEvent<HTMLInputElement>) => setForm((f) => ({ ...f, [k]: e.target.value })),
  });
  // секреты и адреса потоков сервер не отдаёт; пустое поле значит «не менять»
  const rtspUrl = form.rtsp_url.trim();
  const payload = (f = form): Settings => ({
    name: f.name, ip: f.ip.trim(), onvif_port: onvifPort(f.onvif_port), username: f.username,
    ...(f.password ? { password: f.password } : {}),
    ...(f.rtsp_url.trim() ? { rtsp_url: f.rtsp_url.trim() } : {}),
    ...(f.rtsp_sub_url.trim() ? { rtsp_sub_url: f.rtsp_sub_url.trim() } : {}),
  });

  async function run(progress: string, action: () => Promise<string>) {
    setBusy(true);
    setMsg(progress);
    try {
      setMsg(await action());
    } catch (e) {
      setMsg(errText(e));
    } finally {
      setBusy(false);
    }
  }
  // Отправляем только изменённое: страница могла быть открыта давно, и адрес камеры с тех пор
  // сменили с другого устройства. Если потока для записи нет, сервер поищет его сам
  const save = async () => {
    const before = payload(loaded.current);
    const body = Object.fromEntries(Object.entries(payload()).filter(([k, v]) => v !== before[k]));
    const r = await apiJson<{ camera_found?: boolean }>("/api/camera", { method: "PATCH", body: JSON.stringify(body) });
    const stale = await reread(load);
    return (r.camera_found === undefined
      ? "Сохранено"
      : r.camera_found
        ? "Сохранено, поток камеры найден"
        : "Сохранено, но поток камеры найти не удалось. Проверьте адрес, логин и пароль или укажите RTSP URL") + stale;
  };
  // Отдельная кнопка, а не вся форма: то, что в неё уже вписали, не теряем
  const patchOne = (body: object, done: string) => async () => {
    await apiJson("/api/camera", { method: "PATCH", body: JSON.stringify(body) });
    return done + (await reread(async () => setInfo(await apiJson<CameraInfo>("/api/camera"))));
  };
  const test = async () =>
    cameraTestText(
      await apiJson<CameraTest>("/api/camera/test", { method: "POST", body: JSON.stringify(payload()) })
    );
  const autodetect = async () => {
    const { name, ip, onvif_port, username, password } = payload();
    const r = await apiJson<{ main: { width: number; height: number }; has_sub: boolean }>(
      "/api/camera/autodetect",
      { method: "POST", body: JSON.stringify({ ip, onvif_port, username, ...(password ? { password } : {}) }) }
    );
    if (name !== info?.name) await apiJson("/api/camera", { method: "PATCH", body: JSON.stringify({ name }) });
    const stale = await reread(load);
    return `Найден поток ${r.main.width}x${r.main.height}${r.has_sub ? " и второй, облегчённый" : ""}. Сохранено${stale}`;
  };

  const main = info.profiles?.find((p) => !p.is_substream);
  const sub = info.profiles?.find((p) => p.is_substream);
  const streamText = (p?: { width?: number; height?: number }) =>
    !p ? "не задан" : p.width && p.height ? `${p.width}x${p.height}` : "задан";

  return (
    <div className={card}>
      {info.key_changed && (
        <p role="alert" className="text-sm text-red-600">
          Ключ шифрования сменился, сохранённый пароль камеры больше не прочитать. Введите его заново и нажмите
          «Найти потоки и сохранить». Если адреса потоков вы указывали вручную, введите и их.
        </p>
      )}
      {info.configured && (
        <Toggle label="Камера включена" checked={info.enabled !== false}
          onChange={(v) => run("", patchOne({ enabled: v }, v ? "Камера включена" : "Камера выключена, запись остановлена"))} />
      )}
      <Field label="Название"><input {...field("name")} /></Field>
      {/* не decimal: на русском iPhone в той раскладке запятая вместо точки */}
      <Field label="IP-адрес"><input {...field("ip")} inputMode="url" autoCapitalize="none" /></Field>
      <Field label="Порт ONVIF"><input {...field("onvif_port")} type="number" min={1} max={65535} /></Field>
      <Field label="Логин камеры"><input {...field("username")} autoComplete="off" autoCapitalize="none" /></Field>
      <Field label="Пароль камеры">
        <input {...field("password")} type="password" autoComplete="new-password"
          placeholder={info.configured && !info.key_changed ? "Пусто: не менять" : ""} />
      </Field>
      <button className={btnLight} disabled={busy || !form.ip.trim()}
        onClick={() => run("Ищем камеру…", autodetect)}>
        Найти потоки и сохранить
      </button>

      <hr />
      <Row label="Основной поток (запись)" value={streamText(main)} />
      <Row label="Второй поток (просмотр и движение)" value={streamText(sub)} />
      <Field label="RTSP URL основного потока" hint="Нужен, если автоматический поиск не сработал">
        <input {...field("rtsp_url")} inputMode="url" autoCapitalize="none" placeholder={main ? "Пусто: не менять" : "rtsp://192.168.1.10:554/stream1"} />
      </Field>
      <Field label="RTSP URL второго потока">
        <input {...field("rtsp_sub_url")} inputMode="url" autoCapitalize="none" placeholder={sub ? "Пусто: не менять" : ""} />
      </Field>
      {sub && (
        <button className="self-start text-sm text-red-600 disabled:opacity-40" disabled={busy}
          onClick={() => run("", patchOne({ rtsp_sub_url: "" }, "Второй поток удалён"))}>
          Удалить второй поток
        </button>
      )}

      {msg && <p role="status" className="text-sm text-neutral-600">{msg}</p>}
      <div className="flex flex-wrap gap-2">
        <button className={btn} disabled={busy} onClick={() => run(main ? "Сохраняем…" : "Сохраняем и ищем поток…", save)}>
          Сохранить
        </button>
        <button className={btnLight} disabled={busy || !(form.ip.trim() || rtspUrl || main)}
          onClick={() => run("Проверяем…", test)}>
          Проверить
        </button>
      </div>
    </div>
  );
}

/* ---------------- Видео (ТЗ §45): параметры через ONVIF ---------------- */
type VideoConfig = { encoding: string; width: number; height: number; fps: number; bitrate_kbps: number };
type VideoInfo = {
  onvif: boolean;
  error?: string;
  profile?: string;
  config?: VideoConfig;
  options?: {
    resolutions?: { width: number; height: number }[];
    fps_min?: number; fps_max?: number;
    bitrate_min?: number; bitrate_max?: number;
  };
};

// так камеры Axis отвечают, когда битрейт не ограничен
const NO_LIMIT = 2147483647;

function VideoTab() {
  const [info, setInfo] = useState<VideoInfo | null>(null);
  const [res, setRes] = useState("");        // "WxH"
  const [fps, setFps] = useState(0);
  const [bitrate, setBitrate] = useState(0);
  const [msg, setMsg] = useState("");
  const [busy, setBusy] = useState(false);

  const loadErr = useLoad(useCallback(async () => {
    const r = await apiJson<VideoInfo>("/api/camera/video");
    setInfo(r);
    if (r.config) {
      setRes(`${r.config.width}x${r.config.height}`);
      setFps(r.config.fps);
      setBitrate(r.config.bitrate_kbps);
    }
  }, []));

  async function save() {
    if ((!fps && info?.config?.fps) || (!bitrate && info?.config?.bitrate_kbps)) {
      setMsg("Укажите FPS и битрейт больше нуля");
      return;
    }
    setBusy(true);
    setMsg("");
    try {
      const [w, h] = res.split("x").map(Number);
      const r = await apiJson<{ config: VideoConfig; confirmed: boolean }>("/api/camera/video", {
        method: "PATCH",
        body: JSON.stringify({ width: w, height: h, fps, bitrate_kbps: bitrate }),
      });
      const now = `${r.config.width}x${r.config.height}, ${r.config.fps} fps, ` +
        (r.config.bitrate_kbps === NO_LIMIT ? "битрейт без ограничения" : `${r.config.bitrate_kbps} кбит/с`);
      setMsg(
        r.confirmed
          ? `Сохранено. Камера: ${now}`
          : `Камера приняла ${now}, но подтвердить изменения не смогла. Откройте эту вкладку через минуту и проверьте.`
      );
    } catch (e) {
      setMsg(e instanceof Error ? e.message : "Ошибка");
    } finally {
      setBusy(false);
    }
  }

  if (loadErr || !info) return <Loading error={loadErr} />;

  if (!info.onvif)
    return (
      <div className={card}>
        <p className="text-neutral-600">
          {info.error ?? "Камера не отвечает по ONVIF, удалённая настройка видео недоступна."}
        </p>
        <p className="text-sm text-neutral-400">
          Параметры видео можно изменить в веб-интерфейсе самой камеры.
        </p>
      </div>
    );

  const c = info.config!;
  const opts = info.options;
  const unlimited = c.bitrate_kbps === NO_LIMIT;

  return (
    <div className={card}>
      <p className="text-sm text-neutral-500">
        {info.profile && `Профиль «${info.profile}», `}кодек {c.encoding}
      </p>

      <Field label="Разрешение">
        {opts?.resolutions?.length ? (
          <select className={input} value={res} onChange={(e) => setRes(e.target.value)}>
            {!opts.resolutions.some((r) => `${r.width}x${r.height}` === res) && res && (
              <option value={res}>{res} (текущее)</option>
            )}
            {opts.resolutions.map((r) => (
              <option key={`${r.width}x${r.height}`} value={`${r.width}x${r.height}`}>
                {r.width}x{r.height}
              </option>
            ))}
          </select>
        ) : (
          <input className={input} value={res} onChange={(e) => setRes(e.target.value)} placeholder="1920x1080" />
        )}
      </Field>
      <Field label={`FPS${opts?.fps_max ? ` (допустимо ${opts.fps_min}-${opts.fps_max})` : ""}`}>
        <input className={input} type="number" value={fps} onChange={(e) => setFps(Number(e.target.value))} />
      </Field>
      <Field label={`Битрейт, кбит/с${opts?.bitrate_max ? ` (допустимо ${opts.bitrate_min}-${opts.bitrate_max})` : ""}`}>
        <input className={input} type="number" value={bitrate === NO_LIMIT ? "" : bitrate}
          placeholder={unlimited ? "без ограничения" : undefined}
          onChange={(e) => setBitrate(Number(e.target.value) || (unlimited ? NO_LIMIT : 0))} />
      </Field>

      {msg && <p className="text-sm text-neutral-600">{msg}</p>}
      <button className={btn} disabled={busy} onClick={save}>
        {busy ? "Применение…" : "Применить на камере"}
      </button>
      <p className="text-xs text-neutral-400">
        Изменение применяется к самой камере; запись и live переподключатся автоматически.
      </p>
    </div>
  );
}

/* ---------------- Запись (ТЗ §46) ---------------- */
function RecordingTab() {
  const { settings, error } = useSettings();
  return settings ? <RecordingForm s={settings} /> : <Loading error={error} />;
}

function RecordingForm({ s }: { s: Settings }) {
  const [mode, setMode] = useState(String(s.recording_mode ?? "continuous"));
  const [segSec, setSegSec] = useState(Number(s.segment_duration_sec ?? 300));
  const [preBuf, setPreBuf] = useState(Number(s.pre_buffer_sec ?? 10));
  const { msg, busy, save } = useSave(s);

  return (
    <div className={card}>
      <Field label="Режим записи">
        <select className={input} value={mode} onChange={(e) => setMode(e.target.value)}>
          <option value="continuous">Постоянная запись</option>
          <option value="motion">По движению</option>
        </select>
      </Field>
      {mode === "motion" && s.motion_enabled === false && (
        <p role="alert" className="text-sm text-red-600">
          Детекция движения выключена, в этом режиме ничего не запишется. Включите её на вкладке «Движение».
        </p>
      )}
      <Field label="Длительность одного файла, сек">
        <input className={input} type="number" min={60} max={3600} value={segSec}
          onChange={(e) => setSegSec(Number(e.target.value))} />
      </Field>
      {mode === "motion" && (
        <Field label="Запас до начала движения, сек" hint="Сколько секунд до события попадёт в запись">
          <input className={input} type="number" min={0} max={60} value={preBuf}
            onChange={(e) => setPreBuf(Number(e.target.value))} />
        </Field>
      )}
      {msg && <p role="status" className="text-sm text-neutral-600">{msg}</p>}
      <button className={btn} disabled={busy}
        onClick={() => save({ recording_mode: mode, segment_duration_sec: segSec, pre_buffer_sec: preBuf })}>
        Сохранить
      </button>
    </div>
  );
}

/* ---------------- Motion (ТЗ §23, §47) ---------------- */
function MotionTab() {
  const { settings, error } = useSettings();
  return settings ? <MotionForm s={settings} /> : <Loading error={error} />;
}

function MotionForm({ s }: { s: Settings }) {
  const [enabled, setEnabled] = useState(s.motion_enabled !== false);
  const [sens, setSens] = useState(Number(s.motion_sensitivity ?? 0.5));
  const [minEvent, setMinEvent] = useState(Number(s.motion_min_event_sec ?? 3));
  const [cooldown, setCooldown] = useState(Number(s.motion_cooldown_sec ?? 10));
  const [zones, setZones] = useState<Zones>({
    detect: (s.motion_zones_detect as Zones["detect"]) ?? [],
    ignore: (s.motion_zones_ignore as Zones["ignore"]) ?? [],
  });
  const { msg, busy, save } = useSave(s);

  return (
    <div className={card}>
      <Toggle label="Детекция движения" checked={enabled} onChange={setEnabled} />
      {!enabled && s.recording_mode === "motion" && (
        <p role="alert" className="text-sm text-red-600">
          Сейчас включена запись по движению. Без детекции ничего не запишется.
        </p>
      )}
      <Field label={`Чувствительность: ${Math.round(sens * 100)}%`}>
        <input type="range" className="w-full accent-neutral-900" min={0} max={1} step={0.05} value={sens}
          onChange={(e) => setSens(Number(e.target.value))} />
      </Field>
      <Field label="Минимальная длительность события, сек">
        <input className={input} type="number" min={1} max={300} value={minEvent}
          onChange={(e) => setMinEvent(Number(e.target.value))} />
      </Field>
      <Field label="Пауза между событиями, сек">
        <input className={input} type="number" min={0} max={600} value={cooldown}
          onChange={(e) => setCooldown(Number(e.target.value))} />
      </Field>
      <h2 className="text-sm text-neutral-600">Зоны</h2>
      <ZoneEditor zones={zones} onChange={setZones} />
      {msg && <p role="status" className="text-sm text-neutral-600">{msg}</p>}
      <button className={btn} disabled={busy}
        onClick={() => save({
          motion_enabled: enabled, motion_sensitivity: sens,
          motion_min_event_sec: minEvent, motion_cooldown_sec: cooldown,
          motion_zones_detect: zones.detect, motion_zones_ignore: zones.ignore,
        })}>
        Сохранить
      </button>
    </div>
  );
}

/* ---------------- Хранилище (ТЗ §48) ---------------- */
interface StorageStats {
  total_bytes: number;
  free_bytes: number;
  archive_bytes: number;
  non_archive_bytes: number;
  usage_percent: number;
  archive_missing: boolean;
  disk_full: boolean;
  disk_failed: boolean;
  oldest_recording?: string;
  newest_recording?: string;
}

function StorageTab() {
  const { settings, error } = useSettings();
  const [stats, setStats] = useState<StorageStats | null>(null);
  const statsError = useLoad(useCallback(() => apiJson<StorageStats>("/api/storage").then(setStats), []));
  if (!settings || !stats) return <Loading error={error || statsError} rows={6} />;
  return <StorageForm s={settings} stats={stats} />;
}

function StorageForm({ s, stats }: { s: Settings; stats: StorageStats }) {
  const [missing, setMissing] = useState(stats.archive_missing);
  const [forgetMsg, setForgetMsg] = useState("");
  const [maxUsage, setMaxUsage] = useState(Math.round(Number(s.max_storage_usage ?? 0.9) * 100));
  const [minFree, setMinFree] = useState(Math.round(Number(s.min_free_space ?? 0.1) * 100));
  const [overwrite, setOverwrite] = useState(s.overwrite_enabled !== false);
  const { msg, busy, save } = useSave(s);

  async function forget() {
    if (!confirm("Убрать из списка видео и события, которые остались на прежнем диске?")) return;
    try {
      await apiJson("/api/storage/forget", { method: "POST" });
      setMissing(false);
      setForgetMsg("Прежний архив убран из списка");
    } catch (e) {
      setForgetMsg(errText(e));
    }
  }

  const gb = (b: number) => (b / 1024 ** 3).toFixed(1) + " ГБ";
  const date = (iso?: string) =>
    iso
      ? new Date(iso).toLocaleString("ru-RU", { day: "numeric", month: "long", hour: "2-digit", minute: "2-digit" })
      : "нет";
  // M5: диск может быть заполнен данными, не относящимися к архиву:
  // тогда чистка удалит записи «впустую», это надо показывать админу
  const nonArchiveHigh = stats.total_bytes > 0 && stats.non_archive_bytes / stats.total_bytes > 0.15;

  return (
    <div className={card}>
      {missing && (
        <>
          <p role="alert" className="text-sm text-red-600">
            Прежних видео на диске нет. Проверьте, подключён ли диск с архивом, и перезапустите систему. Новые
            видео пока сохраняются на другой диск. Если прежнего диска больше не будет, уберите его видео из списка.
          </p>
          <button className={btnLight + " self-start"} onClick={forget}>Убрать прежний архив из списка</button>
        </>
      )}
      {forgetMsg && <p role="status" className="text-sm text-neutral-600">{forgetMsg}</p>}
      {stats.disk_full && (
        <p role="alert" className="text-sm text-red-600">
          На диске кончилось место, запись остановлена. Освободите его или включите ниже удаление старых записей:
          запись продолжится сама в течение минуты.
        </p>
      )}
      {stats.disk_failed && (
        <p role="alert" className="text-sm text-red-600">
          Видео не записывается: диск с архивом не принимает файлы. Скорее всего, он неисправен или из-за ошибок
          перешёл в режим «только чтение». Подробности покажет команда dmesg на сервере. Когда диск заработает,
          запись продолжится сама.
        </p>
      )}
      <Row label="Занято на диске" value={`${stats.usage_percent}%`} />
      <Row label="Всего" value={gb(stats.total_bytes)} />
      <Row label="Свободно" value={gb(stats.free_bytes)} />
      <Row label="Размер архива" value={gb(stats.archive_bytes)} />
      <Row label="Самая старая запись" value={date(stats.oldest_recording)} />
      <Row label="Последняя запись" value={date(stats.newest_recording)} />
      {nonArchiveHigh && (
        <p className="text-sm text-red-600">
          {gb(stats.non_archive_bytes)} занято данными вне архива: система, база, другие файлы. Если место
          кончится, старые записи удалятся, но этот объём не освободится. Проверьте, что занимает диск.
        </p>
      )}
      <hr />
      <Toggle label="Удалять старые записи, когда место кончается" checked={overwrite} onChange={setOverwrite} />
      {!overwrite && (
        <p role="alert" className="text-sm text-red-600">
          Когда диск заполнится, новые записи перестанут сохраняться.
        </p>
      )}
      <Field label="Максимальное заполнение диска, %">
        <input className={input} type="number" min={50} max={95} value={maxUsage}
          onChange={(e) => setMaxUsage(Number(e.target.value))} />
      </Field>
      <Field label="Минимальный свободный объём, %">
        <input className={input} type="number" min={5} max={50} value={minFree}
          onChange={(e) => setMinFree(Number(e.target.value))} />
      </Field>
      {msg && <p role="status" className="text-sm text-neutral-600">{msg}</p>}
      <button className={btn} disabled={busy}
        onClick={() => save({
          max_storage_usage: maxUsage / 100, min_free_space: minFree / 100, overwrite_enabled: overwrite,
        })}>
        Сохранить
      </button>
    </div>
  );
}

function Row({ label, value }: { label: string; value: string }) {
  return (
    <div className="flex justify-between gap-4">
      <span className="text-neutral-500">{label}</span>
      <span className="text-right font-medium">{value}</span>
    </div>
  );
}

/* ---------------- Пользователи (ТЗ §49) ---------------- */
interface UserRow { id: number; username: string; role: string; enabled: boolean }

const ROLE_RU: Record<string, string> = { USER: "Пользователь", ADMIN: "Администратор" };

function UsersTab() {
  const { user: me } = useAuth();
  const [users, setUsers] = useState<UserRow[] | null>(null);
  const [newName, setNewName] = useState("");
  const [newPass, setNewPass] = useState("");
  const [newRole, setNewRole] = useState("USER");
  const [msg, setMsg] = useState("");
  const [passFor, setPassFor] = useState<UserRow | null>(null);
  const [pass, setPass] = useState("");
  const [busy, setBusy] = useState(false);

  const load = useCallback(
    () => apiJson<{ users: UserRow[] }>("/api/admin/users").then((r) => setUsers(r.users)),
    []
  );
  const loadError = useLoad(load);

  async function run(path: string, method: string, body: object | undefined, done: string) {
    if (busy) return false; // второе нажатие вернуло бы ошибку поверх удачного первого
    setBusy(true);
    setMsg("");
    try {
      await apiJson(path, { method, body: body && JSON.stringify(body) });
      setMsg(done + (await reread(load)));
      return true;
    } catch (e) {
      setMsg(errText(e));
      return false;
    } finally {
      setBusy(false);
    }
  }
  const patch = (u: UserRow, body: object, done: string) => run(`/api/admin/users/${u.id}`, "PATCH", body, done);

  async function create(e: React.FormEvent) {
    e.preventDefault();
    const body = { username: newName, password: newPass, role: newRole };
    if (await run("/api/admin/users", "POST", body, `Пользователь ${newName} создан`)) {
      setNewName("");
      setNewPass("");
    }
  }

  async function changePassword(e: React.FormEvent) {
    e.preventDefault();
    // смена пароля завершает все сеансы этого пользователя
    if (passFor && (await patch(passFor, { password: pass }, `Пароль для ${passFor.username} изменён`))) {
      setPassFor(null);
      setPass("");
    }
  }

  if (!users) return <Loading error={loadError} />;

  return (
    <div className={card}>
      <ul className="flex flex-col gap-2">
        {users.map((u) => (
          <li key={u.id} className="flex flex-col gap-2 rounded-xl bg-neutral-50 p-3">
            <span>
              {u.username}{" "}
              <span className="text-sm text-neutral-500">
                {ROLE_RU[u.role] ?? u.role}{u.id === me?.id && ", это вы"}
              </span>
              {!u.enabled && <span className="ml-2 text-sm text-red-600">отключён</span>}
            </span>
            <span className="flex flex-wrap gap-x-4 gap-y-2 text-sm text-neutral-600">
              <button disabled={busy} onClick={() => { setPassFor(passFor?.id === u.id ? null : u); setPass(""); }}>
                Сменить пароль
              </button>
              {u.id !== me?.id && (
                <>
                  <button disabled={busy} onClick={() => patch(u, { role: u.role === "ADMIN" ? "USER" : "ADMIN" }, "Права изменены")}>
                    {u.role === "ADMIN" ? "Снять права администратора" : "Сделать администратором"}
                  </button>
                  <button disabled={busy} onClick={() => patch(u, { enabled: !u.enabled }, "Сохранено")}>
                    {u.enabled ? "Отключить" : "Включить"}
                  </button>
                  <button className="text-red-600" disabled={busy}
                    onClick={() => {
                      if (confirm(`Удалить пользователя ${u.username}?`))
                        run(`/api/admin/users/${u.id}`, "DELETE", undefined, "Пользователь удалён");
                    }}>
                    Удалить
                  </button>
                </>
              )}
            </span>
            {passFor?.id === u.id && (
              <form className="flex gap-2" onSubmit={changePassword}>
                <input className={input} type="password" autoComplete="new-password" minLength={8} required
                  placeholder="Новый пароль (минимум 8 символов)" value={pass}
                  onChange={(e) => setPass(e.target.value)} />
                <button className={btn} disabled={busy}>Сменить</button>
              </form>
            )}
          </li>
        ))}
      </ul>
      {msg && <p role="status" className="text-sm text-neutral-600">{msg}</p>}

      <hr />
      <form className="flex flex-col gap-3" onSubmit={create}>
        <input className={input} placeholder="Новый пользователь" autoComplete="off" autoCapitalize="none" required maxLength={64}
          value={newName} onChange={(e) => setNewName(e.target.value)} />
        <input className={input} type="password" autoComplete="new-password" minLength={8} required
          placeholder="Пароль (минимум 8 символов)" value={newPass} onChange={(e) => setNewPass(e.target.value)} />
        <select className={input} aria-label="Роль" value={newRole} onChange={(e) => setNewRole(e.target.value)}>
          <option value="USER">Пользователь</option>
          <option value="ADMIN">Администратор</option>
        </select>
        <button className={btn} disabled={busy}>Создать</button>
      </form>
    </div>
  );
}

/* ---------------- Система (ТЗ §50) ---------------- */
// Русские подписи статусов — backend отдаёт машинные значения
const STATUS_RU: Record<string, Record<string, string>> = {
  camera: { connected: "Подключена", disconnected: "Недоступна", reconnecting: "Переподключение…" },
  recording: { running: "Идёт запись", armed: "Ждёт движения", stopped: "Остановлена", error: "Ошибка" },
  motion: { enabled: "Включена", disabled: "Выключена" },
  database: { ok: "ОК", error: "Ошибка" },
  backend: { ok: "ОК", error: "Ошибка" },
};

function SystemTab() {
  const [status, setStatus] = useState<Record<string, string | number> | null>(null);
  const [error, setError] = useState("");

  useEffect(() => {
    const load = () =>
      apiJson<Record<string, string | number>>("/api/system/status")
        .then((s) => { setStatus(s); setError(""); })
        // прежние «ОК» при упавшей базе вводили бы в заблуждение
        .catch((e) => { setStatus(null); setError(errText(e)); });
    load();
    const t = setInterval(load, 10000);
    return () => clearInterval(t);
  }, []);

  if (!status) return <Loading error={error} rows={7} />;

  const ru = (key: string) => STATUS_RU[key]?.[String(status[key])] ?? String(status[key]);

  // русская плюрализация: 1 день / 2 дня / 5 дней
  const plural = (n: number, one: string, few: string, many: string) => {
    const m10 = n % 10, m100 = n % 100;
    if (m10 === 1 && m100 !== 11) return one;
    if (m10 >= 2 && m10 <= 4 && (m100 < 12 || m100 > 14)) return few;
    return many;
  };
  const formatUptime = (sec: number) => {
    const d = Math.floor(sec / 86400), h = Math.floor((sec % 86400) / 3600), m = Math.floor((sec % 3600) / 60);
    const parts: string[] = [];
    if (d) parts.push(`${d} ${plural(d, "день", "дня", "дней")}`);
    if (h) parts.push(`${h} ${plural(h, "час", "часа", "часов")}`);
    if (m || parts.length === 0) parts.push(`${m} ${plural(m, "минута", "минуты", "минут")}`);
    return parts.join(" ");
  };

  return (
    <div className={card}>
      <Row label="Камера" value={ru("camera")} />
      <Row label="Запись" value={ru("recording")} />
      <Row label="Детекция движения" value={ru("motion")} />
      <Row label="Диск занят" value={`${status.storage_percent}%`} />
      <Row label="База данных" value={ru("database")} />
      <Row label="Backend" value={ru("backend")} />
      {typeof status.uptime_sec === "number" && (
        <Row label="Аптайм" value={formatUptime(status.uptime_sec)} />
      )}
    </div>
  );
}

/* ---------------- Логи (просмотр backend.log) ---------------- */
const LOG_LEVELS = ["все", "info", "warning", "error", "debug"] as const;

function LogsTab() {
  const [lines, setLines] = useState<string[] | null>(null);
  const [filter, setFilter] = useState<(typeof LOG_LEVELS)[number]>("все");
  const [auto, setAuto] = useState(true);
  const [error, setError] = useState("");

  useEffect(() => {
    let alive = true;
    const load = () =>
      apiJson<{ lines: string[] }>("/api/admin/logs?lines=500")
        .then((r) => { if (alive) { setLines(r.lines); setError(""); } })
        .catch((e) => { if (alive) setError(e.message); });
    load();
    if (!auto) return () => { alive = false; };
    const t = setInterval(load, 5000);
    return () => { alive = false; clearInterval(t); };
  }, [auto]);

  if (!lines) return <Loading error={error} rows={8} />;

  // фильтр по уровню: строка вида "[...] [info] сообщение"
  const shown = filter === "все"
    ? lines
    : lines.filter((l) => l.includes(`[${filter}]`));

  return (
    <div className={card}>
      <div className="flex flex-wrap items-center gap-3">
        <select
          value={filter}
          onChange={(e) => setFilter(e.target.value as typeof filter)}
          className="rounded-xl border border-neutral-200 bg-white px-3 py-2"
        >
          {LOG_LEVELS.map((l) => (
            <option key={l} value={l}>{l === "все" ? "Все уровни" : l}</option>
          ))}
        </select>
        <label className="flex items-center gap-2 text-sm">
          <input type="checkbox" checked={auto} onChange={(e) => setAuto(e.target.checked)} />
          Обновлять каждые 5 сек
        </label>
        <span className="text-sm text-neutral-400">{shown.length} строк</span>
      </div>
      {error && <p className="text-sm text-red-600">{error}</p>}
      <pre className="max-h-[60vh] overflow-auto rounded-xl bg-neutral-900 p-3 text-xs leading-5 text-neutral-100">
        {shown.length ? shown.join("\n") : "Лог пуст"}
      </pre>
    </div>
  );
}

"use client";

// HLS-плеер: hls.js (MSE), в Safari на iPhone — нативный HLS.
import { api } from "@/lib/api";
import Hls from "hls.js";
import { useEffect, useRef, useState } from "react";

const RETRY_MS = 3000;
const STUCK_MS = 30_000; // больше паузы между кусками у камер с H.264+
const CODEC_ERROR =
  "Браузер не умеет показывать этот формат видео. Скорее всего, камера пишет в H.265: " +
  "переключите её на H.264 или откройте страницу в Safari или Edge.";

interface Props {
  src: string;
  live?: boolean;
  controls?: boolean;
  rate?: number;
  startAt?: number; // с какой секунды начать
  videoRef?: React.RefObject<HTMLVideoElement | null>;
  onTime?: (sec: number) => void;
  onEnded?: () => void;
  onFail?: () => void; // это видео больше не заиграет, нужен новый src
  onLost?: () => void; // видео шло, но его убрали с сервера
}

export default function HlsPlayer({ src, live = false, controls = true, rate = 1, startAt = 0, videoRef, onTime, onEnded, onFail, onLost }: Props) {
  const ownRef = useRef<HTMLVideoElement>(null);
  const ref = videoRef ?? ownRef;
  const [ready, setReady] = useState(false);
  const [error, setError] = useState("");
  const [blocked, setBlocked] = useState(false); // браузер ждёт нажатия, прежде чем играть
  const handlers = useRef({ onFail, onLost });
  handlers.current = { onFail, onLost };
  const [aspect, setAspect] = useState(16 / 9);

  useEffect(() => {
    const video = ref.current;
    if (!video) return;
    setReady(false);
    setError("");
    setBlocked(false);

    let worked = false;
    let unplayable = false;
    // Эфир мог пойти снова уже после ошибки. При незнакомом кодеке играет один звук, и причину
    // чёрного экрана убирать нельзя
    const onPlaying = () => {
      if (!unplayable) setError("");
    };
    video.addEventListener("playing", onPlaying);
    const fail = (text: string) => {
      setError(text);
      handlers.current.onFail?.();
    };
    // копию для просмотра сервер хранит не вечно: после долгой паузы её уже нет
    const lost = () => {
      if (worked && handlers.current.onLost) handlers.current.onLost();
      else fail("Запись больше недоступна, выберите время заново");
    };
    let retry: ReturnType<typeof setTimeout> | undefined;
    const later = (fn: () => void) => {
      clearTimeout(retry);
      retry = setTimeout(fn, RETRY_MS);
    };
    // iPhone в режиме энергосбережения и строгие настройки браузера не дают видео начаться самому
    const play = () => video.play().catch((e) => setBlocked(e?.name === "NotAllowedError"));
    // Эфир обязан идти сам: если картинка встала без ошибки, начинаем заново
    const watch = (restart: () => void) => {
      let last = -1;
      let since = Date.now();
      return setInterval(() => {
        if (video.paused || video.currentTime !== last) {
          last = video.currentTime;
          since = Date.now();
        } else if (Date.now() - since > STUCK_MS) {
          since = Date.now();
          restart();
        }
      }, 1000);
    };

    // Приоритет — hls.js: некоторые Chromium отвечают "maybe" на
    // canPlayType(mpegurl), но нативно HLS не играют. Нативный — только fallback.
    if (Hls.isSupported()) {
      // liveDurationInfinity: иначе длина эфира равна последнему полученному куску. При обрыве связи
      // видео до него доигрывает, и Safari считает это концом ролика: ставит паузу и сам не продолжает
      const hls = new Hls(
        live ? { liveSyncDurationCount: 3, maxLiveSyncPlaybackRate: 1.5, liveDurationInfinity: true } : { startPosition: startAt },
      );
      // Кусок эфира не короче паузы между опорными кадрами. У камер с H.264+ это 20 с, и
      // запас в три куска означал бы минуту отставания
      hls.on(Hls.Events.MANIFEST_LOADED, (_e, data) => {
        if (live && (data.levels[0]?.details?.targetduration ?? 0) > 6) hls.config.liveSyncDurationCount = 1;
      });
      let mediaErrors = 0;
      hls.loadSource(src);
      hls.attachMedia(video);
      hls.on(Hls.Events.MANIFEST_PARSED, play);
      hls.on(Hls.Events.FRAG_BUFFERED, () => {
        mediaErrors = 0;
        worked = true;
      });
      // Автовосстановление (ТЗ §57): камера может отваливаться и возвращаться,
      // плеер не должен требовать F5
      hls.on(Hls.Events.ERROR, (_e, data) => {
        const d = Hls.ErrorDetails;
        if (
          data.details === d.MANIFEST_INCOMPATIBLE_CODECS_ERROR ||
          data.details === d.BUFFER_ADD_CODEC_ERROR ||
          data.details === d.BUFFER_INCOMPATIBLE_CODECS_ERROR
        ) {
          unplayable = true;
          fail(CODEC_ERROR);
          hls.stopLoad();
          return;
        }
        const code = data.response?.code ?? 0;
        if (code === 401) {
          hls.stopLoad();
          window.location.href = "/login"; // как в lib/api: сессия кончилась
          return;
        }
        // сам hls.js повторял бы запрос ещё полминуты
        if (!live && code >= 400 && code < 500) {
          hls.stopLoad();
          lost();
          return;
        }
        if (!data.fatal) return;
        if (data.type === Hls.ErrorTypes.MEDIA_ERROR) {
          if (++mediaErrors <= 3) hls.recoverMediaError();
          else fail("Не удалось воспроизвести видео");
          return;
        }
        // сразу после старта трансляции плейлиста ещё нет (404). startLoad()
        // без загруженного плейлиста ничего не делает — нужен loadSource
        if (live) later(() => hls.loadSource(src));
        else if (data.details === d.MANIFEST_LOAD_ERROR || data.details === d.MANIFEST_LOAD_TIMEOUT)
          later(() => hls.loadSource(src));
        else later(() => hls.startLoad());
      });
      const watchdog = live ? watch(() => hls.loadSource(src)) : undefined;
      return () => {
        clearInterval(watchdog);
        clearTimeout(retry);
        video.removeEventListener("playing", onPlaying);
        hls.destroy();
      };
    }

    if (video.canPlayType("application/vnd.apple.mpegurl")) {
      const load = () => {
        video.src = src;
        play();
      };
      const toStart = () => {
        worked = true;
        if (startAt > 0) video.currentTime = startAt;
      };
      video.addEventListener("loadedmetadata", toStart);
      let fails = 0;
      const onError = () => {
        // Код ответа здесь не узнать. Если кончилась сессия, этот запрос откроет страницу входа
        api("/api/auth/me").catch(() => {});
        // В архиве это обрыв связи или уже удалённая копия
        if (live || (!worked && ++fails <= 3)) later(load);
        else if (worked && handlers.current.onLost) lost();
        else fail("Не удалось воспроизвести видео");
      };
      video.addEventListener("error", onError);
      load();
      const watchdog = live ? watch(load) : undefined;
      return () => {
        clearInterval(watchdog);
        clearTimeout(retry);
        video.removeEventListener("playing", onPlaying);
        video.removeEventListener("loadedmetadata", toStart);
        video.removeEventListener("error", onError);
        video.removeAttribute("src");
        video.load();
      };
    }
    setError("Браузер не поддерживает потоковое видео");
    return () => video.removeEventListener("playing", onPlaying);
  }, [src, live, startAt, ref]);

  // скорость сбрасывается при смене источника — выставляем и по умолчанию
  useEffect(() => {
    const video = ref.current;
    if (!video) return;
    video.defaultPlaybackRate = rate;
    video.playbackRate = rate;
  }, [rate, src, ref]);

  return (
    <div className="relative overflow-hidden rounded-2xl bg-black shadow-sm" style={{ aspectRatio: aspect }}>
      <video
        ref={ref}
        controls={controls}
        muted={live}
        playsInline
        className="h-full w-full"
        onLoadedMetadata={(e) => {
          const v = e.currentTarget;
          if (v.videoWidth && v.videoHeight) setAspect(v.videoWidth / v.videoHeight);
        }}
        onPlaying={() => {
          setReady(true);
          setBlocked(false);
        }}
        onLoadedData={() => setReady(true)}
        onTimeUpdate={(e) => onTime?.(e.currentTarget.currentTime)}
        onEnded={onEnded}
      />
      {error ? (
        <p className="absolute inset-0 flex items-center justify-center bg-neutral-900 p-6 text-center text-sm text-neutral-200">
          {error}
        </p>
      ) : blocked ? (
        // z-10: в редакторе зон поверх видео лежит слой для рисования
        <button
          type="button"
          className="absolute inset-0 z-10 flex items-center justify-center text-white"
          onClick={() => ref.current?.play().catch(() => {})}
        >
          <span className="rounded-xl bg-neutral-900/80 px-5 py-3">Включить видео</span>
        </button>
      ) : (
        !ready && (
          <p className="pointer-events-none absolute inset-0 flex items-center justify-center text-sm text-neutral-400">
            <span className="animate-pulse-soft">Подключение к видео…</span>
          </p>
        )
      )}
    </div>
  );
}

"use client";

// Проверка авторизации: возвращает пользователя или редиректит на /login.
// Если setup не завершён — редирект на /setup.
//
// Авторизованный пользователь кэшируется на уровне модуля: при SPA-переходах
// страница монтируется заново, и без кэша каждый раз 2 запроса (setup/status +
// auth/me) держали бы страницу пустой (белый экран). С кэшем рендер мгновенный,
// а сессия ревалидируется в фоне — 401/протухшая сессия всё равно разлогинит.
import { useRouter } from "next/navigation";
import { useEffect, useState } from "react";

export interface User {
  id: number;
  username: string;
  role: "USER" | "ADMIN";
}

let cachedUser: User | null = null;

// Сброс кэша при logout — иначе страницы продолжат рендериться для
// разлогиненного пользователя до фоновой ревалидации.
export function clearAuthCache() {
  cachedUser = null;
}

const RETRY_MS = 3000;
// сервер выключен целиком: браузер сам ждал бы ответа минуты
const TIMEOUT_MS = 8000;

// AbortSignal.timeout короче, но его нет в iOS 15
function fetchWithTimeout(url: string): Promise<Response> {
  const abort = new AbortController();
  const timer = setTimeout(() => abort.abort(), TIMEOUT_MS);
  return fetch(url, { signal: abort.signal }).finally(() => clearTimeout(timer));
}

// offline: сервер или база не отвечают (перезапуск, обновление). Это не повод
// отправлять человека на страницу входа: ждём и пробуем снова
export function useAuth(): { user: User | null; loading: boolean; offline: boolean } {
  const [user, setUser] = useState<User | null>(cachedUser);
  const [loading, setLoading] = useState(!cachedUser);
  const [offline, setOffline] = useState(false);
  const router = useRouter();

  useEffect(() => {
    let alive = true;
    let retry: ReturnType<typeof setTimeout> | undefined;
    const check = async () => {
      try {
        const setup = await fetchWithTimeout("/api/setup/status").then((r) => r.json());
        if (!alive) return;
        // именно false: при сбое базы приходит ошибка без этого поля, и
        // отправлять настроенную систему в мастер установки нельзя
        if (setup.completed === false) {
          router.replace("/setup");
          return;
        }
        const res = await fetchWithTimeout("/api/auth/me");
        if (!alive) return;
        if (res.status === 401) {
          cachedUser = null;
          setUser(null);
          router.replace("/login");
          return;
        }
        if (!res.ok) throw new Error("auth check failed");
        const fresh: User = await res.json();
        // тот же пользователь — тот же объект: иначе фоновая проверка
        // перезапускает на странице все эффекты, зависящие от user
        if (JSON.stringify(fresh) !== JSON.stringify(cachedUser)) cachedUser = fresh;
        setUser(cachedUser);
        setOffline(false);
        setLoading(false);
      } catch {
        // с кэшем страница уже показана, фоновые запросы сами уйдут на /login при 401
        if (!alive || cachedUser) return;
        setOffline(true);
        retry = setTimeout(check, RETRY_MS);
      }
    };
    check();
    return () => {
      alive = false;
      clearTimeout(retry);
    };
  }, [router]);

  return { user, loading, offline };
}

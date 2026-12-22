// Хелпер для API-запросов. 401 → редирект на логин.
export async function api(path: string, options?: RequestInit): Promise<Response> {
  const res = await fetch(path, {
    credentials: "same-origin",
    headers: { "Content-Type": "application/json" },
    ...options,
  }).catch(() => {
    throw new Error("Нет связи с сервером"); // у браузера здесь «Failed to fetch»
  });
  if (
    res.status === 401 &&
    typeof window !== "undefined" &&
    !window.location.pathname.startsWith("/login")
  ) {
    window.location.href = "/login";
  }
  return res;
}

export async function apiJson<T = unknown>(path: string, options?: RequestInit): Promise<T> {
  const res = await api(path, options);
  if (!res.ok) {
    const body = await res.json().catch(() => ({}));
    throw new Error((body as { error?: string }).error ??
      (res.status >= 502 ? "Сервер не отвечает, попробуйте через минуту" : `Ошибка ${res.status}`));
  }
  return res.json() as Promise<T>;
}

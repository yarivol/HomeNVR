// Заглушки на время загрузки: повторяют размеры будущего контента, чтобы он не прыгал
export function SkeletonRows({ rows = 4, className = "h-10" }: { rows?: number; className?: string }) {
  return (
    <div className="flex flex-col gap-3" aria-busy="true" aria-label="Загрузка">
      {Array.from({ length: rows }, (_, i) => (
        <div key={i} className={`skeleton rounded-xl ${className}`} />
      ))}
    </div>
  );
}

export function PageSkeleton() {
  return (
    <main className="mx-auto flex min-h-screen w-full max-w-2xl flex-col gap-6 p-4 pb-10">
      <div className="skeleton mt-2 h-8 w-40 rounded-lg" />
      <div className="skeleton aspect-video rounded-2xl" />
      <SkeletonRows rows={3} className="h-16" />
    </main>
  );
}

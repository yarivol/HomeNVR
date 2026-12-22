# --- Сборка ---
FROM debian:13 AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake git ca-certificates pkg-config \
    libasio-dev \
    nlohmann-json3-dev \
    libspdlog-dev \
    libpqxx-dev libpq-dev \
    libargon2-dev \
    libssl-dev \
    libcurl4-openssl-dev \
    libpugixml-dev \
    libavformat-dev libavcodec-dev libavutil-dev \
    libswscale-dev libswresample-dev \
    libopencv-dev \
    curl \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

# -j2: на слабых VM параллельная сборка C++ падает от нехватки RAM (ICE)
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build -j2

# --- Модульные тесты: docker build --target test . ---
# обычная сборка этот этап пропускает
FROM build AS test
# ffmpeg делает ролики для проверки чтения архива
RUN apt-get update && apt-get install -y --no-install-recommends ffmpeg \
    && rm -rf /var/lib/apt/lists/*
RUN cmake -B build -DHOMENVR_TESTS=ON \
    && cmake --build build -j2 --target unit-tests \
    && build/unit-tests

# --- Запуск ---
FROM debian:13

# -dev пакеты подтягивают нужные runtime-библиотеки;
# curl нужен для healthcheck в docker-compose
RUN apt-get update && apt-get install -y --no-install-recommends \
    libpqxx-dev libspdlog-dev libargon2-dev \
    libssl-dev libcurl4-openssl-dev libpugixml-dev \
    libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev \
    libopencv-dev \
    ffmpeg \
    curl \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /src/build/homenvr-backend /usr/local/bin/homenvr-backend
COPY db /app/db

EXPOSE 8080
CMD ["homenvr-backend"]

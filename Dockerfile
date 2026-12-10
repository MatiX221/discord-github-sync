# syntax=docker/dockerfile:1

FROM debian:bookworm-slim AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    cmake \
    git \
    libmariadb-dev \
    libsqlite3-dev \
    libssl-dev \
    ninja-build \
    pkg-config \
    zlib1g-dev \
  && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY src ./src

RUN cmake -S /src -B /build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_LTO=ON \
  && cmake --build /build --target discord-github-sync -j"$(nproc)" \
  && strip --strip-unneeded /build/discord-github-sync || true

FROM debian:bookworm-slim AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    libmariadb3 \
    libsqlite3-0 \
    libssl3 \
    zlib1g \
  && rm -rf /var/lib/apt/lists/* \
  && groupadd --gid 10001 syncbot \
  && useradd --uid 10001 --gid syncbot --home-dir /data --no-create-home --shell /usr/sbin/nologin syncbot \
  && mkdir -p /data \
  && chown -R syncbot:syncbot /data

COPY --from=builder /build/discord-github-sync /usr/local/bin/discord-github-sync

ENV PORT=8080 \
    WEBHOOK_HOST=0.0.0.0 \
    DB_URI=/data/sync.db

VOLUME ["/data"]
EXPOSE 8080

USER syncbot
WORKDIR /data

ENTRYPOINT ["/usr/local/bin/discord-github-sync"]

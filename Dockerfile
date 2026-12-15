# syntax=docker/dockerfile:1

FROM debian:bookworm-slim AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    ccache \
    cmake \
    git \
    libbson-dev \
    libmariadb-dev \
    libmongoc-dev \
    libpq-dev \
    libsqlite3-dev \
    libssl-dev \
    ninja-build \
    pkg-config \
    zlib1g-dev \
  && rm -rf /var/lib/apt/lists/*

ENV CCACHE_DIR=/root/.cache/ccache \
    CCACHE_MAXSIZE=2G \
    CCACHE_COMPILERCHECK=content

WORKDIR /src
COPY CMakeLists.txt ./
COPY cmake ./cmake

# Pre-fetch and compile third-party FetchContent dependencies (DPP + cpp-httplib)
# before copying src/ so application code edits reuse this cached layer.
RUN mkdir -p src/adapters src/storage src/auth \
  && printf 'namespace syncbot { void _cache_stub() {} }\n' > src/adapters/_cache_stub.cpp \
  && printf 'int main() { return 0; }\n' > src/main.cpp

RUN --mount=type=cache,target=/root/.cache/ccache \
    cmake -S /src -B /build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DENABLE_LTO=ON \
      -DCMAKE_C_COMPILER_LAUNCHER=ccache \
      -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
    && cmake --build /build --target dpp -j"$(nproc)" \
    && rm -rf /src/src

ARG PROJECT_VERSION=""
ARG GIT_COMMIT_SHA=""

COPY src ./src

RUN --mount=type=cache,target=/root/.cache/ccache \
    cmake -S /src -B /build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DENABLE_LTO=ON \
      -DCMAKE_C_COMPILER_LAUNCHER=ccache \
      -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
      -DPROJECT_VERSION="${PROJECT_VERSION}" \
      -DGIT_COMMIT_SHA="${GIT_COMMIT_SHA}" \
    && cmake --build /build --target discord-github-sync -j"$(nproc)"

FROM debian:bookworm-slim AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    curl \
    libbson-1.0-0 \
    libmariadb3 \
    libmongoc-1.0-0 \
    libpq5 \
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

HEALTHCHECK --interval=30s --timeout=5s --start-period=15s --retries=3 \
  CMD curl -fsS "http://127.0.0.1:${PORT:-8080}/health" >/dev/null || exit 1

USER syncbot
WORKDIR /data

ENTRYPOINT ["/usr/local/bin/discord-github-sync"]

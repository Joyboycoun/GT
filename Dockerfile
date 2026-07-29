# ============================================================
# Dockerfile — builds and runs the GCTU Campus Eats server.
# ------------------------------------------------------------
# Two stages:
#   1. "build"  — has all the compilers/dev headers (cmake, g++,
#      Boost, OpenSSL, libcurl) needed to compile gctu_server.
#   2. final     — a slim image that only has what's needed to RUN
#      the already-compiled binary. Keeps the deployed image small.
# ============================================================

# ---------- Stage 1: build ----------
FROM ubuntu:24.04 AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
    cmake \
    g++ \
    make \
    libboost-all-dev \
    libssl-dev \
    libcurl4-openssl-dev \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY . .

RUN cmake -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build --parallel

# ---------- Stage 2: runtime ----------
FROM ubuntu:24.04

RUN apt-get update && apt-get install -y --no-install-recommends \
    libboost-system1.83.0 \
    libssl3 \
    libcurl4 \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

# Only bring over what the running server actually needs:
# the compiled binary + the frontend it serves from disk.
COPY --from=build /app/build/gctu_server ./gctu_server
COPY --from=build /app/frontend ./frontend

# Render/Fly/Railway set $PORT at runtime; Crow is hardcoded to 18080
# in main() (app.port(18080)...), so we expose that fixed port and
# tell the platform to route to it (see README/platform settings).
EXPOSE 18080

CMD ["./gctu_server"]

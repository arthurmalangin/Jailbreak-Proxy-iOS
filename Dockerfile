# Build stage: compile tunneld against the system libssl.
FROM debian:bookworm-slim AS build

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
        build-essential \
        libssl-dev \
        ca-certificates \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY common/ common/
COPY server/ server/
COPY agent/  agent/
COPY Makefile .

# Only build tunneld (the agent has no purpose inside the VPS container).
RUN make build/tunneld \
 && strip build/tunneld

# Runtime stage: minimal image with just libssl3 and a non-root user.
FROM debian:bookworm-slim AS runtime

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
        libssl3 \
        ca-certificates \
        tini \
        curl \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --uid 10001 --home /app --shell /usr/sbin/nologin mobproxy \
 && mkdir -p /app/certs \
 && chown -R mobproxy:mobproxy /app

WORKDIR /app
COPY --from=build /src/build/tunneld /app/tunneld

USER mobproxy

ENV MP_CERT=/app/certs/server.crt \
    MP_KEY=/app/certs/server.key \
    MP_CA=/app/certs/ca.crt \
    MP_AGENT_PORT=7000 \
    MP_SOCKS_PORT=1080 \
    MP_ADMIN_PORT=7001

EXPOSE 1080 7000 7001

# tini = PID1 reaper + clean signal propagation (SIGTERM -> graceful).
ENTRYPOINT ["/usr/bin/tini", "--", "/app/tunneld"]

# Jailbreak-Proxy-iOS

Turn a **jailbroken iPhone** (or rooted Android) into a residential **4G/5G mobile
SOCKS5 proxy**, with on-demand **IP rotation** via airplane-mode cycling.

Everything is hand-written in **C** (server + on-device agent), with **OpenSSL**
as the only dependency. No third-party proxy services.

```
┌─ Client (Shadowrocket / curl / app) ─┐
│  SOCKS5 + user/pass                    │
└───────────────┬────────────────────────┘
                │ SOCKS5 (TCP)
                ▼
┌─ VPS: tunneld (Docker) ─────────────────────────┐
│  :1080  public SOCKS5                            │
│  :7000  accepts ONE agent over mTLS              │
│  :7001  admin API (rotation), loopback-only      │
└───────────────┬──────────────────────────────────┘
                │ single mTLS tunnel (multiplexed, flow-controlled)
                ▼
┌─ Phone: agentd ─────────────────────────────────┐
│  outbound TLS connection to the VPS              │
│  opens the requested TCP connections over 4G/5G  │
│  rotates IP by toggling airplane mode (tweak)    │
└──────────────────────────────────────────────────┘
```

The VPS has **no** mobile exit of its own: it relays traffic inside a TLS tunnel
down to the phone, which exits via its cellular connection. The IP seen by the
Internet is the phone's **mobile carrier IP**. The VPS is just a fixed, reachable
entry point (the phone sits behind carrier CGNAT and is not reachable inbound).

## Why it's fast and stable

The tunnel multiplexes N streams over a single TLS connection without letting a
slow stream stall the others, via a dedicated multiplexing engine
([`common/mux.c`](common/mux.c)):

- **Non-blocking event loop** (`poll()`) owns all local sockets; a dedicated
  TLS reader thread and a single TLS writer thread isolate the tunnel. Local I/O
  can never block the tunnel.
- **Per-stream flow control** (credits / `WINDOW_UPDATE`, see
  [`proto/PROTOCOL.md`](proto/PROTOCOL.md)) bounds memory and propagates
  backpressure end to end, so one stream can't starve the rest.
- **`TCP_NODELAY`**, single TLS record per frame, and a tunable window
  (`MP_FC_WINDOW_KIB`) for good throughput on high-latency mobile links.
- **IPv4-first resolution + DNS cache** on the agent: many CDNs advertise IPv6,
  but CGNAT mobile data is often IPv4-only — trying a dead IPv6 address first
  would stall every connection.

## Repository layout

| Path | Role |
|------|------|
| [`server/main.c`](server/main.c) | `tunneld` — VPS daemon (SOCKS5 + mTLS tunnel + admin API) |
| [`agent/main.c`](agent/main.c) | `agentd` — on-device agent (tunnel + 4G egress + rotation) |
| [`common/`](common/) | shared code: frame protocol, mux engine, TLS helpers, buffers |
| [`proto/PROTOCOL.md`](proto/PROTOCOL.md) | tunnel protocol spec (multiplexing + flow control) |
| [`ios/`](ios/) | iOS install, the **AirplaneToggle tweak** (IP rotation), launchd daemon |
| [`ios/airplane-tweak/`](ios/airplane-tweak/) | SpringBoard tweak that toggles airplane mode (**required for rotation**) |
| [`tools/`](tools/) | cert generation, infra generation, Shadowrocket configs, local test |
| `Dockerfile` / `docker-compose.example.yml` | VPS deployment |

## Requirements

**VPS:** Linux + Docker (or `make`, `gcc`, `libssl-dev` to build without Docker).
Optional: nginx + a domain to expose the rotation webhook over HTTPS.

**Phone:**
- iPhone with **palera1n rootless** jailbreak, OpenSSH, a root password set, and a
  SIM with a data plan. (A8–A11 devices, e.g. iPhone 8, work well with palera1n.)
- or a rooted Android phone (the agent is portable C; build with the NDK).

## 1. Server setup (VPS)

```bash
git clone <this-repo> Jailbreak-Proxy-iOS && cd Jailbreak-Proxy-iOS

# 1) Generate the mTLS PKI (CA + server + agent certs) into certs/
./tools/gen-certs.sh

# 2) Declare your proxies (one phone per line)
cp proxies.conf proxies.conf   # edit names/ports as needed

# 3) Generate per-proxy certs + .env (tokens) + docker-compose.yml, then deploy
./tools/gen-proxy-infra.sh deploy
```

Single-proxy quick start without the generator:

```bash
cp .env.example .env            # set strong tokens + SOCKS user/pass
cp docker-compose.example.yml docker-compose.yml
docker compose up -d --build
```

Verify:

```bash
docker compose ps
curl -s "http://127.0.0.1:7001/status?token=$MP_ADMIN_TOKEN"
# {"agent_connected":false,...}   (until a phone connects)
```

### Build without Docker

```bash
make                 # builds build/tunneld and build/agentd
make test-local      # full end-to-end self-test (integrity, anti-HoL, rotation, ...)
```

## 2. Install a phone proxy

### iPhone (palera1n rootless)

Full step-by-step guide: [`ios/INSTALL_IOS.md`](ios/INSTALL_IOS.md).

Short version (run from the VPS, with a reverse SSH tunnel from a machine on the
phone's LAN):

```bash
# On a PC on the same Wi-Fi as the iPhone: reverse-tunnel the phone's SSH to the VPS
ssh -R 2222:<IPHONE_LAN_IP>:22 user@YOUR_VPS_IP

# On the VPS: compile the agent on the device, install the AirplaneToggle tweak,
# the launchd daemon and the certs
./ios/install-ios.sh iphone1 localhost 2222
```

The installer sets up `agentd`, the **AirplaneToggle** tweak (`ellekit` dylib
injected into SpringBoard), the `airplane-ctl` CLI, the rotation script and a
launchd daemon that keeps the agent alive.

> The **AirplaneToggle tweak is required for IP rotation.** On iOS you cannot
> toggle airplane mode from a plain CLI in rootless; the only reliable method is
> a tiny dylib injected into SpringBoard (which owns `SBAirplaneModeController`),
> driven by a Darwin notification. Without it the proxy still works but the IP
> cannot be changed. See [`ios/airplane-tweak/`](ios/airplane-tweak/).

### Android (rooted)

Build the agent for arm64 with the NDK and run it as a foreground service /
`su` process, pointing `MP_SERVER_HOST`, `MP_SERVER_PORT`, `MP_AGENT_TOKEN` at
your VPS and setting `MP_BIND_IFACE` to the cellular interface (e.g.
`rmnet_data0`). The agent source is the same [`agent/main.c`](agent/main.c).

## 3. Using the proxy

```bash
curl --socks5-hostname "USER:PASS@YOUR_VPS_IP:2080" https://api.ipify.org
# -> the phone's mobile carrier IP
```

### Shadowrocket (iOS client)

Generate per-proxy configs and serve them over HTTPS:

```bash
./tools/gen-shadowrocket-configs.sh
# -> https://proxy.example.com/sr/<name>.conf
```

The generated config routes everything through the SOCKS5 proxy while keeping
the VPS itself `DIRECT`. Note that SOCKS5 only carries TCP, so UDP (e.g. QUIC)
is rejected and apps fall back to TCP.

## 4. IP rotation

Rotation cycles the phone's airplane mode (~15–25 s of downtime while the radio
re-attaches and the carrier hands out a new IP).

```bash
# Loopback (on the VPS)
curl -s "http://127.0.0.1:7001/api/rotate?token=$MP_ADMIN_TOKEN"
# {"success":true}   (fire-and-forget)
```

Over HTTPS (webhook from anywhere) using the nginx snippet
([`nginx-snippet.conf`](nginx-snippet.conf)):

```
https://proxy.example.com/proxy/<name>/rotate?token=<MP_ADMIN_TOKEN>
```

## 5. Updating

```bash
# Server
docker compose up -d --build

# iPhone agent (push latest code + recompile on-device)
./ios/update-ios.sh localhost 2222
```

## Security

- Agent ↔ server tunnel is **mTLS** (private CA, one client cert per proxy).
- Public SOCKS5 is protected by **user/pass** (RFC 1929).
- Admin API is **token-gated** and bound to loopback (expose via nginx + HTTPS).
- The container runs **non-root**, `read_only`, `cap_drop: ALL`,
  `no-new-privileges`.
- `.env` and `certs*/` hold secrets and are git-ignored — never commit them.

## Troubleshooting

| Symptom | Hint |
|---------|------|
| `no agent connected` | Agent not connected. Check `docker compose logs` and the phone's `/var/jb/tmp/agentd.log`. |
| IP is the home/box IP, not mobile | Turn off Wi-Fi on the phone (cellular only). |
| Slow / stalled connections to some hosts | The agent already does IPv4-first resolution + DNS caching. If the carrier is IPv6-only, set `MP_PREFER_IPV6=1` on the agent. |
| Single-stream throughput below the link's capacity | Raise `MP_FC_WINDOW_KIB` (e.g. 2048/4096) on **both** ends. |
| Rotation doesn't change the IP | Check the `AirplaneToggle` tweak + `airplane-ctl` on the device. |

More iOS detail: [`ios/INSTALL_IOS.md`](ios/INSTALL_IOS.md).

## Disclaimer

This project is provided for lawful use only — for example operating proxies on
hardware and mobile subscriptions you own or are authorized to use. Jailbreaking
may void warranties and carries risk. You are responsible for complying with the
terms of service of any network or platform you access, and with all applicable
laws. The authors accept no liability for misuse.

## License

[MIT](LICENSE).

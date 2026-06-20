# Installing an iOS proxy (palera1n jailbroken iPhone)

Step-by-step guide to add a new iPhone as a 4G mobile proxy.

## Requirements

- iPhone 8 (or any palera1n-compatible device: A8–A11)
- palera1n rootless installed on the iPhone
- A SIM with a data plan inserted in the iPhone
- The PC and the iPhone on the same Wi-Fi network
- SSH access to the VPS (`ssh user@YOUR_VPS_IP`)

## Components installed on the proxy iPhone

| Component | Role |
|---|---|
| `agentd` (`/var/jb/usr/bin/`) | mTLS tunnel to the VPS, egress over 4G |
| **AirplaneToggle** tweak (`com.mobproxy.airplanetoggle`) | dylib injected into SpringBoard, toggles airplane mode via a Darwin notification |
| `airplane-ctl` (`/var/jb/usr/bin/`) | CLI that sends the notification (`airplane-ctl on/off/toggle`) |
| `mobproxy-rotate.sh` | script invoked by agentd on a rotation |
| launchd daemon `com.mobproxy.agent` | keeps `agentd` alive |
| **ellekit** | rootless substrate (tweak dependency) |

> The AirplaneToggle tweak is **required** for IP rotation. Without it the proxy
> works but the IP cannot be changed. The `.deb` is prebuilt under
> `ios/airplane-tweak/packages/` and installed automatically by `install-ios.sh`.

### Why a tweak for airplane mode?

On iOS, toggling airplane mode from a plain CLI is NOT possible directly:
`activator`, `pfctl`, the SpringBoardServices private APIs in a standalone
process, etc. do not work in rootless. The only reliable method is to inject a
dylib into **SpringBoard** (which owns `SBAirplaneModeController`) and drive it
via a **Darwin notification**. That is what AirplaneToggle does (~30 lines).

## Step 1 — Jailbreak with palera1n

If not already done:

1. Download palera1n on the PC
2. Plug the iPhone in via USB and put it in DFU mode
3. Run palera1n in **rootless** mode
4. **Disable the lock passcode** (required on A11/iPhone 8)
5. After the jailbreak the iPhone reboots with Sileo installed

## Step 2 — Install SSH and dependencies

On the iPhone, open **Sileo**:

1. Search for and install: **OpenSSH**
2. Search for and install: **NewTerm** (terminal, useful for debugging)

Then open **NewTerm** on the iPhone and run:

```bash
sudo passwd root
# Set a root password (e.g. alpine123)
```

## Step 3 — Test SSH from the PC

Find the iPhone's IP: **Settings → Wi-Fi → (i)** next to the network.

In a terminal on the PC:

```bash
ssh root@<IPHONE-IP>
# Enter the root password set in step 2
# If you see "iPhone:~ root#" you're good; type "exit"
```

## Step 4 — Choose the proxy name

Check `proxies.conf` for a free slot. Example slots:

| Name     | SOCKS5 port | Agent port | Status |
|----------|-------------|------------|--------|
| iphone1  | 2080        | 8000       | free |
| iphone2  | 3080        | 9000       | free |
| iphone3  | 4080        | 10000      | free |
| iphone4  | 5080        | 11000      | free |

If you need more slots, edit `proxies.conf` and add a line:

```
iphone5  6080  12000  12001
```

Then regenerate the infra:

```bash
cd ~/Jailbreak-Proxy-iOS
./tools/gen-proxy-infra.sh deploy
```

## Step 5 — Open the SSH tunnel (PC → VPS → iPhone)

The VPS cannot reach the iPhone directly (it's on a local network). Create a
reverse SSH tunnel from the PC.

**On the PC**, open a dedicated window:

```bash
ssh -R 2222:<IPHONE-IP>:22 user@YOUR_VPS_IP
# Keep this window open for the whole installation
```

This maps VPS port 2222 → iPhone port 22.

## Step 6 — Run the install (from the VPS)

In **another SSH terminal** to the VPS:

```bash
cd ~/Jailbreak-Proxy-iOS
./ios/install-ios.sh <PROXY-NAME> localhost 2222
```

Example for iphone2:

```bash
./ios/install-ios.sh iphone2 localhost 2222
```

The script will ask for the iPhone's root password **several times** (once per
SSH/SCP command). That's expected.

The script automatically:

1. Installs clang, libssl-dev, ldid via apt
2. Copies the C sources to the iPhone
3. Compiles `agentd` on the device (native ARM64)
4. Signs the binary with ldid
5. Copies the mTLS certs
6. Copies the IP rotation script
7. Installs and starts the launchd daemon (survives reboots)

## Step 7 — Verify

### On the VPS:

```bash
cd ~/Jailbreak-Proxy-iOS

# Container logs (replace iphone2 with the right name)
docker compose logs --tail=5 tunneld-iphone2
# Expected: "agent authenticated"

# Proxy test (replace the port with the slot's port)
curl --socks5-hostname "USER:PASS@YOUR_VPS_IP:3080" https://api.ipify.org
# Expected: the carrier 4G IP of the SIM in the iPhone
```

### On the iPhone (via SSH):

```bash
ssh -p 2222 root@localhost 'tail -20 /var/jb/tmp/agentd.log'
# Expected: "connected & authenticated"
```

## Step 8 — Enable 4G (if not done already)

1. Insert the SIM in the iPhone
2. **Turn off Wi-Fi** (Settings → Wi-Fi → OFF)
3. Check that the 4G/LTE signal appears in the status bar
4. Re-test the proxy:

```bash
curl --socks5-hostname "USER:PASS@YOUR_VPS_IP:<PORT>" https://api.ipify.org
```

The IP must now be the mobile carrier's (not the router's).

## IP rotation

### Via loopback (from the VPS):

```bash
# Replace <ADMIN_PORT> and <ADMIN_TOKEN> with the values from .env
curl -s "http://127.0.0.1:<ADMIN_PORT>/api/rotate?token=<ADMIN_TOKEN>"
# Instant reply: {"success":true}
```

### Via HTTPS (from anywhere):

```
https://proxy.example.com/proxy/<NAME>/rotate?token=<ADMIN_TOKEN>
```

Admin tokens live in `~/Jailbreak-Proxy-iOS/.env`:

```bash
grep ADMIN_TOKEN ~/Jailbreak-Proxy-iOS/.env
```

## Port summary per proxy

| Proxy   | SOCKS5  | Agent   | Admin   | Rotate HTTPS |
|---------|---------|---------|---------|--------------|
| iphone1 | :2080   | :8000   | :8001   | /proxy/iphone1/rotate?token=... |
| iphone2 | :3080   | :9000   | :9001   | /proxy/iphone2/rotate?token=... |
| iphone3 | :4080   | :10000  | :10001  | /proxy/iphone3/rotate?token=... |
| iphone4 | :5080   | :11000  | :11001  | /proxy/iphone4/rotate?token=... |

## Troubleshooting

### "Library not loaded: libssl.3.dylib"

```bash
ssh root@<IP> 'apt install -y libssl-dev'
```

Then re-run `./ios/install-ios.sh ...`

### "command not found: ldid"

```bash
ssh root@<IP> 'apt install -y ldid'
```

Then re-run `./ios/install-ios.sh ...`

### Rotation: `rotate: done (rc=-1, output=(empty))` in agentd.log

The rotation script isn't running. Possible causes:
1. **`/bin/sh` doesn't exist** (rootless) → `agentd` must have
   `MP_SHELL=/var/jb/usr/bin/sh` in its plist. Check:
   ```bash
   ssh root@<IP> 'grep -A1 MP_SHELL /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist'
   ```
   If missing → re-run `./ios/install-ios.sh` (regenerates the plist).
2. **AirplaneToggle tweak not loaded**: `airplane-ctl on` must enable airplane
   mode. Test over SSH. If "not found" → install the `.deb` + `killall -9 SpringBoard`.
3. **ellekit missing** → `apt install -y ellekit` then respring.

### Airplane mode doesn't toggle via airplane-ctl

```bash
# Check the tweak is loaded into SpringBoard (after a respring)
ssh root@<IP> 'killall -9 SpringBoard'  # then unlock
# Test:
ssh root@<IP> '/var/jb/usr/bin/airplane-ctl on'   # airplane mode should turn on
```

If still failing: check `ls -la /var/jb/Library/MobileSubstrate/DynamicLibraries/AirplaneToggle.*`
and that ellekit is installed.

## Updating an existing iOS proxy

To push the latest agentd code + tweak without a full reinstall:

```bash
cd ~/Jailbreak-Proxy-iOS
./ios/update-ios.sh localhost 2222   # via the SSH tunnel
```

If the proxy predates `MP_SHELL` being added to the plist, do a full install
instead (regenerates the plist):

```bash
./ios/install-ios.sh iphoneX localhost 2222
```

### The agent doesn't connect (no "agent authenticated" in the logs)

1. Check Wi-Fi is off on the iPhone (or that 4G works)
2. Check the logs on the iPhone:
   ```bash
   ssh root@<IP> 'tail -30 /var/jb/tmp/agentd.log'
   ```
3. Check the agent port is open on the VPS:
   ```bash
   ss -tlnp | grep <AGENT_PORT>
   ```

### After an iPhone reboot

palera1n is semi-tethered: after a reboot you must re-jailbreak from the PC. The
launchd daemon restarts automatically once the device is jailbroken again.

### Add a new slot (5th proxy and beyond)

```bash
# 1. Add it to proxies.conf
echo "iphone5  6080  12000  12001" >> ~/Jailbreak-Proxy-iOS/proxies.conf

# 2. Regenerate the infra + deploy
cd ~/Jailbreak-Proxy-iOS
./tools/gen-proxy-infra.sh deploy

# 3. Add an nginx location for the new slot's admin port (12001), modelled on
#    nginx-snippet.conf, then: sudo nginx -t && sudo systemctl reload nginx

# 4. Install on the device
./ios/install-ios.sh iphone5 localhost 2222
```

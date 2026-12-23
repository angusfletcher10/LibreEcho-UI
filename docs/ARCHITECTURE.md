# LibreEcho-UI Architecture Guide

This document explains how the LibreEcho web management interface works, from the browser down to the hardware.

## System Overview

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                              BROWSER                                        │
│  ┌─────────────┐  ┌─────────────┐  ┌─────────────┐  ┌─────────────────────┐ │
│  │   Status    │  │   Network   │  │    Audio    │  │       System        │ │
│  │   Panel     │  │   Panel     │  │   Panel     │  │       Panel         │ │
│  └──────┬──────┘  └──────┬──────┘  └──────┬──────┘  └──────────┬──────────┘ │
│         │                │                │                    │            │
│         └────────────────┴────────────────┴────────────────────┘            │
│                                    │                                      │
│                              fetch() JSON                                 │
└────────────────────────────────────┼──────────────────────────────────────┘
                                     │
                              HTTP /api/v1/*
                                     │
┌────────────────────────────────────┼──────────────────────────────────────┐
│                         libreecho-web (C99)                              │
│  ┌─────────────────────────────────┼─────────────────────────────────┐   │
│  │              api.c              │                                 │   │
│  │  Routes: /api/v1/status         │                                 │   │
│  │          /api/v1/audio          │                                 │   │
│  │          /api/v1/network        │                                 │   │
│  │          /api/v1/led            │                                 │   │
│  │          /api/v1/system/*       │                                 │   │
│  └─────────────────┬───────────────┘                                 │   │
│                    │                                                 │   │
│  ┌─────────────────▼───────────────┐                                 │   │
│  │         backend_linux.c          │                                 │   │
│  │  ┌──────────┐ ┌──────────────┐  │                                 │   │
│  │  │ Direct   │ │ Adapter      │  │                                 │   │
│  │  │ sysfs/   │ │ Client       │  │                                 │   │
│  │  │ proc     │ │ (le_adapter) │  │                                 │   │
│  │  │          │ │              │  │                                 │   │
│  │  │ /proc/   │ │ AF_UNIX      │  │                                 │   │
│  │  │ uptime   │ │ sockets      │  │                                 │   │
│  │  │ /sys/    │ │              │  │                                 │   │
│  │  │ class/   │ │              │  │                                 │   │
│  │  └──────────┘ └──────┬───────┘  │                                 │   │
│  └──────────────────────┼───────────┘                                 │   │
│                         │                                             │   │
│  ┌──────────────────────┼───────────┐                                 │   │
│  │      log.c           │           │                                 │   │
│  │  le_log_info() ──────┼───────────┼──▶ /run/libreecho/log.sock     │   │
│  └──────────────────────┘           │                                 │   │
│                                     │                                 │   │
│  ┌──────────────────────────────────┘                                 │   │
│  │              config_store.c                                      │   │
│  │  --config path ◄──▶ atomic read/write                   │   │
│  │  Single previous-file .bak backup                            │   │
│  └───────────────────────────────────────────────────────────────────┘   │
│                                    │                                     │
│                              AF_UNIX adapter protocol                      │
│         ┌────────────────────────┼────────────────────────┐              │
│         │                        │                        │              │
│         ▼                        ▼                        ▼              │
│  ┌─────────────┐        ┌─────────────┐        ┌─────────────────┐      │
│  │  networkd   │        │   audiod    │        │      ledd       │      │
│  │             │        │             │        │                 │      │
│  │ wpa_ctrl    │        │ ALSA ioctl  │        │ sysfs LED class │      │
│  │ udhcpc      │        │ /dev/snd/*  │        │ /dev/i2c-*      │      │
│  │ netlink     │        │             │        │                 │      │
│  └─────────────┘        └─────────────┘        └─────────────────┘      │
│                                                                            │
│  ┌─────────────────────────────────────────────────────────────────────┐  │
│  │                         libreecho-logd                              │  │
│  │  Receives all logs → /var/log/libreecho/system.log (rotated)        │  │
│  └─────────────────────────────────────────────────────────────────────┘  │
└───────────────────────────────────────────────────────────────────────────┘
```

## Component Details

### 1. Web Daemon (`libreecho-web`)

**Role:** HTTP server, API routing, config management, orchestration.

**Files:** `src/main.c`, `src/http_server.c`, `src/api.c`, `src/backend_linux.c`, `src/config_store.c`

**Startup:**
```sh
libreecho-web --backend linux \
    --listen 127.0.0.1:8080 \
    --web-root /usr/local/share/libreecho/web \
    --config /etc/libreecho/web-config.json
```

**Key responsibilities:**
- Serve static files (HTML/CSS/JS) from `--web-root`
- Route `/api/v1/*` requests to backend
- Report boot-time owner-local firmware import state and live `wlan0`
  registration during setup
- Schedule the explicitly confirmed, one-shot, unverified vendor-import retry
  marker without rebooting the device
- Persist web configuration at the `--config` path
- Coordinate with companion daemons via adapter protocol
- Log to central logd

**Backend selection:** `--backend mock` (simulated) or `--backend linux` (real hardware).

### Streaming voice-assistant pipeline

The assistant is split at provider-neutral boundaries:

```text
waked post-AEC PCM
  -> sttd local streaming recognition
  -> agentd provider interface
  -> ChatGPT subscription response stream
  -> voice-safe text segmentation
  -> warm ttsd
  -> audiod announcement bus
```

`agentd` consumes indexed 16 kHz PCM continuously after wake detection, so STT
does not wait for a second recording process to start. It sends only the final
transcript to the configured response provider. Response deltas are spoken at
the first natural break after 32 characters, or the next word boundary after
48 characters, which bounds text buffering for the three-second first-audio
target.

The first provider is `openai-codex`, authenticated by ChatGPT device OAuth
against the user's subscription. Provider code supplies auth, refresh, request,
and streaming-event callbacks; no metered API-key fallback exists.

### 2. Adapter Protocol

**Role:** Versioned JSON protocol between web daemon and companion daemons.

**Files:** `src/adapter/adapter.h`, `src/adapter/adapter_client.c`, `src/adapter/adapter_server.c`

**Wire format** (newline-delimited JSON over AF_UNIX SOCK_STREAM):
```json
{"v":1,"id":42,"cmd":"set_volume","args":{"volume":75}}\n
{"v":1,"id":42,"ok":true,"data":{}}\n
```

**Socket paths:**
- `/run/libreecho/network.sock` — networkd
- `/run/libreecho/audio.sock` — audiod
- `/run/libreecho/led.sock` — ledd

**Client usage (backend_linux.c):**
```c
struct le_adapter *a = le_adapter_connect("/run/libreecho/audio.sock", 100);
if (a) {
    char response[4096];
    int rc = le_adapter_call(a, "set_volume", "{\"volume\":75}", response, sizeof(response));
    le_adapter_close(a);
}
```

**Server usage (companion daemon):**
```c
int listen_fd = le_adapter_listen("/run/libreecho/audio.sock");
int client_fd = le_adapter_accept(listen_fd);
char msg[4096];
// read line, parse with le_adapter_parse_request(), respond with le_adapter_respond_ok()
```

### 3. Companion Daemons

Each daemon owns one hardware domain and exposes it via the adapter protocol.

#### networkd — WiFi/Network Management

**Socket:** `/run/libreecho/network.sock`
**Hardware:** wpa_supplicant, udhcpc, netlink

**Commands:**
| Command | Args | Description |
|---------|------|-------------|
| `status` | — | Current network state (SSID, IP, signal) |
| `scan` | — | Trigger WiFi scan, return results |
| `connect` | `{ssid, psk, security}` | Connect to network |
| `disconnect` | — | Disconnect from network |
| `set_hostname` | `{hostname}` | Set system hostname |

**wpa_supplicant interface:** Direct Unix socket to `/var/run/wpa_supplicant/wlan0`. Sends `SCAN`, `ADD_NETWORK`, `SET_NETWORK`, `ENABLE_NETWORK`, `SELECT_NETWORK` commands.

**DHCP:** Forks `/sbin/udhcpc -i wlan0 -n -q` after successful WPA connection.

#### audiod — Audio Control

**Socket:** `/run/libreecho/audio.sock`
**Hardware:** ALSA (`/dev/snd/controlC0`, `/dev/snd/pcmC0D0p`)

**Commands:**
| Command | Args | Description |
|---------|------|-------------|
| `status` | — | Current volume, gain, mute state |
| `set_volume` | `{volume: 0-100}` | Set playback volume |
| `set_gain` | `{gain: 0-100}` | Set microphone gain |
| `set_mute` | `{muted: bool}` | Toggle mic mute |
| `test_tone` | — | Play 440Hz sine wave |
| `cue` | `{first_hz, second_hz, ms}` | Play a two-tone notification cue. Rate-limited at this boundary: a request inside the 200ms minimum interval, or one that arrives while the previous cue is still playing, is dropped rather than queued and is answered with `{playing:false, throttled:true}` |
| `wake_chirp` | — | The 90ms wake acknowledgement chirp, played through the same cue gate |

**ALSA interface:** Direct ioctl on `/dev/snd/controlC0`. Enumerates controls, reads/writes values. Falls back to `amixer` if ioctl fails.

#### ledd — LED Ring Control

**Socket:** `/run/libreecho/led.sock`
**Hardware:** sysfs LED class, I2C LED driver (fallback)

**Commands:**
| Command | Args | Description |
|---------|------|-------------|
| `status` | — | Current color, brightness, profiles |
| `set_colour` | `{r, g, b}` | Set RGB color |
| `set_brightness` | `{brightness: 0-100}` | Set brightness |
| `set_boot_profile` | `{r, g, b, brightness}` | Save boot animation |
| `set_profile` | `{name, r, g, b}` | Save named profile |
| `test` | — | Cycle RGB test pattern |
| `animate` | `{profile}` | Start breathing animation |
| `visualizer` | `{action:"frame", levels:"24 hex chars", brightness:0-100, owner}` or `{action:"stop", owner}` | Ephemeral 12-band music overlay |

**Hardware detection:**
1. Try `/sys/class/leds/` (sysfs LED class)
2. Try the IS31FL3236 36-channel frame interface under `/sys/bus/i2c/devices/`
3. Probe accessible `/dev/i2c-*` buses conservatively
4. Fall back to the in-memory stub

The local socket advertises `visualizer_rgb_supported` in `status`. A passive
`visualizer` overlay can send `{action:"rgb", pixels:"72 hex chars", brightness:0-100, owner}`.
Each pixel is RRGGBB in ring order. Check `accepted` on the reply. These
frames keep the music timeout, output limits and owner-scoped stop. They
yield to music and system displays and leave the idle timer alone.

On the Dot, synchronized light-ring pulses can produce a whistle near
3.13 kHz while the speaker amplifier is active. For `micd-ring-` tracking
frames on kernels with `scaled_frame`, ledd uses lower current and longer
pulses. The tracking colours can appear dimmer because the current steps
are discrete and must stay within the existing brightness and night caps.
Music and other displays retain their normal brightness curves.

The music visualizer maps its 12 levels to the 12 physical RGB pixels and expires
after 420 ms without a frame. The LED daemon derives a hysteretic acoustic
mood (`calm`, `balanced`, `energetic`, or `intense`) from energy, spectral
balance, and positive spectral flux. Mood selects the colour family and motion
rate; it is deliberately not presented as genre recognition. Tests and
owner-scoped notification patterns take priority. Non-per-pixel backends
receive a uniform aggregate colour.

### 4. Central Log Daemon (`libreecho-logd`)

**Role:** Aggregate logs from all services into a single rotated file.

**Socket:** `/run/libreecho/log.sock` (SOCK_DGRAM)
**Output:** `/var/log/libreecho/system.log`

**Wire format** (fire-and-forget, newline-delimited JSON):
```json
{"ts":1721476800,"level":"info","service":"networkd","msg":"scan requested"}\n
```

**Rotation:** When file exceeds 512KB, rename to `.1`, `.2`, `.3`. Keeps last 3.

**Usage in any service:**
```c
#include "log.h"
le_log_init("myservice", argc, argv);  // Connects to logd automatically
le_log_info("starting up");
le_log_debug("detail: %d", value);
le_log_error("failed: %s", strerror(errno));
```

**Log levels:** DEBUG < INFO < WARNING < ERROR. Default: INFO.
**Flags:** `--verbose` (DEBUG), `--debug` (DEBUG + source), `--quiet` (WARNING+).

### 5. Configuration Store

`src/config_store.c` provides bounded file reads and atomic writes for the web
configuration selected by `--config` (normally `/etc/libreecho/web-config.json`).
`src/api.c` serializes persisted settings and loads them into the backend.
Writes use a mode-0600 temporary file, `fsync`, and rename; the previous file is
linked to a single `.bak` backup on a best-effort basis. This store does not
provide per-service sections, timestamped history, or SIGHUP reload.

### 6. Backup/Restore

**Tool:** `tools/libreecho-backup.sh`

**Create:**
```sh
tools/libreecho-backup.sh create /tmp/backup.tar.gz
```

**Restore:**
```sh
tools/libreecho-backup.sh restore /tmp/backup.tar.gz
```

**Contents:** Active persistent state only: `/data/libreecho/config` and
`/data/libreecho/secrets`, including accounts and supported daemon stores. The
version-2 manifest records the bounded scope, required files, private secret
policy, and exclusions. Factory defaults under `/etc/libreecho`, installed
feature payloads, OTA/release identity, runtime state, logs, transaction files
(`*.tmp` and the `*.tmp.<suffix>` residue of an interrupted `mkstemp` writer,
`*.new`), stale pre-update copies (`*.bak`, the durable copy
`config_write_atomic`, `agentd`, and `timerd` leave of the previous file
contents), raw wake PCM, and one-shot platform markers are not backed up. The same exclusions are applied to
the incoming trees of every restore, so an archive written by an earlier tool,
or one whose manifest names no exclusions, cannot install them either. Symlinked
state is refused in both directions, including a configured state root that is
itself a link, a root spelled with a `.` or `..` component, and a root whose path
crosses a link in any component, rather than archived or restored. A trailing or
doubled separator is normalized to the same root before those checks, and no
component is resolved, so another spelling of a root cannot slip past them. The
top-level `manifest.json` must be a regular file, not a link and with a single
link count, and is checked before it is read or listed, so reading it cannot
disclose a root-readable file or a hard-linked captured secret; a member that
escapes the archive root is refused before extraction by a streaming scan that
holds one name at a time. The manifest names the tree scope and the suffixes of every pruned
file class.

Restore stages and validates both trees, including numeric ownership. It only
replaces the live trees after staging succeeds, so ordinary copy or permission
failures leave existing state untouched. `LIBREECHO_CONFIG_OWNER` and
`LIBREECHO_SECRETS_OWNER` may supply numeric `uid:gid` values; when set they
must match the existing tree owner. No account or credential database is read.
Service recovery treats shipped inactive status `1` (most init scripts) and
`3` (watchdog/radio) as inactive, stops the watchdog first, and starts only
the services that were running, in dependency order.

## Data Flow Examples

### Setting Volume

```
Browser: PUT /api/v1/audio {"volume":75}
    ↓
libreecho-web: api.c routes to backend_linux.c volume()
    ↓
backend_linux.c: le_adapter_connect("/run/libreecho/audio.sock")
    ↓
audiod: receives {"cmd":"set_volume","args":{"volume":75}}
    ↓
audiod: ALSA ioctl SNDRV_CTL_IOCTL_ELEM_WRITE on /dev/snd/controlC0
    ↓
audiod: responds {"ok":true}
    ↓
backend_linux.c: returns LE_OK
    ↓
libreecho-web: api.c responds 200 {"ok":true,"data":{...}}
    ↓
Browser: updates UI
```

### WiFi Scan

```
Browser: GET /api/v1/network/wifi/scan
    ↓
libreecho-web: backend_linux.c scan()
    ↓
networkd: sends "SCAN\n" to wpa_supplicant
    ↓
wpa_supplicant: triggers scan, returns "OK\n"
    ↓
networkd: polls for "CTRL-EVENT-SCAN-RESULTS"
    ↓
networkd: sends "GET_SCAN_RESULTS\n"
    ↓
networkd: parses results, responds {"ok":true,"data":{"networks":[...]}}
    ↓
libreecho-web: formats JSON response
    ↓
Browser: displays scan results
```

## Error Handling

| Layer | Error | Behavior |
|-------|-------|----------|
| Web daemon → adapter | Read-only status daemon not running | Returns HTTP 200 with `data.available=false` and `data.unavailable=true` |
| Web daemon → adapter | State-changing operation with daemon not running | Returns `LE_NOT_SUPPORTED` → HTTP 501 |
| Adapter → daemon | Daemon returns error | Returns `LE_IO` → HTTP 503 |
| Daemon → hardware | Hardware missing | Returns error in `data.error` → HTTP 500 |
| Config | Invalid JSON | Returns 400 with error message |
| Logging | logd unavailable | Falls back to stderr, continues |

## Security Model

- **Default:** Loopback only (`127.0.0.1:8080`)
- **LAN:** Requires `--auth-token-file` + `--allowed-origin`
- **CSRF:** State-changing requests require the 64-character token returned by `GET /api/v1/config`; it is generated per daemon boot.
- **Confirmation:** Destructive actions require `X-LibreEcho-Confirm: confirm-device-action`
- **Config:** File permissions `0600`, owned by root
- **No raw writes:** Never writes to `/dev/block/*` directly

## Resource Limits

| Resource | Limit | Notes |
|----------|-------|-------|
| HTTP clients | 16 | Per web daemon |
| Request body | 16 KB | JSON API |
| Log file size | 512 KB × 3 | Auto-rotated |
| Config history | 10 versions | Oldest deleted |
| WiFi scan results | 12 | Bounded array |
| Log entries | 128 in memory | Ring buffer |
| Adapter clients | 4 per daemon | Per companion daemon |

## Directory Layout

```
/data/libreecho/config/
├── web-config.json          # Canonical non-secret device configuration
├── agent.json               # Non-secret assistant provider/model/prompt
├── wpa_supplicant.conf      # Wi-Fi credentials (0600, excluded from export)
├── users                    # Local authentication database (0600)
├── provision.json           # Installer's one-shot document (absent after one boot)
└── provision.result         # Outcome codes for that document (0600, no secrets)

/data/libreecho/secrets/
└── openai-codex.json        # OAuth credentials (0600; never exported)

/etc/libreecho/
├── web-config.json          # Read-only first-boot defaults
├── airplay2.conf            # Packaged integration defaults
└── led-state.json           # Per-boot LED daemon working state

/run/libreecho/
├── vendor-import.status       # Platform-owned boot import result (0600)
├── network.sock             # networkd adapter socket
├── audio.sock               # audiod adapter socket
├── wakeword.sock            # wake events and indexed post-AEC PCM
├── stt.sock                 # local streaming STT
├── tts.sock                 # warm local TTS
├── agent.sock               # provider/auth/voice-loop control
├── led.sock                 # ledd adapter socket
└── log.sock                 # logd log aggregation socket

/var/log/libreecho/
├── system.log               # Current aggregated log
├── system.log.1             # Previous rotation
└── system.log.2             # Oldest rotation

/usr/local/sbin/
├── libreecho-web            # Main web daemon
├── libreecho-logd           # Log aggregator
├── libreecho-networkd       # WiFi daemon
├── libreecho-audiod         # Audio daemon
└── libreecho-ledd           # LED daemon

/usr/local/share/libreecho/web/
├── index.html
├── css/app.css
├── js/app.js
└── openapi.json
```

The setup API reads `/run/libreecho/vendor-import.status` with `O_NOFOLLOW`
and checks `/sys/class/net/wlan0` independently. A `ready` import is therefore
not presented as usable Wi-Fi unless the kernel interface is registered. The
CSRF-protected compatibility action atomically writes the exact one-shot marker
`/data/libreecho/config/vendor-import-force-next-boot`; Platform consumes it on
the next boot and labels that import `forced-unverified`.

## First-Boot Provisioning

The web installer collects the setup page's fields on the host and writes one
document, `/data/libreecho/config/provision.json`, during the install. On the
first boot after that install, `libreecho-web` applies it itself, through the
same validators, writers and adapter calls the on-device wizard uses. There is
no second configuration system, no second password-hashing scheme, and no
hand-written `wpa_supplicant.conf`.

The order of operations in `src/provision.c` is the contract:

1. `provision_read()` opens the file `O_NOFOLLOW`, requires a regular file owned
   by the caller at mode 0600 and at most 4096 bytes, and **unlinks it
   immediately** — on every path, including the rejections. It carries a
   plaintext Wi-Fi passphrase, so it must not survive having been read.
2. `document_parse()` validates the whole document first. Any unknown key, any
   repeated key and any field outside the setup page's own limits rejects the
   document whole, and nothing is applied. `json_object_members()` exists for
   this: the ordinary `json_get_*` lookups are substring searches, so they
   cannot tell an unknown key from a known one, or one member's value from an
   identically named member of a nested object.
3. `provision_apply()` creates the account only when the users file does not
   exist — the same rule as `/api/v1/auth/bootstrap`, so an account the owner
   already has is never reset — merges the settings through the canonical
   persist path (a hostname sets `hostname_persisted`, and AirPlay 2 is enabled
   as setup always does), and hands Wi-Fi to the backend through the same
   `le_connect_wifi()` call `/api/v1/setup` makes. networkd and wpa_supplicant
   serialise the credentials. Secret buffers are zeroed on every path out.
4. `write_status()` records `result`, `error`, `admin`, `wifi` and `settings` as
   codes only. No document value reaches that file, so there is nothing in it
   for a later reader to leak.

The apply runs in the daemon process itself, before the listener opens — the
same place and with the same bounded adapter calls as the existing
persisted-settings restore that follows it. It has to be this process: the
setup-complete marker is a claim about a working network, and only the process
that issued the hand-off can later observe the backend joining the provisioned
SSID and taking an address.

Only the *wait* is deferred. `api_provision_poll()` runs from the HTTP server's
one-second tick and writes the `schema=1` marker through the same writer the
wizard uses, but only once the backend reports the provisioned SSID, state
`connected`, and an address. A device that was already joined to some other
network has proved nothing about this one. If the bounded window
(`LIBREECHO_PROVISION_ASSOC_TIMEOUT_SECONDS`, 180s by default) closes first,
the result is `partial` / `assoc-timeout` / `wifi=failed`, the account and
settings that did apply stay applied, and the setup wizard remains available.
So does it for a document with no Wi-Fi, a refused hand-off, a rejected
document, or a device whose owner already completed setup: in each case the
wizard skips account bootstrap because a user exists. There is no HTTP surface
here — nothing new in `web/openapi.json` or `docs/API.md`.

## Process Dependencies

```
libreecho-logd      (starts first, others connect to it)
    ↑
libreecho-networkd  (needs logd for logging)
    ↑
libreecho-audiod    (needs logd for logging)
    ↑
libreecho-ledd      (needs logd for logging)
    ↑
libreecho-waked → libreecho-sttd → libreecho-ttsd → libreecho-agentd
        └──────────────────────────────→ libreecho-lived (disarmed until selected)
    ↑
libreecho-web       (needs all above for full functionality)
```

**Startup order:** logd → networkd → audiod → micd → waked → sttd → ledd →
btd → airplayd → ttsd → agentd → lived → web

**Shutdown order:** reverse startup order.

## Home Assistant voice ownership

Home Assistant mode uses only `libreecho-esphomed`, the C99 ESPHome native API
satellite on TCP 6053. Integration bit 1 selects that mode. There is no Wyoming
satellite service or protocol selector. Missing or old `ha_protocol` settings
normalize to `esphome`; Wyoming Whisper/Piper **client** engines remain available
for Custom mode.

A bounded, tracked HTTP child stops the local STT/TTS/assistant owner before
starting ESPHome. The accepted response is 202/pending; ordinary APIs continue
to work. Only the voice-owned fields are snapshotted. If activation fails, the
HTTP parent restores those fields and persisted intent before starting a tracked
rollback worker for the previous service graph. Concurrent unrelated settings
are not reverted. A failed HA stop never starts a competing local owner.
Disabling HA restores the previously selected Local or Custom pipeline and its
saved endpoints, model and voice; custom assistant settings are not rewritten.

`GET /api/v1/voice-pipeline` separates daemon `ready` from authenticated HA
`connected`, read from `/run/libreecho/esphome-status.json` and gated by the live
ESPHome pidfile. A TCP listener alone is not a connection. The persistent
`esphome_noise_key` holds a canonical base64-encoded 32-byte PSK; empty explicitly
means the all-zero provisioning PSK until HA provisions one. The private key is
preserved on ordinary config saves but absent from public config exports,
voice status and diagnostics. Config and backups remain mode 0600.

## Service Control Boundary

Services are controlled by running another daemon's init script
(`/etc/init.d/libreecho-<service>.init`): the Web daemon starts and stops the
voice pipeline, factory reset stops the service supervisor and every daemon that
owns persistent state, and `libreecho-watchdogd` restarts a service that stopped
answering. The supervisor is stopped first because the daemons the reset stops
are exactly the ones it supervises; `src/backend_linux.c` holds the list and the
reason for each entry. Stopping it also stops the recovery it had in flight, in
both halves: the init script collects the supervisor's descendants while it is
still alive (`init/libreecho-watchdogd.init`), and the supervisor itself stops
launching recoveries as soon as it is asked to stop and terminates the one it is
running with the work it has started (`src/service_env.c`). The second half is
what covers a fork that happens after that one-time snapshot, which is the
window that matters: a service start can wait a long time for its own
dependencies before it launches the daemon, and a recovery left running would
start a service the caller has already confirmed stopped.

`libreecho-micd` and `libreecho-waked` are one unit in that same list. micd
offers its mono stream once and waked attaches to it once with no reconnect
path, so the reset stops the consumer before the producer, and a refused reset
restores the pair in the other order -- micd first -- because a waked started
against the micd it was stopped with answers the second stream request with a
protocol error and leaves the device without a wake word until the next reboot.

The same list carries `libreecho-waked`, which is not only a configuration
reader: when the one-shot dump request (`config/wake-dump-seconds`) is present it
creates `config/wake-dump.raw` inside the reset scope once its model and
microphone are ready, so a reset that scanned the directory before that open
would carry recorded microphone audio across the reboot.

Each of those callers carries its own generic `ARGS`, `DAEMON`, `PIDFILE` and
`LOGFILE`, and every init script resolves its settings with
`VAR=${VAR:-default}`. An inherited value therefore wins inside the child
script, which is how a voice-pipeline change used to start
`libreecho-sttd`/`libreecho-ttsd`/`libreecho-agentd` and `libreecho-esphomed`
with the Web daemon's own command line — usage on stderr, exit, and an API
that reported "Voice assistant service is unavailable".

`src/service_env.c` is that boundary: the four caller-identity names are
removed in the forked child immediately before `exec`, so each script resolves
its own defaults and its own root-owned `/etc/default/libreecho-<service>`
file. Unrelated variables, including the service-scoped `LE_*` settings a
script may read, are left alone. A service's own configuration is never the
caller's command line.

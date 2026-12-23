# LibreEcho UI

LibreEcho UI is the browser control centre and native service layer for LibreEcho on Amazon Echo Gen 2-class hardware. It contains:

- a dependency-free C99 HTTP daemon;
- a vanilla HTML/CSS/JavaScript frontend;
- a mock backend for deterministic development and API testing;
- a Linux backend for system/network telemetry and companion-daemon adapters;
- BusyBox/SysV and optional systemd service definitions;
- host-verifiable tests and API contracts.

This repository is **source for review and contribution**. It is not a hosted service, a complete device image, or a substitute for the separate LibreEcho product/build repositories.

The root MIT license applies to LibreEcho-authored files unless a file carries
another notice. Vendored SBC code is LGPL-2.1-or-later and retains its upstream
copyright headers. See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for
the complete source/runtime boundary and [`SECURITY.md`](SECURITY.md) for
private vulnerability reporting and redaction rules.

## Experimental Dot microphone tracking

The [tracking profile](tools/micd/README.md#run-as-the-dot-listener) adds
multi-source tracking to `micd`, runs the hybrid Alexa `waked` and sends
directional colours from `ringd` to `ledd`. It is off by default.
See the [signal path](docs/architecture/micd.md), [Dot Monitor](tools/micd/monitor/README.md)
and [audio regression tests](tools/micd/README.md#build-and-validation).
The host tests require Python 3 with NumPy and Node.js.

The standard `libreecho-agentd` build includes the
[C++17 conversation loop](docs/architecture/micd.md#agentd-conversation-audio).
With the tracking listener it consumes directional audio locally until a
device key is provisioned. The [Phase 2 WebRTC build](docs/architecture/micd.md#gpt-live-webrtc)
adds GPT-Live conversations through the shared audio bus. Test capture with
`python3 -B tests/test_tracking_agent.py`. The test supplies its own audio,
wake scores and private sockets. No API key or device is required.

## Current state at a glance

The project has several different evidence levels. They must not be confused:

| Area | Current source state | Host/mock evidence | Target/image boundary |
|---|---|---|---|
| Web UI and API | Implemented | API, persistence, auth, limits, OpenAPI, and browser contracts | Served by `libreecho-web` in the image |
| Mock backend | Implemented | Deterministic telemetry, delayed transitions, faults, LED, Wi-Fi, Bluetooth, audio and OTA-unavailable states | Development only; does not prove hardware behavior |
| Linux telemetry | Implemented | Host tests for `/proc`, `/sys`, storage and network parsing | Reports the running target's state |
| Authentication | Implemented | Bootstrap, login, bearer sessions, CSRF, Origin and rate-limit tests | Provision users/tokens outside Git |
| LED control | Implemented and adapter-wired | LED daemon, profiles, brightness, test, startup animation and visualizer contracts | Requires `libreecho-ledd` plus sysfs/I2C hardware support in the image |
| Wi-Fi/network | Implemented and adapter-wired | Scan/liveness/recovery contracts and mock transitions | Requires `networkd`, `wpa_supplicant`, DHCP and target WLAN support |
| Bluetooth | Implemented through `btd` and API contracts | MGMT, pairing, metadata, SDP/A2DP/AVRCP and startup contracts | Controller transport remains target-dependent; a later live attempt failed below the UI at HCI/MGMT bring-up |
| Audio/microphone | Implemented through service boundaries | DSP, shared-capture, stream-format and API contracts | Requires target ALSA/Radar capture and companion services |
| Voice pipeline | Local/Custom engines and ESPHome Home Assistant mode | ESPHome native API/Noise, Wyoming Whisper/Piper clients, assistant and configuration contracts | HA uses TCP 6053; Local/Custom settings remain saved while HA owns voice |
| OTA/update | Implemented through the live Linux image path | API/channel/authorization contracts; mock deliberately returns unavailable | Requires the signed A/B helper set and image release policy |
| Hardware acceptance | Separate gate | Never inferred from a host build | Must be recorded from the actual target and image |

The source is intentionally honest when a target adapter is absent: the API returns `not_supported` instead of claiming that a mock or unavailable device operation succeeded.

## What is implemented

### Web daemon and API

`libreecho-web` serves the frontend, `/api/v1/`, OpenAPI, and bounded event responses from one process. The event loop uses fixed resource limits:

- 16 HTTP clients;
- 8 KiB request headers;
- 16 KiB JSON request bodies;
- 12 Wi-Fi scan results;
- 128 log entries;
- 64 events.

State-changing requests require `X-LibreEcho-CSRF`; destructive power actions additionally require `X-LibreEcho-Confirm`. Static paths reject traversal and backslashes. Configuration writes use temporary files, `fsync`, atomic rename, backups, and restrictive permissions.

The API currently exposes 69 documented paths across:

- first-boot setup, including owner-local firmware import status, live `wlan0`
  registration, and an explicitly confirmed one-shot compatibility retry for
  the next boot;
- authentication and local user management;
- device/system telemetry and provenance;
- audio, playback, microphone listing and microphone streaming;
- LED, named profiles, buttons and visualizer state;
- wake word;
- Wi-Fi scan/connect/disconnect and network liveness;
- Bluetooth discovery, pairing, bonds and profile state;
- privacy and integrations;
- assistant and speech-pipeline configuration;
- logs, diagnostics and bounded events;
- signed OTA status and update actions;
- guarded reboot, shutdown and factory reset.

See [`docs/API.md`](docs/API.md) and [`web/openapi.json`](web/openapi.json) for the contract.

### Mock backend

The mock backend is the primary development and host-test environment. It provides deterministic simulated hardware state, including:

- changing CPU, memory and temperature telemetry;
- Wi-Fi scans, delayed association, failure and recovery;
- LED colour, brightness, profiles, startup state and visualizer levels;
- Bluetooth discovery, pairing, connection and metadata state;
- audio settings, wake-word state and playback metadata;
- reboot/failure transitions;
- explicit fault injection through the development controls.

Mock behavior is useful for UI and API work but is not hardware evidence.

### Linux backend and companion services

The Linux backend reads system/network telemetry locally and delegates hardware ownership to companion services over bounded AF_UNIX sockets:

```text
libreecho-web
  ├── network.sock  → libreecho-networkd
  ├── audio.sock    → libreecho-audiod
  ├── led.sock      → libreecho-ledd
  ├── wakeword.sock → wake-word service
  ├── btd socket    → libreecho-btd
  ├── agent.sock    → libreecho-agentd
  ├── live.sock     → libreecho-lived (GPT-Live, disarmed by default)
  └── log.sock      → libreecho-logd
```

This keeps the web process out of raw WMT, ALSA, LED-controller, and privileged platform ownership. Missing services return a bounded error, normally HTTP 501 for `not_supported`.

### LEDs

LED support is not merely a UI mock. The repository contains the Linux adapter client, `libreecho-ledd`, its init script, and contracts for:

- sysfs LED operation;
- IS31FL3236 36-channel operation;
- colour and brightness;
- named listening/thinking/error/DND profiles;
- startup animation and readiness hand-off;
- test patterns;
- AirPlay/audio visualizer ownership and timeout behavior.

The target still needs the appropriate LED hardware path and the packaged `libreecho-ledd` service for this to become device behavior.

### OTA and updates

OTA is implemented at the UI/API boundary and is wired for the live Linux image path. The UI exposes:

- signed A/B status;
- current and inactive slots;
- pending activation and rollback state;
- installed/latest versions;
- GitHub Releases reachability and check status;
- stable/dev channel selection;
- automatic-update preference;
- signed update check and apply;
- bounded manual `.tar` upload.

The daemon does not write block devices. It delegates to image-provided helpers:

```text
/usr/local/sbin/libreecho-bootctl
/usr/local/sbin/libreecho-update
/usr/local/sbin/libreecho-update-fetch
```

The production image must provide those helpers, the signed release/channel policy, and the target-side A/B installer. Development and mock images intentionally report OTA as unavailable. A successful host/API test is not proof that a particular OTA image was accepted by hardware.

## What is not complete or is target-dependent

These areas have source/API contracts but are not universally available from a host build or every image:

- real audio volume, microphone gain/mute, test tone and announcement playback;
- Radar microphone capture and browser microphone monitoring;
- Wi-Fi credential handoff and real association/DHCP;
- wake-word hardware/model service;
- physical button and mute-state integration;
- Bluetooth controller transport, discovery and pairing on the target;
- authenticated kernel/service diagnostics;
- static IPv4/Ethernet configuration;
- SSH control;
- complete configuration restore on Linux targets;
- target-specific privilege dropping and writable-path policy;
- signed OTA check/download/apply when the image helper set is absent or unconfigured.

A recorded live Bluetooth attempt reached the UI/API and lower daemon layers but failed at the controller HCI/MGMT transport boundary. That is a Bluetooth/kernel/transport issue, not evidence that the web API itself is absent. Keep this distinction when evaluating new target images.

## Build and run locally

Core requirements:

- C99 compiler and POSIX libc;
- a C++20 compiler for the optional Dot tracking profile (`make tracking`);
- `make`;
- `curl` and `jq` for API tests;
- `bubblewrap` for the rootless virtual Echo service target;
- SpeexDSP development headers/libraries for tracking micd and the voice AEC suite;
- additional cross/inference dependencies only for the corresponding ARM32 voice targets.

Build and run the mock backend:

```sh
make
./build/libreecho-web \
  --backend mock \
  --mock-config ./config/mock-state.json \
  --config ./build/test-config.json \
  --web-root ./web \
  --listen 127.0.0.1:8080 \
  --seed 42 \
  --dev-controls
```

Open `http://127.0.0.1:8080`.

For only the main web daemon:

```sh
make build/libreecho-web
```

For Linux telemetry with honest unavailable-adapter responses:

```sh
./build/libreecho-web --backend linux --web-root ./web
```

For the size-optimised production daemon set:

```sh
make release
```

Internet radio plays MP3 and AAC streams and HLS (MPEG-TS, AAC-LC/HE-AAC v1,
which covers BBC radio). AAC decoding uses the vendored Helix decoder in
`third-party/helix-aac` (RPSL-1.0; see `THIRD_PARTY_NOTICES.md`). fMP4 and
encrypted HLS, and HE-AAC v2, are not supported.

Ogg Opus local files (`.ogg`/`.opus` on the mounted USB store) are decoded
when the build defines `LE_RADIOD_ENABLE_OPUS` and links the pinned static
libogg/libopus/libopusfile prefix produced by the image build helper
`tools/mt8163-arm32/ui/build_opus.sh`; see `THIRD_PARTY_NOTICES.md` and
`tests/run_radiod_opus_tests.sh`. Without the macro the default build stays
dependency-free and reports the capability as unavailable: `radiod`'s status
document carries an `"opus"` boolean so the API can gate an Opus launch before
asking for playback, and an Opus file is refused with a clear reason instead of
a silent station.

The documented default build remains dependency-free. HTTPS and HTTPS radio
fetching are enabled when both `WEB_TLS_LIBS` and `RADIOD_TLS_LIBS` are set,
with matching mbedTLS include/library paths in `CPPFLAGS` and `LDFLAGS`; without
those variables the build uses a bounded no-TLS fallback and reports HTTPS as
unavailable rather than failing compilation.

Cross-compilation and staged installation are explicit:

```sh
make CROSS_COMPILE=arm-linux-musleabihf- CC=gcc release
make DESTDIR=/tmp/libreecho-root PREFIX=/usr install
```

The init files are service definitions. Image construction and device deployment are performed by the separate LibreEcho build/product repositories.

## Rootless virtual Echo service target

For fast host-side iteration without an Echo, `tools/virtual_echo.py` starts a
disposable, rootless service environment. It runs the Web UI with the existing
mock backend, provides deterministic companion-daemon JSON contracts on private
Unix sockets, isolates absolute `/run` paths with Bubblewrap, and keeps all
disposable temporary root. It does not emulate MT8163 hardware. The launcher
creates a missing `web-config.json` marker when starting a reused root, keeping
persisted users and setup state consistent instead of showing the Wi-Fi setup
page while requiring authentication.

Build and start it locally:

```sh
make build/libreecho-web
python3 tools/virtual_echo.py start --root /tmp/libreecho-virtual --port 18080
```

For deliberate LAN exposure, pass an explicit host bind:

```sh
python3 tools/virtual_echo.py start \
  --root /tmp/libreecho-virtual \
  --host 0.0.0.0 \
  --port 18080
```

This disables no host firewall and does not emulate a physical Echo. The
process runs with development authentication enabled for the virtual target;
do not expose it beyond a trusted LAN. Use `--host 127.0.0.1` for the safe
default. `check`, `status`, `fault`, and `stop` manage the same root.

The virtual sockets cover network, audio, microphone, LED, Bluetooth, AirPlay,
wake-word, TTS, STT, and assistant service boundaries. Run the issue and
service smoke tests with:

```sh
python3 tools/test_virtual_echo.py
python3 tests/test_issue_34.py
```

The issue-34 test verifies that the Network-page `api_lan` control and the
Integrations-page `rest` control read/write one effective state. In a forced
development bind, the REST control is shown enabled and disabled so the user
cannot request an ineffective change.

This target is valid for Web/API behavior, service-protocol integration,
startup/lifecycle work, persistence and deterministic failure handling. It is
not evidence for MT8163 boot, WMT/CONSYS, WLAN firmware, USB gadget behavior,
Radar audio, physical LEDs, Bluetooth HCI, acoustics, thermal behavior, or
hardware acceptance.

## Testing

The normal suite is:

```sh
make test
```

It covers unit behavior, API smoke tests, malformed JSON, body limits, authentication, CSRF and Origin checks, persistence, mock faults, network liveness, Bluetooth protocol contracts, LED ownership/startup/visualizer contracts, microphone fan-out, wake-word UI contracts, OTA channel handling, provenance, public-source safety, and memory behavior.

The full suite requires the host dependencies above. In a minimal development container without SpeexDSP headers, the core build and most contracts can pass while the AEC tests stop at the missing dependency. CI installs the required packages in [`.github/workflows/checks.yml`](.github/workflows/checks.yml).

Additional checks used by CI and release review:

```sh
python3 tests/test_public_source_safety.py
sh tests/test_source_provenance.sh
node --check web/js/app.js
jq -e . web/openapi.json >/dev/null
git diff --check
```

See [`tests/browser-checklist.md`](tests/browser-checklist.md) for the responsive/accessibility pass.

The browser suites in `tests/e2e/` run the real frontend in a real engine against the preview mock backend:

```sh
sh tests/e2e/run.sh                                  # every suite, Chromium
LIBREECHO_E2E_SUITES=baby-monitor sh tests/e2e/run.sh
LIBREECHO_E2E_BROWSER=webkit LIBREECHO_E2E_SUITES=baby-monitor sh tests/e2e/run.sh
```

`LIBREECHO_E2E_SUITES` narrows the run to a subset (`smoke features-radio baby-monitor`) and
`LIBREECHO_E2E_BROWSER` selects the engine (Chromium, or WebKit as the Safari engine).
`baby-monitor.cjs` drives the Nursery page's monitor playback lifecycle; it needs Playwright's browser
binaries, which CI installs in [`.github/workflows/playwright-e2e.yml`](.github/workflows/playwright-e2e.yml).

## Security and public-source rules

This repository is public source, not a public device control plane. The daemon binds to loopback by default. For authenticated LAN use, provision a per-device user file or bearer token outside Git, configure the exact allowed Origin, and run the daemon with the least privilege practical. Never use `--allow-insecure-lan` for a production device.

Never commit or package:

- Wi-Fi SSIDs or PSKs from a real environment;
- user passwords, API keys, OAuth credentials, signing keys, or bearer tokens;
- real device serials, MAC addresses, private IPs, or development paths;
- generated userdata, private build manifests, or local deployment evidence.

Public image builds must use a credential-free Wi-Fi profile and receive user-specific network credentials through first-boot setup or another device-local mechanism.

## Documentation

- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — component ownership, sockets, data flow and resource limits
- [`docs/API.md`](docs/API.md) — HTTP API reference and examples
- [`docs/HARDWARE.md`](docs/HARDWARE.md) — companion-daemon and hardware adapter guidance
- [`docs/OPERATIONS.md`](docs/OPERATIONS.md) — build, service, configuration, backup and troubleshooting procedures
- [`LICENSE`](LICENSE) — source license

Hardware acceptance, image provenance, OTA publication, flashing, slot confirmation, and rollback evidence belong in the product/build repositories and their release records, not in this UI source README.

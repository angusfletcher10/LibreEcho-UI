# LibreEcho-UI API Reference

Complete reference for the `/api/v1/` HTTP API.

## Authentication

| Header | Purpose |
|--------|---------|
| `Authorization: Bearer <token>` | Required for LAN access (if enabled) |
| `X-LibreEcho-CSRF: <token from GET /api/v1/config>` | Required for all state-changing requests; generated per daemon boot |
| `X-LibreEcho-Confirm: confirm-device-action` | Required for destructive actions |
| `Origin: http://<host>` | Required for CORS (if `--allowed-origin` set) |

When a private users file is supplied with `--users-file`, use `POST
/api/v1/auth/login` with a username and password to receive a short-lived
in-memory bearer session. `GET /api/v1/auth` checks the current session and
`POST /api/v1/auth/logout` invalidates it. User records contain only a username,
salt and SHA-256 password digest; the users file is never returned by the API.
Failed user logins are rate limited after five attempts in a 60-second window.

When the users file is absent, the API reports `authentication: bootstrap-required`
and the root page becomes the first-run account setup page. `POST
/api/v1/auth/bootstrap` accepts `username`, `password`, and `password_confirm` and
creates the first account atomically. The endpoint is one-shot: once it succeeds,
normal authentication is immediately required and the response includes a session
token for the new account.

Authenticated administrators can manage local accounts with `GET /api/v1/auth/users`,
`POST /api/v1/auth/users`, and `DELETE /api/v1/auth/users/{username}`. The last
remaining user cannot be removed. Passwords are never returned by these endpoints.

The development image may explicitly use `--allow-insecure-lan`, but that only
relaxes the Origin check. It does not disable configured user or bearer-token
authentication.

## Response Format

All responses use the same envelope:

```json
{
  "ok": true|false,
  "data": { ... },
  "error": {
    "code": "not_supported|invalid|io|busy|auth|update_rejected",
    "reason": "Optional sanitized machine-readable reason",
    "message": "Human-readable description"
  }
}
```

## Endpoints

For `POST /api/v1/system/update/upload`, a rejected installer response may include
`error.reason`, a bounded token containing only lowercase letters, digits, `_`, and
`-`. For example, `current_slot_not_confirmed` identifies the installer check
that refused the package; the field is omitted when the helper emits no `ERROR:`
token. `manifest_update_channel_mismatch` also receives a channel-specific human
message, and `generation_not_assembled` receives a message explaining that the
manual package needs feature payloads the device has not downloaded yet.

### Device telemetry

#### GET /api/v1/light

Returns ambient-light telemetry from the TSL2540 vendor driver. `available` is
false when no usable sensor is present; `lux` and `calibrated_lux` may be `0`
for a dark room. `bus` reports the actual detected I²C device, such as
`i2c 0-0039` or `i2c 1-0039`. Unsupported methods, including `HEAD`, return
`405`; a backend without this sensor returns `501`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "available": true,
    "lux": 95,
    "calibrated_lux": 95,
    "visible": 93,
    "infrared": 190,
    "gain": 64,
    "integration_us": 346368,
    "auto_gain": false,
    "powered": true,
    "driver": "tsl2540",
    "bus": "i2c 0-0039"
  },
  "error": null
}
```

### System Status

#### GET /api/v1/setup

Returns first-boot setup defaults and the connectivity prerequisites needed by
the setup page. The response remains available during a degraded Linux boot
when audio, network, or wake-word companion services are unavailable.

`vendor_firmware.state`, `verification`, `source_layout`, and `error` mirror
the bounded boot-time vendor-import status. `force_next_boot` reports whether
the one-shot compatibility marker is pending, and `wlan0_registered` reports
whether the kernel currently exposes the Wi-Fi interface. A degraded wake-word
adapter returns the valid fallback `wake_word: "Alexa"`.
`wake_engine` and `wake_sensitivity` report persisted preferences;
`GET /api/v1/setup/current` is a read-only alias. `POST /api/v1/setup` accepts
optional `wake_engine` with the same engine names and independent sensitivity
semantics as `/wake-word`. Provisioning `settings` accepts `wake_engine`,
`wake_sensitivity`, `executorch_sensitivity` and `microwakeword_sensitivity`.

`error` is `VENDOR_IMPORT_NO_COMPATIBLE_SET` when no complete, structurally
compatible firmware set exists (images before 0.14.7 report the same condition
as `VENDOR_IMPORT_NO_HASH_PINNED_SET`; the setup page treats both identically).
With `state: "failed"` the setup page shows the reason and a "Check again"
button instead of retrying indefinitely.

```json
{
  "ok": true,
  "data": {
    "wake_word": "Alexa",
    "vendor_firmware": {
      "state": "ready",
      "verification": "hash-pinned",
      "source_layout": "etc/firmware",
      "error": "none",
      "force_next_boot": false
    },
    "wlan0_registered": true
  },
  "error": null
}
```

#### POST /api/v1/setup

On the Linux backend, setup and Wi-Fi connection run in a single bounded
configuration worker. Reads remain available. Concurrent API mutations return
HTTP 409 (`busy`) until the worker finishes; retry them afterwards. Authentication,
CSRF and Origin checks still apply. Successful setup becomes visible to the parent
from the durable completion marker and saved setup fields, without replacing live
sessions. Mock-backend operations remain synchronous and in-process.

Validates and applies the first-boot hostname, initial volume, Wi-Fi profile,
wake-word preferences, and privacy choices. Hostname, audio, Wi-Fi, and durable
configuration failures abort the transaction with stage-specific errors.

`timezone` (POSIX TZ string) and `timezone_name` (IANA name) are optional;
the wizard sends the browser's zone. They follow the rules of
`PUT /api/v1/system/timezone`; `timezone_name` without `timezone`, or an
invalid value, is rejected with 400. Without them the device keeps UTC.

Wake-word support is optional: if its companion service returns
`LE_NOT_SUPPORTED`, setup continues, the submitted `wake_word` and
`wake_sensitivity` are still written to the canonical configuration, and the
boot-time restore retries them when the service becomes available. Other
wake-word errors abort setup. The bundled image currently exposes `Alexa` as
the supported first-run wake model. After settings and Wi-Fi are committed,
setup synchronously invokes the no-argument `/usr/local/sbin/libreecho-reconcile-features`
helper and waits for `/run/libreecho/startup-ready`. A reconciliation or
readiness failure returns `503` and leaves the setup-completion marker unwritten,
so setup remains retryable. Wi-Fi credentials are passed to the network
adapter for association but are never returned by the API or written to the
web configuration. The successful response includes the best-known `ip`; the
completion page uses the device's HTTP port `8080` for both the primary `<ip>`
LAN link and the separate `<hostname>.local` mDNS alternative. It must not copy
a host-side ADB forwarding port or reverse-proxy port from the setup page's
visible origin into normal user-facing device links. The `.local` name depends
on AirPlay 2/Avahi and client mDNS support, so the IP link remains available
when that service is disabled or unavailable.

#### POST /api/v1/setup/vendor-import-force-next-boot

Schedules one forced, owner-local firmware import for the next boot. This
endpoint creates only the mode-`0600` one-shot marker; it does not reboot the
device. The import remains structurally checked but is reported as
`forced-unverified`, never hash-pinned.

The request requires normal authentication, `X-LibreEcho-CSRF`, and this exact
confirmation body:

```json
{ "confirm": "force-unverified-owner-local-import" }
```

A successful response reports `force_next_boot: true`,
`reboot_required: true`, and `verification: "forced-unverified"`. An absent or
incorrect confirmation returns `400`; non-Linux backends return `501`; and a
marker write failure returns `503`.

#### GET /api/v1/status

Returns system health and telemetry. `light_lux` is the current ambient-light
reading in lux, or `-1` when no usable sensor is present; `0` is a valid dark-room
reading.

**Response:**
```json
{
  "ok": true,
  "data": {
    "backend": "linux",
    "simulated": false,
    "uptime_seconds": 3600,
    "cpu_percent": 15,
    "cpus": {
      "count": 4,
      "cores": [
        { "id": 0, "online": true, "utilization_percent": 12, "frequency_khz": 1300000 }
      ]
    },
    "memory_percent": 45,
    "memory_used_mb": 450,
    "memory_total_mb": 1000,
    "storage_percent": 30,
    "storage_used_mb": 2400,
    "storage_total_mb": 8000,
    "storage_available": true,
    "storage_state": "filesystem",
    "temperature_c": 42,
    "light_lux": 95,
    "device_state": "online"
  },
  "error": null
}
```

When the recovery image has only its in-memory root filesystem mounted, the
API reports `storage_available: false`, `storage_percent: null`, and
`storage_used_mb: null`. It may still report the raw eMMC capacity in
`storage_total_mb` with `storage_state: "block-device-unmounted"`; this is
capacity information, not a claim about used space.

#### GET /api/v1/device

Returns device information.

**Response:**
```json
{
  "ok": true,
  "data": {
    "name": "LibreEcho",
    "hostname": "libreecho",
    "room": "Kitchen",
    "model": "LibreEcho device",
    "serial": "unavailable",
    "os_version": "LibreEcho OS",
    "kernel": "6.1.x",
    "hardware_revision": "adapter pending",
    "backend": "linux",
    "audio": {
      "capture": {
        "rate_hz": 16000,
        "raw_channels": 9,
        "microphones": 7,
        "transport_channels": 2,
        "format": "pcm_s24_3le",
        "valid_bits": 16,
        "beamforming": "12 fixed superdirective beams on mics 0, 1, 3 and 4 with SNR-based beam selection",
        "high_pass_hz": 80,
        "digital_gain": "4.0x",
        "response": "flat within 0.5 dB, 200 Hz to 7 kHz",
        "noise_floor_dbfs": -65.3,
        "thd_n_percent_max": 0.2,
        "clipping_from_input_amplitude": 16000
      },
      "output": {
        "rate_hz": 48000,
        "channels": 2,
        "format": "pcm_s16_le",
        "mixer_volume_range": "0-175, unity at 127",
        "buses": ["media", "system", "announcement", "alarm"]
      },
      "streaming": {
        "decoders": [],
        "available": ["airplay2", "bluetooth-a2dp"],
        "note": "no compressed-audio decoder on this image; AirPlay 2 and Bluetooth A2DP provide streaming playback"
      }
    }
  },
  "error": null
}
```

`audio` describes what the hardware and this image can do; it is reference
information and none of it is settable here. Every member is optional: an older
daemon omits `audio` entirely and the mock backend does not synthesize one, so
clients must render what is present rather than assume a field exists.

`streaming.decoders` being empty is the meaningful case today — the device has
no compressed-audio decoder, so it cannot play a stream URL itself.
`streaming.available` lists how audio does reach it: already decoded, over
AirPlay 2 and Bluetooth A2DP.

On supported devices, the first-boot hostname is platform-defined and can be
changed by the user. A selected hostname is stored in
`/data/libreecho/config/web-config.json` and takes precedence on later boots.
Device-specific identifiers are not included in public API examples.

#### GET /api/v1/local-services
#### PUT /api/v1/local-services

Persistent local services (#170): the owner's own programs under
`/data/libreecho/local/services`, run by the Platform supervisor once
`/data/libreecho/local/enabled` exists. GET returns
`{available, enabled, path_safe, state, services:[{name, state}], path}`:
`available` is whether this build has the supervisor, `path_safe` is false when
`/data/libreecho/local` is a symlink or not a directory, and `state` /
`services` come from the supervisor's status (`running`, `disabled`,
`not-running`, `skipped:boot-loop-guard`, `skipped:path-unsafe`; per service
`running`, `down`, `failed`, `exited:<code>`). Only names and states are
reported. PUT `{"enabled": true|false}` (a single top-level boolean, CSRF
required) creates or removes the marker; switching on creates the directory
layout (mode 0700) and clears the boot-loop guard. A symlinked or non-directory
root is refused with `409` and never followed.

`room` is the optional room this device is in, or `""` when unset.

#### PUT /api/v1/device

Set or clear the optional room (`{"room":"Kitchen"}`; `""` clears it). The room
is at most 48 bytes of UTF-8 on one line, without quotes or backslashes; other
input returns `400` and changes nothing. It is stored in `web-config.json`, so it
works whatever the assistant mode. The local assistant tells the model "The
device is in the Kitchen." on each turn, and in Home Assistant mode it is sent as
the ESPHome `suggested_area` when Home Assistant adds the device. It is included
in configuration export and restored by import.

**Response:** device information (same as GET).

#### GET /api/v1/news
#### PUT /api/v1/news
#### POST /api/v1/news/refresh

LibreEcho News (#121): a short curated list of releases, progress,
announcements and security notes. It is **off by default** because it contacts
the network on its own. When on, the device fetches the public `news-v1.json`
from `https://dl.libreecho.org/news/news-v1.json`, then the GitHub release asset
`news-feed/news-v1.json`, only when a client asks for news: at most every 12
hours, an hour after a failure, and no sooner than 5 minutes for a manual
refresh. The request carries no cookies, query string or device identifiers. A
document is accepted only if it is at most 32 KiB, `schema` is
`libreecho-news-v1`, it has at most 20 items with unique `[a-z0-9._-]` ids,
`YYYY-MM-DD` dates, plain-text titles and summaries, and `https://` links on
`github.com`, `libreecho.org` or `dl.libreecho.org`; otherwise the last good copy
is kept. Items of an unknown type are skipped.

GET returns `{enabled, supported, state, last_success_epoch, last_attempt_epoch,
last_error, items:[{id,type,date,title,summary,url,severity?}]}`, newest first,
where `state` is `disabled`, `fresh`, `stale`, `refreshing`, `never` or
`unsupported`. It never waits for the network: if a refresh is due it starts one
in the background and reports `refreshing`. PUT `{"enabled": bool}` turns news
on or off (off deletes the cached copy). POST `/news/refresh` returns `202`,
`429` within 5 minutes of the last attempt, `409` while news is off.

### Audio

#### GET /api/v1/playback

Returns the unit's unified playback state. `state` is one of `idle`, `playing`,
`system`, `announcing`, or `alarm`; priority buses can overlap. `source`
identifies the active integration when known. Track metadata is nullable
because not every sender or future integration supplies it.

When audiod reports an active sleep generator and playback has no named
integration or real media metadata, `source` is `noise` and `metadata.title`
is `White Noise`, `Pink Noise`, `Brown Noise`, or `Heartbeat`, taken from the
active `noise.source` (`noise.colour` for legacy daemons). These are generator
labels, not sender track metadata. Stopped/expired generators and unavailable
or unknown noise state do not supply labels. Radio and named integrations,
real media metadata, and priority audio retain their existing presentation.
The label is rebuilt from live state on every request, including colour/source
changes; no noise title is cached. Sleep audio still uses the Audio page's Stop
control, not `/playback/transport`; all transport flags are false for noise.

```json
{
  "ok": true,
  "data": {
    "state": "playing",
    "source": "radio",
    "buses": {
      "media": true,
      "system": false,
      "announcement": false,
      "alarm": false
    },
    "metadata": {
      "available": true,
      "title": "Artist - Track title",
      "artist": null,
      "album": null,
      "station": "Groove Salad"
    },
    "transport": {
      "play": false,
      "pause": false,
      "stop": true,
      "reason": "A live radio stream can be stopped but not paused; starting it again rejoins the broadcast where it is now."
    }
  },
  "error": null
}
```

`source` is `radio` while radiod is streaming, and that answer comes from
radiod rather than from the audio engine's status file: radiod writes straight
onto the media bus, so it reporting a live player is a fact even when the
engine that writes the status file is not running.

`metadata.station` is the station's display name — the `name` from the stored
station list when the playing URL matches one, otherwise the `icy-name` the
stream sent about itself, and `null` when neither exists.

`metadata.title` for radio is the ICY `StreamTitle` the station interleaves
into the audio. It is `null` when the station sends no metadata at all, which
many do not: no title is derived from the URL or the station name to fill the
gap. `artist` and `album` are always `null` for radio — `StreamTitle` is one
free-text field, usually but not reliably `Artist - Title`, and splitting it on
a hyphen would invent structure the station never sent.

`transport` says what this device can actually do to whatever is playing, so a
client can disable a control with a reason instead of offering one that fails:

| Field | Meaning |
| --- | --- |
| `play` | `POST /api/v1/playback/transport` with `play` will start something |
| `pause` | always `false`; see below |
| `stop` | there is something playing that this device can stop |
| `reason` | one sentence explaining the limit, suitable for display |

`pause` is always `false`, and this is a property of the device rather than a
gap in the implementation. Internet radio is a live stream with no buffered
position to resume from, so radiod can stop and reconnect but cannot pause.
AirPlay and Bluetooth are the other way round: the phone is the controller and
LibreEcho is the speaker. `airplayd` exposes status and an enable switch only,
and the Bluetooth stack here is an AVRCP *target*, which answers transport
commands and has no path to send them.

#### POST /api/v1/playback/transport

Starts or stops what is playing. Requires `X-LibreEcho-CSRF`.

**Request:**
```json
{ "action": "stop" }
```

`stop` stops internet radio. `play` starts the last station started in this
session again; that is a fresh connection which rejoins the broadcast live, not
a resume. The remembered station is held in memory only and is forgotten on
restart, because after a reboot nothing was interrupted and offering to resume
something would be a guess.

`pause` is accepted and answered `501` with the reason, rather than rejected as
an unknown action: a client that asks deserves to be told why the device cannot
do it.

| Status | Meaning |
| --- | --- |
| `400` | `action` was missing or was not `play`, `pause` or `stop` |
| `405` | method other than `POST` |
| `409` | nothing to stop, nothing to start again, or a stream is already playing |
| `501` | `pause`, or this image has no stream player |
| `503` | the command reached the player and failed |

The successful response is the same document as `GET /api/v1/playback`, read
after the action, so a client can re-render from it without a second request.

This is the only transport in the product. `agentd` has no radio path, so
"stop" spoken over the music does not reach radiod, and the physical buttons
do not either: `buttond` handles volume up, volume down and microphone mute
only, so the `Play / pause` short-press action stored by `PUT /api/v1/buttons`
is a saved preference that nothing acts on yet.

#### GET /api/v1/audio

Returns current audio state. `volume` and `notification_volume` are audiod's
logical 0–100 master, not a readback of the physical PCM codec index. On Linux,
audiod holds the codec at 0 dB (raw minimum + 127) and atomically publishes the
logical level at `/run/libreecho-audio/master.volume` for pre-DSP gain on every
playback bus. Sender callbacks can temporarily change that level; local API or
button choices immediately publish their level and become the post-playback
restoration target. A later sender callback may change playback again without
changing that local restoration target.
The physical index is guarded even during AirPlay; ordinary volume changes
publish software gain without rewriting the codec. A valid runtime master level
wins on audiod restart over the persisted `LE_AUDIO_VOLUME` configuration (which
is a fallback only when the runtime level is absent or invalid, such as after a
reboot clears `/run`). A pending AirPlay restoration retains its saved local
baseline until it can publish it, before accepting new sender or local changes.
audiod creates and verifies the runtime directory before publication and retries
transient startup publication failure; missing or unknown PCM reference remains
unavailable rather than using an unsafe mixer-percentage fallback.
A failed output initialization is reported through `output_available: false`,
not inferred from a default level. When the audio adapter is absent, this remains a
successful `200` response with `data.available: false` and
`data.unavailable: true`; the browser uses that explicit capability result to
render the existing unsupported state without logging an HTTP error.

**Response:**
```json
{
  "ok": true,
  "data": {
    "volume": 50,
    "microphone_gain": 65,
    "notification_volume": 70,
    "microphone_muted": false,
    "startup_sound": true,
    "amplifier_on": true,
    "output_available": true,
    "tts_engine": "sherpa",
    "tts_voice_settings": "audio",
    "volume_leveling": false,
    "reply_volume": 50,
    "reply_volume_custom": false,
    "duck_percent": 25,
    "duck_percent_custom": false,
    "eq": { "preset": "flat", "bass": 0, "low_mid": 0, "high_mid": 0, "treble": 0 },
    "boost_db": 0,
    "microphone_mix": "beamformer",
    "microphone_lane": -1,
    "tts_voice": "southern-female",
    "tts_voices": [
      { "id": "southern-female", "name": "Southern English — female" },
      { "id": "northern-male", "name": "Northern English — male" }
    ]
  },
  "error": null
}
```

`tts_engine` is the engine that actually speaks: `sherpa` (on device),
`wyoming` (the Wyoming server configured in `/voice-pipeline` custom mode) or
`home-assistant` (the Assist pipeline). `tts_voice_settings` names where that
engine's voice is set: `audio` (this endpoint), `voice-pipeline` or
`home-assistant`. `tts_voice` and `tts_voices` always describe the engine in use:
the local voices for `sherpa`, the configured Wyoming voice as a single entry for
`wyoming`, and an empty list with an empty `tts_voice` for `home-assistant`.

#### PUT /api/v1/audio

Update audio settings.

`tts_voice` changes the on-device voice and is accepted only while `tts_engine`
is `sherpa`. In the other modes it returns `409`, and nothing else in the request
is applied; the Wyoming voice is set with `PUT /api/v1/voice-pipeline`
(`tts_voice`). An over-long or malformed `tts_voice` returns `400`.

**Request:**
```json
{
  "volume": 75,
  "microphone_gain": 80,
  "microphone_muted": false,
  "microphone_mix": "beamformer",
  "microphone_lane": -1,
  "tts_voice": "southern-female",
  "volume_leveling": true,
  "reply_volume": 35,
  "duck_percent": 5,
  "eq": { "preset": "vocal" },
  "boost_db": 3
}
```

All fields are optional. `microphone_mix` chooses how the four speech
microphones become the mono voice stream: `beamformer` (the default; fixed
beams, following the strongest talker), `average` (the mean of the four
speech microphones) or `single` (the lowest-numbered speech microphone). It
is persisted, applied to the running voice stream without a restart, and an
unknown value is rejected with `400`. `microphone_lane` picks the array
microphone used by `single`: `0` to `6` is array microphone 1 to 7, and `-1`
(the default) is automatic, the lowest-numbered speech microphone. It is
persisted, applied at once, and kept while the mode is not `single`; a value
outside `-1` to `6` is rejected with `400`. Only one array microphone can be
chosen this way: USB and Bluetooth microphones are not available on this
hardware (see `docs/MICROPHONE_ARCHITECTURE.md`). The beamformer keeps running in every
mode, so the direction-of-arrival preview stays live; only the output
changes. `volume_leveling` switches the audio engine's
stock-style music automatic volume leveling (AVL) on or off. It is
**experimental and off by default** (the current leveler can make loudness
surge on some music; a stock-accurate rework is planned), persisted across
restarts, and applies only to music (Bluetooth,
media and AirPlay), never to announcements, alarms or system sounds. A
non-boolean value is rejected with `400`.

`reply_volume` (integer `0`–`100`) gives spoken assistant replies (local and
Home Assistant), announcements and chimes their own level, separate from the
music: audiod persists it and publishes it as
`/run/libreecho-audio/reply.volume`, and the audio engine plays the system and
announcement buses at that level on the same curve as the master, while music,
other media and alarms keep `volume`. Master volume `0` still silences
everything. `"reply_volume_custom": false` returns replies to following the
master (the default; the runtime file is then absent). GET reports
`reply_volume` (equal to `volume` while following), `reply_volume_custom`, and
`notification_volume` as the level replies actually use. An out-of-range or
non-integer `reply_volume`, a non-boolean `reply_volume_custom`, or
`reply_volume_custom: true` without `reply_volume` is rejected with `400`
before anything changes. Home Assistant sees the same level as the `Reply
volume` number entity (config category, 0–100 %); setting it there sets a
separate level. The audible effect needs a LibreEcho-Platform audio engine
that reads `reply.volume` (0.14.6 and later); older engines ignore it.

`duck_percent` (integer `0`–`100`) is the residual media level while music and
other media are ducked under higher-priority audio — voice turns,
announcements and chimes. `0` mutes media completely while ducked. It is
persisted by audiod and published for the audio engine as
`/run/libreecho-audio/duck.volume` (a plain percent, like `reply.volume`).
`"duck_percent_custom": false` returns ducking to the engine's compiled
default (about 25 percent; the runtime file is then absent). Alarms always
mute media fully regardless of this setting. GET reports `duck_percent`
(the level in effect, equal to the engine default while following) and
`duck_percent_custom`. An out-of-range or non-integer `duck_percent`, a
non-boolean `duck_percent_custom`, or `duck_percent_custom: true` without
`duck_percent` is rejected with `400` before anything changes. While a
custom level is set, a Home Assistant voice turn also keeps media ducked from
the wake word until the reply has played: esphomed keeps
`/run/libreecho-audio/duck.hold` fresh for the turn and the engine ducks
while it is (a hold older than 3 s is ignored). With the engine default
(`duck_percent_custom: false`, the factory setting) there is no hold and
ducking is exactly as before. The audible effect needs a LibreEcho-Platform
audio engine that reads `duck.volume` and `duck.hold` (0.14.7 and later);
older engines keep their compiled duck level.

`eq` is the owner's four-band equaliser: `bass` (low shelf), `low_mid`
(peaking, 400 Hz), `high_mid` (peaking, 2.5 kHz) and `treble` (high shelf),
each a number from `-6` to `6` dB in steps of `0.5`, plus `preset`, one of
`flat`, `bass_boost`, `treble_boost`, `vocal`, `loudness`, `late_night`,
`warm` or `custom`. Any subset may be sent: bands left out keep their value.
A named preset sets its own four values (below), and bands sent with it
override them. The preset name is for display only; the four numbers are what
apply. GET reports the name that matches the values: a named preset only
while all four are exactly its own, `flat` whenever all four are `0`,
otherwise `custom` (moving a band of a preset without naming one makes it
`custom`).

| `preset` | `bass` | `low_mid` | `high_mid` | `treble` |
|---|---|---|---|---|
| `flat` | 0 | 0 | 0 | 0 |
| `bass_boost` | +5 | +1 | 0 | 0 |
| `treble_boost` | 0 | 0 | +2 | +5 |
| `vocal` | −2 | +1 | +4 | +1 |
| `loudness` | +4 | −1 | +1 | +4 |
| `late_night` | −4 | 0 | +2 | 0 |
| `warm` | +3 | +1 | −1 | −3 |

`boost_db` (`0`, `3` or `6`) is the speaker gain boost, a makeup gain ahead of
the speaker protection, which still limits loud passages. audiod persists both
and publishes them for the audio engine as `/run/libreecho-audio/tone.conf`
(`schema=2` with `bass_db`, `low_mid_db`, `high_mid_db`, `treble_db`) and
`boost.conf` (`schema=1`, `boost_db`), each written atomically and absent while
flat / 0 dB. A band outside `-6`–`6` or off the `0.5` step, a non-number band,
an unknown band or preset name, an `eq` that is not an object, and a
`boost_db` other than `0`, `3` or `6` are rejected with `400` before anything
changes. The configuration export and import carry them as `eq_preset`,
`eq_bass`, `eq_low_mid`, `eq_high_mid`, `eq_treble` and `boost_db` (optional on
import), and the settings copy carries the same keys in the `audio` group. The
audible effect needs a LibreEcho-Platform audio engine that reads the schema 2
`tone.conf` and re-reads both files while playing.

**Response:** Updated audio state (same as GET).

#### POST /api/v1/audio/test

Play a test tone. This is an explicit playback request and can be audible
while Do Not Disturb is on. It does not turn off Do Not Disturb.

**Response:**
```json
{
  "ok": true,
  "data": { "playing": true },
  "error": null
}
```

#### POST /api/v1/audio/sample

Play one bundled raw sound by name for previewing the action-button rotation.
The request is state-changing and requires `X-LibreEcho-CSRF`.

**Request:**
```json
{ "name": "action-1" }
```

Names must be 1–48 characters and contain only lowercase letters, digits,
hyphens, or underscores. The mock backend returns `501` because it has no
speaker; a target without `audiod` does the same.

**Response:**
```json
{
  "ok": true,
  "data": { "playing": true },
  "error": null
}
```

Other methods return `405`.

#### POST /api/v1/audio/announce

Speak text through the local TTS service and `audiod` announcement bus. This
is the supported path for external local services; they do not need direct
access to the model, PCM FIFO, ALSA device, or amplifier.

**Request:**
```json
{
  "text": "Now playing Don’t Look Back in Anger by Oasis"
}
```

**Response:**
```json
{
  "ok": true,
  "data": { "speaking": true },
  "error": null
}
```

Use `POST /api/v1/audio/announce/stop` with `{}` to interrupt the active
announcement. State-changing API calls require the normal CSRF header and,
when configured, local API authentication.

### Microphone beams

#### GET /api/v1/microphones/beams

A live snapshot of micd's fixed beamformer, for checking that beamforming
works and roughly where sound is coming from. The **Audio** page draws it as
the *Direction of arrival* preview under **Microphones**, polling about four
times a second. No audio is returned.

micd refreshes the snapshot every 8 ms hop while a beamformed stream is
running; the wake word service keeps one open. Angles are degrees clockwise
from the front (the volume-down side) viewed from above, the same frame as
`calibration.geometry` in `GET /api/v1/baby-monitor`.

```json
{
  "ok": true,
  "data": {
    "running": true,
    "age_ms": 3,
    "hops": 51234,
    "hop_ms": 8,
    "switches": 17,
    "reference": "0 deg front (volume down), clockwise viewed from above",
    "selected_deg": 90,
    "locked": false,
    "doa_deg": 88.4,
    "peak_db": -41.2,
    "contrast_db": 5.1,
    "beams": [
      { "deg": 0, "power_db": -46.0, "snr_db": 1.2 },
      { "deg": 30, "power_db": -43.9, "snr_db": 3.0 }
    ]
  },
  "error": null
}
```

- `beams`: one entry per beam (12). `power_db` is smoothed speech-band
  (312 Hz–4 kHz) power in dB relative to a full-scale tone; `snr_db` is that
  power over the beam's running noise floor, which is what beam selection
  scores, so steady sources such as music fade from it within a few seconds.
- `doa_deg`: the strongest beam refined by a parabola through it and its two
  neighbours. Treat it as a rough direction: with the stock four microphones
  the beams are broad below about 1 kHz.
- `contrast_db`: how far the strongest beam stands above the average beam.
  Near 0 dB the sound field is diffuse and `doa_deg` means little.
- `selected_deg`: the beam currently feeding the voice pipeline; `locked` is
  true when it has been pinned rather than chosen automatically.
- `running` is `false` (with a `reason`) when no beamformed stream is open.
- The mock backend returns a simulated source circling the device every 20 s,
  with `"simulated": true`.

`503` when micd is not running or its beam state cannot be read.

### Baby Monitor

The web UI shows this on the **Nursery** page (renamed from Baby Monitor in
0.14.1, with the old `/baby-monitor` page address redirecting), alongside the
sleep sounds from `POST /api/v1/audio/noise`. The API paths are unchanged.

#### GET /api/v1/baby-monitor/stream

Streams selected microphone PCM for local browser playback. The response is
HTTP/1.1 chunked and intentionally has no `Content-Length` because it is live.
The shared wake-word lane is returned as `audio/L16; rate=16000; channels=1`;
the raw fallback is `audio/L24; rate=16000; channels=9`. Both responses include
the `X-LibreEcho-Audio` format contract, `Cache-Control: no-store`, and
`Accept-Ranges: none`. Authentication is applied when enabled, and the stream
is aborted when the browser closes the connection.

### Timers and alarms

#### GET /api/v1/timers

Returns the bounded timer schedule. Each entry has an `id`, `kind` (`countdown`,
`alarm` or `reminder`), `state` (`pending` or `ringing`), `seconds_remaining`,
and an optional `label`. A `reminder` also carries its `time` (local `HH:MM`)
and `days`, and is never in the `ringing` state: the device speaks it at its
time and it leaves the schedule, or moves to its next day when it repeats. The response also includes `ringing`, `missed`, and
`available`. When `timerd` is absent, this GET still returns HTTP 200 with
`available: false`, an empty `timers` array, and zero `ringing`/`missed`
counts. Timer writes return the standard 503 unavailable response instead.

#### POST /api/v1/timers

Creates a countdown and requires `X-LibreEcho-CSRF`.

```json
{ "seconds": 600, "label": "pasta" }
```

`seconds` is required and must be 1–604800. `label` is optional, but if
present must be a valid JSON string whose UTF-8 encoding is no longer than 47
bytes; oversized, malformed, or control-character labels return HTTP 400 rather
than being truncated or changed. Leading whitespace is preserved when the
schedule is persisted and restored. Success returns
HTTP 201 with `{ "id": number }`. The fixed schedule holds at most 16 active
entries; a valid request when it is full returns HTTP 409 with error code
`busy`.

#### POST /api/v1/timers/dismiss

Dismisses all currently ringing timers, leaves pending timers untouched, and
returns `{ "dismissed": number }`. Requires `X-LibreEcho-CSRF`.

#### DELETE /api/v1/timers/{id}

Cancels one pending timer by numeric ID. Ringing timers are not cancelled by
this route; use `/timers/dismiss` to silence them. The entire path component
must be a nonzero decimal integer; malformed, ringing, out-of-range, missing,
or already-cancelled IDs return HTTP 404 without removing another timer.
Requires `X-LibreEcho-CSRF`.

#### POST /api/v1/reminders

Sets a spoken reminder and requires `X-LibreEcho-CSRF`. At its time the device
plays a short chime and then says "Reminder: " followed by the label.

```json
{ "time": "08:00", "label": "take the pills", "days": "weekdays" }
```

`time`, `label` and `days` follow the rules for `POST /api/v1/alarms`, except
that `label` is the spoken text. Leave `days` out for a one-off reminder, which
fires at the next occurrence of `time` and then leaves the schedule. Success
returns HTTP 201 with `{ "id", "time", "days", "due_epoch" }`. Reminders share
the schedule and its 16-entry capacity, persist across restarts, and are listed
on `GET /api/v1/timers` with `kind: "reminder"`. Cancel one with
`DELETE /api/v1/timers/{id}`. A malformed body returns 400; an unset clock or a
full schedule returns 409 with error code `busy`.

#### GET /api/v1/alarms

Returns the pending and ringing alarms, a subset of the shared timer schedule
(`/timers` lists them too, with `kind: "alarm"`). Each entry has an `id`,
`state` (`pending` or `ringing`), `time` (the local 24-hour `HH:MM` it rings
at), `days` (the repeat days as a comma list, or `""` for a one-off),
`due_epoch` (the same instant as Unix seconds), `seconds_remaining`, and an
optional `label`. A repeating alarm's `time` is the time it is set for, even
while a snooze has moved its `due_epoch`. `available` is `false` when `timerd`
is absent.

#### POST /api/v1/alarms

Sets an alarm and requires `X-LibreEcho-CSRF`.

```json
{ "time": "07:00", "label": "wake up", "days": "weekdays" }
```

`days` is optional. Leave it out (or send `""`) for a one-off alarm. Otherwise
send a comma list of lower-case names (`sun,mon,tue,wed,thu,fri,sat`), or one
of `daily`, `weekdays`, `weekends`. A repeating alarm rings at its time on each
of those days, in the device time zone, and after it rings or is stopped it
moves to its next day rather than disappearing. Cancelling it removes the
whole repeat. An unknown day list returns 400.

`time` is required and must be `HH:MM` on a 24-hour clock (no seconds and no
am/pm). It rings at the next occurrence of that time in the device time zone:
if the time has passed today it is tomorrow, so an alarm is never in the past.
A pending alarm keeps its local time when the device time zone changes (see
`PUT /api/v1/system/timezone`): it is rescheduled to the same `HH:MM` in the new
zone, except while it is snoozed.
`label` is optional, with the same rules as timer labels. Success returns HTTP
201 with `{ "id", "time", "days", "due_epoch" }`. A malformed body or time returns 400.
An unset clock (no network time yet), a full schedule, or a time-of-day that
cannot be placed returns 409 with error code `busy`; retry once the clock is
set. Alarms survive a restart: they are persisted with the other timers and
restored once the clock is valid.

#### DELETE /api/v1/alarms/{id}

Cancels one pending alarm. The id must name an alarm: a countdown id, a
ringing alarm, or an unknown id returns HTTP 404 and removes nothing. Use
`/timers/dismiss` to silence a ringing alarm. Requires `X-LibreEcho-CSRF`.

#### POST /api/v1/alarms/snooze

Snoozes every ringing alarm for five minutes; it rings again then, and a
repeating alarm keeps its days. Countdowns are not snoozed. Returns 200 with
`{ "snoozed": n }`, where `n` is zero when no alarm was ringing. Requires
`X-LibreEcho-CSRF`. The same snooze is available from the action button while
an alarm rings, and by saying "snooze".

#### GET /api/v1/alarms/sunrise

Returns the sunrise wake light lead time as `{ "lead_minutes": n }`. Zero is
off, the default. While an alarm is pending and inside its lead, the LED ring
fades up from dark red to warm white over that many minutes, then holds warm
white until the alarm is dismissed or snoozed. Voice, playback and other ring
states keep priority over the fade.

#### PUT /api/v1/alarms/sunrise

Sets the lead time for every alarm. The body is a single top-level integer,
`{ "lead_minutes": n }`, where `n` is 0 (off) or from 5 to 30. Anything else
returns HTTP 400 and changes nothing. Returns 200 with the saved value. The
setting is stored separately from the alarm schedule and survives restarts.
Requires `X-LibreEcho-CSRF`.

Alarms can also be set and cancelled by voice without a language model:
"set an alarm for 7am", "wake me at seven thirty in the evening", "set an
alarm for 6:30am on weekdays", "cancel my alarm", "snooze". Reminders work the
same way: "remind me to take the pills at 6pm", "remind me every weekday at 8
am to check the cooker", "cancel my reminder". A reminder's text runs from "to"
to the last "at" in the request; a time without am or pm is asked about. A clock time
without am or pm is asked about, not guessed. Snooze only does something while
an alarm rings; otherwise the request goes to the language model as before.

The timer page refreshes its status while open so countdowns and ringing state
remain current. Timer state is persisted atomically with a restrictive
permissions policy and is restored after the wall clock becomes valid.

### Owner sounds

The owner can replace three device sounds with their own (#410). Nothing
changes until a sound is uploaded: with no upload every event keeps its
built-in sound.

| Event | Plays | Built-in sound | Longest sound |
|---|---|---|---|
| `wake` | when the local assistant starts listening | the short chirp | 1000 ms |
| `end` | when the local assistant stops listening | none | 2000 ms |
| `timer` | while a timer or alarm rings | the two-tone ring | 5000 ms |

The `wake` and `end` chimes belong to the local assistant pipeline. The Home
Assistant (ESPHome) path stays visual-only, as before. A timer sound longer
than the two-second ring period plays back to back. Dismissing the timer stops
it: the writer ends on a faded chunk, and what is already queued for the
speaker (at most about a third of a second) plays out. The speaker can take
about 1.5 seconds to wake from idle; a longer sound waits for it and then plays
in full.

Sounds are stored as 48 kHz mono files (`sound-<event>.raw`, mode 0600)
directly in `/data/libreecho/config`. They survive reboots and OTA updates,
are included in a device backup and are removed by a factory reset. They are
not part of the JSON configuration export.

#### GET /api/v1/sounds

Returns `rate`, `format` (`"wav"`), `max_upload_bytes` and a `sounds` array.
Each entry has `id`, `name`, `selected` (`custom` or `default`), `uploaded`,
`duration_ms` of the uploaded sound, `max_ms` and `default` (the built-in
sound).

#### PUT /api/v1/sounds/{event}

Uploads the owner's sound and selects it. The body is a WAV file sent as-is
(`Content-Type: audio/wav`). It must be 16-bit integer PCM, mono or stereo,
8000-48000 Hz, and no larger than 1 MiB. It is averaged to mono, resampled to
48 kHz and stored atomically. This route streams past the 16 KiB API body
limit like the OTA upload, one upload at a time. It requires
`X-LibreEcho-CSRF`.

```sh
curl -X PUT -H "X-LibreEcho-CSRF: $CSRF" -H 'Content-Type: audio/wav' \
     --data-binary @chime.wav http://echo.local:8080/api/v1/sounds/wake
```

Invalid files are rejected and the stored sound is left unchanged:

- 400 `invalid_sound`: not WAV, or not 16-bit PCM mono or stereo at 8-48 kHz
- 413 `sound_too_long`: longer than the event allows
- 413 `sound_size`: larger than 1 MiB
- 404: unknown event
- 409 `busy`: another upload is running

The web UI also accepts Opus, Ogg, MP3 and anything else the browser can
decode. It converts the file to WAV in the browser before uploading.

#### POST /api/v1/sounds/{event}/select

`{ "selected": "custom" }` or `{ "selected": "default" }`. Switching to
`default` keeps the uploaded sound so it can be selected again. Selecting
`custom` with nothing uploaded returns 409. Requires `X-LibreEcho-CSRF`.

#### POST /api/v1/sounds/{event}/preview

Plays the uploaded sound on the device, whether or not it is selected.
Returns 409 when nothing is uploaded or another sound is still playing.
Requires `X-LibreEcho-CSRF`.

#### DELETE /api/v1/sounds/{event}

Removes the uploaded sound. The event goes back to its built-in sound.
Requires `X-LibreEcho-CSRF`.

### Voice assistant

The voice assistant uses local wake-word detection, post-AEC microphone audio,
local streaming speech recognition, a subscription-authenticated response
provider, and the same local announcement bus as the announce API. It never
accepts or falls back to an OpenAI API key.

#### GET /api/v1/voice-pipeline

Returns speech-pipeline configuration and endpoint health. The response also
includes the persisted `listening` object and the latest bounded restart state:

```json
{
  "max_utterance_ms": 6000,
  "end_silence_ms": 1500,
  "vad_floor_rms": 45,
  "noise_suppression": false,
  "restart": {
    "state": "ready",
    "phase": "",
    "error": ""
  }
}
```

`max_utterance_ms` accepts 2000–20000 milliseconds, `end_silence_ms` accepts
200–3000 milliseconds, and `vad_floor_rms` accepts 1–1024. These values are
read from the same persisted `web-config.json` used by `libreecho-sttd`; they
are not inferred from the web daemon's environment.

`noise_suppression` (boolean, default `false`, stored as
`voice_noise_suppression`) runs an on-device steady-noise suppressor on the
speech sent to the assistant: the audio `libreecho-esphomed` streams to Home
Assistant and the audio the local pipeline in `libreecho-agentd` sends to
speech recognition. It is a short-time Wiener filter (256-point frames, 15 dB
deepest cut, 16 ms added delay) that runs after echo cancellation; the wake
word keeps hearing the unsuppressed audio. Changing it restarts the voice
pipeline like the other listening fields.

#### PUT /api/v1/voice-pipeline

Updates the pipeline mode and optional Wyoming settings. The listening fields
are writable here and are validated before any setting is committed:

```json
{
  "mode": "local",
  "max_utterance_ms": 6000,
  "end_silence_ms": 1500,
  "vad_floor_rms": 45,
  "noise_suppression": true
}
```

Malformed or out-of-range listening fields return HTTP 400 and leave the
previous configuration unchanged. The request requires `X-LibreEcho-CSRF`.

The mode and the Home Assistant integration bit 1 select the same ESPHome
satellite on TCP 6053. Selecting `home-assistant` enables it; selecting `local`
or `custom` disables it. Disabling the integration restores the previous Local
or Custom selection (Local when none was saved). Custom Wyoming Whisper/Piper
client settings and the local assistant configuration are kept while HA owns
voice. There is no legacy satellite selector or compatibility state.

On Linux, activation is a bounded tracked restart job without blocking normal
APIs. The accepted response is `202` with `restart.state: "pending"`; a second
voice update while pending receives `409`. Poll GET for completion. While
pending, `restart.phase` is `starting` for the requested pipeline and
`rolling-back` after a failed start; it is empty when no transition is pending.
A read-only GET never starts a rollback; the once-a-second server tick does. The
job has a 120-second overall deadline, above the assistant daemon's dependency
wait, so a healthy slow start is not cut off while a wedged one is. A deadline
stops the init script's process group before the transition moves on, and
`restart.error` then reports that the transition timed out. A failed transition
restores persisted voice intent and the prior running service graph, then
reports `failed` with a nonempty `restart.error`. Rollback failure is reported
explicitly. The next PUT acknowledges the completed failure with `503`. HA
activation is rejected with `501` if `libreecho-esphomed` is not installed.

The response always includes:

```json
"home_assistant": {
  "protocol": "esphome",
  "port": 6053,
  "ready": false,
  "connected": false
}
```

`ready` binds validated daemon status to the trusted executable, PID/start
time/boot identity and ownership of the expected listening socket. `connected`
additionally reflects a real native API session. Audio readiness remains
separately gated by adapter/privacy state. An unrelated listener or pidfile is
not evidence; missing, malformed, stale or mismatched status reports false.
Both fields are false outside HA mode.

The private `esphome_noise_key` is a validated, canonical base64 32-byte Noise
PSK, stored in mode-0600 configuration and backups. Like an ESPHome YAML
`api: encryption: key:`, the satellite always owns a key: `libreecho-esphomed`
generates a random one on first start when none is stored, and a key Home
Assistant later pushes replaces it. A plaintext client receives ESPHome's
explicit "requires encryption" reject, so Home Assistant asks for the key.
Missing or old `ha_protocol` normalizes to `esphome`. Ordinary config
GET/export, voice status, logs and diagnostic exports must not reveal the key;
only `GET /api/v1/home-assistant` returns it.

#### GET /api/v1/home-assistant

Home Assistant onboarding details for the web UI's "Set up in Home Assistant"
panel:

```json
{
  "url": "http://homeassistant.local:8123",
  "default_url": "http://homeassistant.local:8123",
  "encryption_key": "<base64 key>"
}
```

`url` is the owner's Home Assistant address (default
`http://homeassistant.local:8123`); the UI links to its "add ESPHome
integration" page. `encryption_key` is the key to paste when Home Assistant
asks for it. It is returned only to an authenticated owner while the Home
Assistant integration is enabled and once the daemon has generated it;
otherwise it is empty.

#### PUT /api/v1/home-assistant

Sets the Home Assistant address. Requires `X-LibreEcho-CSRF`.

```json
{ "url": "http://homeassistant.local:8123" }
```

Only `http://` or `https://` addresses (optional port and path, at most 199
bytes, no spaces, quotes or markup characters) are accepted; anything else
returns HTTP 400 and leaves the saved address unchanged. Saving the address
does not restart the voice pipeline.

#### GET /api/v1/assistant

Returns assistant configuration, ChatGPT device-login state, pipeline
connectivity, local STT timing, and first-audio latency telemetry. The
returned configuration includes `clock_format`, the format used when the time
is spoken aloud, and `stop_without_wake` (see below). `stop_listening` is true
while a wake-free stop window is open; `stop_windows` and `stops_heard` count
the windows opened and the stops acted on since agentd started. The latency measurement is from the estimated end of speech to
the first PCM submitted to the announcement bus; the current target is 3000 ms.

#### GET /api/v1/live

Returns the runtime status of `libreecho-lived`, including whether GPT-Live is
armed, the WebSocket transport metrics, current session state, and bounded audio
counters. The nested `session.delegation_failures` counts local tool dispatch
failures; `session.delegation_delivery_failures` separately counts failed result
deliveries (saturating at UINT64_MAX). A delivery failure closes the transport
with `last_end: "transport_error"`, rather than reporting `speaking`. Cached
results survive transport close for same-conversation replay, but a new wake
starts a new delegation-id scope. The mode is runtime state and is not persisted
across daemon restarts.
If the daemon is not installed or running, the endpoint returns HTTP 503.

#### PUT /api/v1/live

Arms or disarms GPT-Live:

```json
{ "enabled": true }
```

Arming permits the local wake-word path to start a full-duplex ChatGPT
subscription conversation. Idle microphone audio is not transmitted; post-AEC
audio leaves the device only during an active conversation. The request requires
`X-LibreEcho-CSRF`. Disabling stops an active GPT-Live conversation.

#### GET /api/v1/assistant/history

> **Changed in 0.14.** This route now returns the canonical voice-turn history
> collection (`voice_history`), not the legacy latency shape. See
> "Feature-batch additions (0.14)" for `{id}`, `DELETE` and the preserved
> latency alias at `GET /api/v1/assistant/latency`.

Returns the canonical private voice-turn ring from `agentd`: at most `capacity`
(10) newest records with `history_generation`, `count`, `preview_chars` and
per-turn `id`, `timestamp`, `status`, `transcript_preview`, `response_preview`,
truncation flags, stored lengths, timings and a fixed `error` reason. Transcripts
and replies are RAM only. The JSON below is the **legacy latency shape**, still
served unchanged at `GET /api/v1/assistant/latency`:

```json
{
  "history_generation": 7,
  "turns": [
    {
      "at_ms": 1724457600123,
      "stt_audio_ms": 1200,
      "stt_processing_ms": 2800,
      "stt_total_ms": 4000,
      "first_text_ms": 2500,
      "first_announce_ms": 3000,
      "first_pcm_ms": 3100,
      "follow_up": false
    }
  ]
}
```

The ring retains up to 12 newest turns and is persisted by `agentd`, so records
are restored after that daemon restarts. `history_generation` is persisted on
the device and increments on every device-wide clear; clients must discard
cached rows when the generation changes, but may preserve them when an empty
response has the same generation. Clients should keep their last non-empty
cached result when a successful response contains no turns. `at_ms` is Unix
epoch milliseconds; latency fields are device-local durations. Other verbs
return 405.

#### POST /api/v1/assistant/history/clear

Clears the device-side history ring. This is a state-changing request and
requires `X-LibreEcho-CSRF`; the response is an empty success object. The
browser clears its cache only after this device operation succeeds.

#### PUT /api/v1/assistant

Updates the provider-neutral assistant configuration:

```json
{
  "enabled": true,
  "provider": "openai-codex",
  "model": "gpt-5.4",
  "clock_format": "12",
  "stop_without_wake": false,
  "prompt": "Reply in concise, natural spoken English without markdown."
}
```

The prompt is sent as the response provider's instruction text. Keep it
voice-safe: concise prose, no markdown, URLs, citations, emoji, or claims that
an external action succeeded without tool confirmation.

`clock_format` selects how the assistant says times aloud, for both providers:
`"12"` reads "1:57 PM" and `"24"` reads "13:57". The default is `"12"`; a
device that has never stored a choice receives it, while an explicit `"12"` or
`"24"` is kept. Any other value is rejected with HTTP 400 and the previous
configuration is left unchanged.

`stop_without_wake` (boolean, default `false`) lets a bare "stop" end a ringing
timer or alarm, or a reply that is playing, without the wake word first. Only
while one of those is sounding, agentd keeps short wake-free recognition windows
open on the on-device recogniser (sttd's Zipformer). A window's transcript is
never a turn: unless the whole utterance is one of the local stop phrases
("stop", "stop the timer", "quiet", "dismiss the alarm", ...) it is dropped
without being logged, kept or sent anywhere. A heard stop dismisses every
ringing timer and alarm and cancels the reply; music and pending timers are left
alone, as the wake-word stop does while something rings. It appears in the voice
history as a completed turn. With a Wyoming (`custom` pipeline) recogniser no
window is ever opened, because that would carry room audio to another machine;
in Home Assistant mode agentd is not running and the wake word is still needed.
The listening ring does not light for a stop window. A non-boolean value is
rejected with HTTP 400.

`home_location`, `latitude` and `longitude` place the device for weather and
local answers: the place name is what the assistant says back, the coordinates
are what the providers query. A field that is omitted keeps its stored value, and
a coordinate cannot be blanked through this endpoint at all — an empty or
malformed value is rejected with HTTP 400, so a place has to be replaced rather
than cleared.

`weather_provider` selects where that reading comes from:

| Value | Source |
|---|---|
| `"open-meteo"` | Open-Meteo best-match model (the default) |
| `"ukmo"` | UK Met Office UKMO models served through Open-Meteo — keyless, and the blend falls back to the global UKMO model outside the UK domain of the 2 km model |
| `"met-no"` | MET Norway, compact forecast |
| `"off"` | no weather lookup; the assistant declines weather questions |

Any other value is rejected with HTTP 400 and the previous configuration is
left unchanged. All four sources are keyless: no account, API key or
attribution-bearing credential is stored on the device.

#### POST /api/v1/assistant/auth/start

Starts ChatGPT subscription device login. The response contains a
`verification_url` and `user_code`; no account password or API key is entered
on LibreEcho.

#### POST /api/v1/assistant/auth/poll

Checks whether device login has completed. Respect the `auth_state` and
server-derived polling interval exposed by assistant status. Successful OAuth
credentials are written with mode `0600` below
`/data/libreecho/secrets/` and are excluded from configuration exports,
diagnostics, image builds, and logs.

#### POST /api/v1/assistant/logout

Deletes the persistent ChatGPT OAuth credentials from the device.

#### POST /api/v1/assistant/respond

Streams a text request through the configured provider and speaks response
segments as soon as a voice-safe boundary is available:

```json
{
  "text": "What is the weather likely to be like today?"
}
```

This endpoint is primarily a setup and diagnostics path. Normal operation is:
wake event, continuous post-AEC audio, local streaming STT, streamed response
text, warm local TTS, then `audiod` announcement playback.

#### POST /api/v1/audio/noise

Starts the built-in sleep-noise generator. `colour` is `white`, `pink` or
`brown`; `level` is 1-100; `minutes` is a sleep timer, 0 to play until stopped.
Synthesis is on-device, so it keeps playing with no network.

0.14 also accepts the additive `source` (`white|pink|brown|heartbeat`, supersedes
`colour`), `bed` (`none|pink|brown`), `tempo` (40..100) and `fade_seconds`
(0..600, must not exceed a positive `minutes` timer) fields; a duplicated,
malformed or out-of-range field is `400`. `GET /api/v1/audio` reports the same
fields under `noise`.

```json
{ "colour": "brown", "level": 40, "minutes": 30 }
```

The generator is reported by `GET /api/v1/audio` under `noise`, where
`remaining_seconds` is -1 when running untimed. A timed generator stops on its
own and the state clears without a further request.

#### DELETE /api/v1/audio/noise

Stops the generator.

#### POST /api/v1/audio/simulate

Renders `text` with the device's own text-to-speech and plays it into the
**microphone** path, so wake-word detection, speech-to-text and the assistant
process it exactly as though it had been spoken in the room. Intended for
testing; nothing is recorded and nothing leaves the device.

```json
{ "text": "Alexa, what time is it?" }
```

The audio is substituted for the microphones without interrupting the capture
stream, so no daemon is restarted and wake detection continues throughout. If
the capture mux is not present on the image, the request fails with 501 and the
microphones are unaffected.

### LED

#### GET /api/v1/led

Returns LED ring state. When `ledd` is absent, this remains a successful `200`
response with `data.available: false` and `data.unavailable: true`; mutating LED
requests retain their normal unavailable-adapter error behavior.

**Response:**
```json
{
  "ok": true,
  "data": {
    "colour": { "r": 72, "g": 216, "b": 118 },
    "brightness": 70,
    "visualizer_enabled": true,
    "listening_direction": false,
    "visualizer_active": false,
    "visualizer_owner": "",
    "visualizer_mood": "idle",
    "visualizer_levels": [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0],
    "pixels": [
      { "r": 50, "g": 151, "b": 83 }
    ],
    "boot_profile": { "r": 72, "g": 216, "b": 118, "brightness": 70 },
    "profiles": {
      "listening": "#48b9ff",
      "thinking": "#a873ef",
      "error": "#ef5050",
      "dnd": "#be2323"
    }
  },
  "error": null
}
```

`visualizer_enabled` is the persistent user preference. When false, incoming
music spectrum frames are ignored and the ring displays the underlying
pattern, animation or steady state. `pixels` contains 12 entries on the
physical IS31FL3236 ring. During an enabled audio-reactive frame these are the
brightness-scaled colours currently sent to the hardware.

`listening_direction` is the opt-in directional listening ring, persisted by
`ledd` and off by default. Off, the wake word and local listening show the red
pulse at the Listening theme brightness, and Home Assistant turns the Listening
theme pulse. On, they show the ring in the Listening theme colour with a
brighter segment pointing at `micd`'s selected talker beam (see
`docs/MICROPHONE_ARCHITECTURE.md`), and a solid ring when no direction is
confident.

#### PUT /api/v1/led

Update LED settings.

**Request:**
```json
{
  "r": 255,
  "g": 0,
  "b": 0,
  "brightness": 80,
  "visualizer_enabled": true,
  "listening_direction": false
}
```

Every field is optional. A `visualizer_enabled` or `listening_direction` that
is not a boolean is rejected with `400` and nothing is applied.

#### PUT /api/v1/led/profile

Save one named LED profile. The profile name must be `listening`, `thinking`,
`error`, or `dnd`; colour channels are 0–255 and brightness is optional from
0–100 (default 100).

**Request:**
```json
{
  "name": "listening",
  "r": 72,
  "g": 216,
  "b": 118,
  "brightness": 80
}
```

**Response:** The updated LED state using the standard success envelope. Invalid
names, colours, or brightness values return `400`; unavailable hardware returns
`501`. The request requires `X-LibreEcho-CSRF`.

#### POST /api/v1/led/test

Run LED test pattern.

**Response:**
```json
{
  "ok": true,
  "data": { "testing": true },
  "error": null
}
```

#### PUT /api/v1/led/night

Configures night mode, which caps the ring to a dim theme on a local-time
schedule. `start_minute` and `end_minute` are minutes past local midnight, so a
window may wrap midnight (for example 1320 to 420 is 22:00-07:00).

```json
{ "enabled": true, "start_minute": 1320, "end_minute": 420,
  "r": 255, "g": 40, "b": 0, "brightness": 10 }
```

The schedule is evaluated in **local** time, so the device timezone must be
correct or the window fires at the wrong hour. See
`PUT /api/v1/system/timezone`. Current state is reported by `GET /api/v1/led`
under `night`, including whether the cap is currently `active`.

#### GET /api/v1/dnd

Reports the do-not-disturb switch.

```json
{ "ok": true, "data": { "enabled": false }, "error": null }
```

#### PUT /api/v1/dnd

Turns do-not-disturb on or off. The choice is saved in the web configuration
(`do_not_disturb`) so it survives a reboot, and applied at once:

- **Sounds:** audiod drops chimes, press tones, wake chirps and action samples.
  The reply is still `ok` with `"suppressed": true` on the audio command. Timer
  alarms are sent as priority and still ring.
- **Home Assistant announcements:** esphomed acknowledges an announcement as
  finished without playing it while the switch is on.
- **Ring:** the ring shows the saved do-not-disturb theme as a steady pattern
  owned by `dnd`. Turning the switch off clears it.

Body: `{ "enabled": true }`. A non-boolean `enabled` is `400`. A failed apply
returns `503` and nothing is saved. The wake word and assistant replies are not
silenced by this switch.

```json
{ "enabled": true }
```

### Network

#### GET /api/v1/network

Returns Wi-Fi association state plus an independent gateway-liveness result. A
`connected` association is not considered healthy until the gateway probe has
succeeded.

**Response:**
```json
{
  "ok": true,
  "data": {
    "state": "connected",
    "connectivity": "healthy",
    "recovery_stage": "none",
    "gateway_reachable": true,
    "liveness_failures": 0,
    "ssid": "MyNetwork",
    "signal": 75,
    "rssi_dbm": -47,
    "ip": "192.0.2.10",
    "gateway": "192.0.2.1",
    "dns": "8.8.8.8, 8.8.4.4",
    "hostname": "libreecho",
    "wifi_mac": "",
    "wifi_mac_factory": "",
    "wifi_mac_configured": "",
    "bt_mac": "",
    "bt_mac_factory": "",
    "bt_mac_configured": "",
    "internet": true,
    "dhcp": true,
    "ssh": true,
    "ssh_available": true,
    "ssh_state": "ready",
    "api_lan": false,
    "api_lan_effective": false,
    "api_lan_forced": false
  },
  "error": null
}
```

`ssh` is the owner's SSH switch (saved in `web-config.json`; the Platform SSH
supervisor follows it within about 2 seconds). It is on by default; only a saved
`false` turns SSH off. `ssh_available` says whether this
image carries SSH at all, and `ssh_state` is the supervisor's non-secret
`account_state`: `ready`, `disabled`, `waiting-for-valid-webui-users`
(switched on but no valid web account yet; accounts named `root`, `.`, `..` or
`libreecho-ssh` keep SSH stopped and cannot be created), `stopped`, or
`unavailable`. SSH accounts are the web accounts, never root.

`connectivity` is one of `unknown`, `healthy`, `degraded`, `recovering`, or
`disconnected`. `gateway_reachable` is `null` until a probe can be completed.
While no default route exists, no probe can run: before this boot has observed
a healthy gateway the liveness result stays `unknown`, and once a healthy
probe has been observed a lost route counts as a failed liveness result.
After this boot has observed a healthy gateway, three consecutive failures arm
bounded recovery: wpa reassociation, then a one-second interface down/up cycle.
If the gateway is still unreachable after both grace periods, `networkd` tries
to atomically reserve `/data/libreecho/network-recovery-reboot.guard` before
submitting `/tmp/reboot.request` to the initramfs reboot supervisor. A successful
submission reports `recovery_stage: reboot-requested`. The persistent guard is
not cleared automatically: if recovery exhausts again after a later daemon or
device restart, `networkd` reports `recovery_stage: exhausted` and does not
request another recovery reboot until an operator has diagnosed the failure and
explicitly removes the guard. A failed or colliding request also reports
`exhausted`; liveness probes continue so a later healthy reply clears the
recovery state without reissuing the failed reboot request. An existing request
is accepted only when its exact content is `reboot`. Each recovery action is
attempted at most once per cycle. The daemon never accesses `/dev/wmtWifi`
directly, preserving the one-radio-transition-per-boot rule.

Liveness probes use a raw ICMP echo on the Wi-Fi interface.
`SO_BINDTODEVICE` is attempted to scope the probe to that interface, but the
MT8163 kernel reports `ENOPROTOOPT` for that option on raw ICMP sockets; that
specific failure is treated as advisory and probing continues. Reply matching
still validates the gateway source address, ICMP identifier, sequence number,
and both header checksums, so an unmatched reply cannot mark the gateway
healthy. Any other bind failure remains fatal and reports the probe as
unavailable.

#### PUT /api/v1/network

The `rest` entry in `GET /api/v1/integrations` mirrors `api_lan_effective`
(`enabled`) and `api_lan_forced` (`forced`). The default arguments in
`init/libreecho-web.init` include `--allow-insecure-lan`; a different launcher
or an explicit `ARGS` replacement may omit it. The override is not saved.
To check for a lost preference across a restart, compare `api_lan` itself
before and after, not the integration toggle. If only `forced` changes,
compare the launch options and configuration file selected on each boot.

`api_lan` is the persisted setting. `api_lan_effective` is the access state
that is actually in force. `api_lan_forced` is true when the daemon was
started with the development-only `--allow-insecure-lan` override, in which
case the effective access remains enabled even if the persisted setting is
false.

**Request:**
```json
{
  "hostname": "myecho",
  "ssh": false,
  "api_lan": true,
  "discoverable": true,
  "nearest_answers": false,
  "wifi_mac": "<six hexadecimal octets>",
  "bt_mac": "<six hexadecimal octets>"
}
```

`wifi_mac` and `bt_mac` are optional persistent overrides. Each must contain
six hexadecimal octets separated by colons or hyphens and must be a unicast
address; send an empty string to clear an override. The values are applied by
the web daemon during the next Linux boot: Wi-Fi uses the platform `ip` tool,
and Bluetooth uses the platform `btmgmt` public-address command. If a target
lacks the required helper or controller operation, startup records a bounded
warning while leaving the configured value visible for diagnosis.

The response fields `wifi_mac` and `bt_mac` report live interface values;
`*_factory` reports board identity values when available; and `*_configured`
reports persisted overrides. Empty strings mean that a value is unavailable or
unset.

`discoverable` (default `true`, persisted, also reported by `GET
/api/v1/network`) lets other LibreEcho devices list this one. While it is on
and the HTTP listener is reachable from the LAN (any bind other than
loopback), the web daemon holds a `_libreecho._tcp` lease on the
shared `libreecho-mdnsd` responder. The record's instance name is the
hostname; its TXT records are `version` (LibreEcho version), `room` (may be
empty) and `path=/`. Turning it off withdraws the record within a few seconds.
A hostname or room change is re-advertised within about five seconds.

`nearest_answers` (default `false`, persisted, also reported by `GET
/api/v1/network`, exported and imported with the configuration) makes only
the nearest device answer when several hear the wake word (#408). It works
only while this device is paired (see Device pairing below); turn it on on
every paired device that should take part. On each wake, `libreecho-waked`
broadcasts a signed claim (LESIG1 type `wake.claim`, UDP port 6054 on the
local network) with the wake word's level, waits 450 ms for the other
devices' claims, and passes the wake to the voice assistant only when no
claim is louder. A device that hears a claim from more than 150 ms before its
own wake treats that turn as taken and stays quiet. Claims that are not
signed with this house key, are replayed, or are more than 30 s off this
device's clock are ignored, so an unpaired device can never silence a paired
one. waked re-reads the switch and the key every two seconds. Its `status`
command reports `nearest_answers` with `enabled`, `paired`, `active`, `won`,
`yielded`, `heard` and `rejected`. A device whose own voice assistant is not
set up should be left off: it would still win a turn it cannot answer.

#### GET /api/v1/network/peers

Lists LibreEcho devices on the local network, with a link to each control
centre (#413). The daemon sends one DNS-SD browse for `_libreecho._tcp.local`
as an mDNS legacy-unicast query and collects answers for one second; repeated
requests within three seconds reuse the last answer. At most 16 devices are
returned; `truncated` is true when more answered. A device that answers
without an SRV record (port) is not listed. `self` marks this device's own
record: one that points at one of this device's IPv4 addresses and its HTTP
port (not a hostname match, since Avahi renames a clashing record). `advertising` is true while this device holds its own lease.

`paired` and `key_id` describe this device's house key (see Device pairing
below). Each device has a `trust` value. While this device is paired, every
other listed device is asked for a signed proof, all in parallel and at most
0.8 s in total:

| `trust` | Meaning |
|---|---|
| `off` | This device is not paired. Nothing is checked or sent. |
| `self` | This device. |
| `paired` | Answered with a valid proof signed with this house key. |
| `unpaired` | Answered, but has no house key, has another one, or runs a version without pairing. |
| `failed` | No answer, or a proof that did not verify (forged, replayed or relayed). |

GET only; other methods answer 405. 503 `io_error` means no socket could be
opened to search.

**Response:**
```json
{
  "ok": true,
  "data": {
    "discoverable": true,
    "advertising": true,
    "devices": [
      {
        "name": "kitchen-echo", "room": "Kitchen", "version": "0.14.6",
        "address": "192.0.2.20", "port": 8080,
        "url": "http://192.0.2.20:8080/", "self": false, "trust": "paired"
      }
    ],
    "truncated": false
  },
  "error": null
}
```

#### Device pairing and signed device-to-device traffic (#450)

Devices in one home share a 32-byte **house key**. The owner creates it on one
device and enters its pairing code on the others. A device without the key
signs nothing and trusts no device. This is off until the owner pairs a
device.

The key is stored in `peer.key` beside the configuration file (mode 0600,
temp file + fsync + rename, no backup copy). It is not part of the
configuration export or any GET answer. `key_id` is a fingerprint of the key
(the first 4 bytes of HMAC-SHA256(key, "LibreEcho key id v1"), in hex). It is
the same on every device paired with that key and does not reveal the key.

**GET /api/v1/network/pairing** returns `{"supported", "paired", "key_id"}`.

**POST /api/v1/network/pairing** (CSRF required):
- `{"action":"create"}` makes a new random key and returns it once as `code`
  (16 groups of 4 hex digits).
- `{"action":"join","code":"..."}` takes the code from another device. Any
  case is accepted, with `-` or spaces between digits.
- `{"action":"show"}` returns `code` again so another device can join.

A paired device answers 409 to `create` and `join` until it is unpaired.
Unknown fields and bad codes answer 400.

The pairing endpoints follow the API's normal authentication. On a device
with no web login and LAN API access on, anyone on the network can call
`show` and read the house key, and with it pose as any paired device. Set up
a login on every paired device.

The trust label belongs to the device's address and port (the one the list
opens), not to the advertised name: the device list still shows the name,
room and version from discovery.

**DELETE /api/v1/network/pairing** unpairs this device and removes the key.

**GET /api/v1/peer/proof?nonce=&lt;32 lowercase hex&gt;** is the one
device-to-device endpoint that needs no session. Another device asks with a
fresh nonce. The answer `data` holds `key_id`, `type` (`peer-proof`), `ts`,
the same `nonce`, `name`, `room`, `version`, `host` and `mac`. It is answered
only when `Host` is one of this device's IPv4 addresses and its plain HTTP
port. The asker checks that the signed `host` is the address it connected to,
so a machine that relays a real device's proof under its own address is
caught. The nonce makes every proof single use, so the clocks do not have to
agree. An unpaired device answers 409 `not_paired`. A bad nonce or a foreign
Host answers 400. Other methods are not exempt from authentication.

**Message authentication.** All device-to-device messages use one MAC (`src/peer_auth.h`):

```
mac_key = HMAC-SHA256(house_key, "LibreEcho peer mac v1")
mac     = HMAC-SHA256(mac_key, "LESIG1\n" type "\n" ts "\n" nonce "\n" body)
```

`type` is `[a-z0-9.-]{1,32}`, `ts` is decimal Unix seconds and `nonce` is 32
lowercase hex digits. A distinct `type` per message kind keeps a signature
for one kind from being accepted as another. For the proof, the body is
`name`, `room`, `version` and `host` joined by `\n`. These fields cannot hold
control characters. Channels that carry raw packets (arbitration, intercom
control and groups, when they arrive) use the sealed form
`LESIG1 <key_id> <type> <ts> <nonce> <mac>\n<body>`. The receiver checks the
key id, the MAC (constant time), the type and a time window, and keeps a
64-entry replay cache. That cache fails closed: when it is full of in-window
messages, anything as old as an evicted entry is refused.

#### Device groups and group control (#448)

An owner groups LibreEcho devices and sends one command to the whole group.
Groups are kept on the device that made them, in `peer-groups` beside the
configuration file (mode 0600, written atomically). A member is a device as
shown in the device list (#413): its IPv4 `address` and HTTP `port`, and a
display `name`. A device holds at most 8 groups of 8 members each.

**GET /api/v1/network/groups** returns `{"groups": [{"id", "name", "members": [{"address", "port", "name"}]}]}`.

**POST /api/v1/network/groups** (CSRF required) with `{"name"}` creates an empty
group (1 to 47 characters, no control characters) and returns the list.

**DELETE /api/v1/network/groups/{id}** removes a group and returns the list.

**POST /api/v1/network/groups/{id}/members** (CSRF required) with `{"address", "port", "name"}`
adds a device. A bad IPv4 address, a port outside 1 to 65535, an empty name, a
full group or a device already listed answers 400.

**POST /api/v1/network/groups/{id}/command** (CSRF required) with
`{"action": "mute" | "unmute" | "stop"}` sends the command to every member.
`mute` and `unmute` set the microphone mute. `stop` stops speech and radio
playback. A member on this device is applied directly. Every other member gets
a signed packet, `POST /api/v1/peer/command`, of type `group-command`, sealed
with the house key (#450). The answer holds one `result` per member:

| `result` | Meaning |
|---|---|
| `applied` | The member verified the packet and applied the command. |
| `unpaired` | The member has no house key, another key, or runs older firmware. |
| `failed` | The member answered, but not with a successful result. |
| `unreachable` | No answer inside the fan-out budget (about 2 seconds for the whole group). |

The owner must be paired (409 `not_paired` otherwise). The answer holds
`{"group", "action", "members": [...], "applied", "total"}`.

**POST /api/v1/peer/command** is device-to-device and needs no session or CSRF
token, like the proof endpoint; the signed packet is its credential. The body is the sealed packet
`LESIG1 <key_id> group-command <ts> <nonce> <mac>` newline and then the action
name. A packet that does not verify, falls outside a 300 second window or was
already accepted answers 401 `not_verified`. A device without a key answers
409 `not_paired`. Other methods are not exempt from authentication. The clocks
must agree within the window; a device whose clock is far off reports
`unreachable` or `unpaired`, never a silent success.

#### Copy settings between devices (#449)

An owner copies the settings of one device to another paired device in one
step. The device the owner is on is the source; the target is a device from
the device list. Only these groups can be chosen, and only these keys are sent
or applied:

| Group | Keys |
|---|---|
| `voice` | `wake_word`, `wake_sensitivity`, `stt_max_utterance_ms`, `stt_end_silence_ms`, `stt_vad_floor_rms` |
| `audio` | `volume`, `microphone_gain`, `eq_preset`, `eq_bass`, `eq_low_mid`, `eq_high_mid`, `eq_treble`, `boost_db` |
| `ha` | `home_assistant_url` (sent only when this device has one set) |
| `led` | `led_brightness`, `led_visualizer_enabled`, `button_action_brightness`, `button_mute_brightness` |

Never copied: identity and network (hostname, MAC addresses, Wi-Fi, room,
timezone), SSH and API exposure, privacy, feature switches, buttons, appearance,
accounts, passwords, tokens and the ESPHome key. Each device keeps its own.

**POST /api/v1/network/settings/copy** (CSRF required) with
`{"address", "port", "voice", "audio", "ha", "led"}`. The group flags are
optional booleans; at least one must be `true`. The address must be IPv4 and not
this device. This device must be paired (409 otherwise), and a group with
nothing to send answers 409. The answer holds `{"result", "groups", "address", "port"}`
with `result` one of:

| `result` | Meaning |
|---|---|
| `applied` | The target verified the packet and applied every listed key. |
| `unpaired` | The target has no house key, another key, or runs older firmware. |
| `failed` | The target answered, but not with a successful result. |
| `unreachable` | No answer inside about 3 seconds. |

**POST /api/v1/peer/settings** is device-to-device and needs no session or CSRF
token; the signed packet is its credential. The body is the sealed packet
`LESIG1 <key_id> settings-copy <ts> <nonce> <mac>`, newline, then a flat JSON
object of setting values (for example `{"volume":33,"led_brightness":35}`).
The target checks the packet (house key, 300 second window, replay cache) and
then every listed key. A key outside the table above is ignored; a listed key
with a wrong type or a value out of range refuses the whole packet with 400, and
nothing is changed. A packet that does not verify answers 401 `not_verified`, and
a device without a key answers 409 `not_paired`.

**POST /api/v1/network/broadcast** (CSRF required) speaks a short text on every
paired device (#412, first slice). The body is `{"text"}`, 1 to 240 UTF-8 bytes
with no control characters. With `{"text", "address", "port"}` the text goes to
that one device only. Without an address the device searches the LAN, checks
which devices are paired (the device list's check, not cached), and sends to each
paired device other than itself; this device speaks the text too. The answer holds
`{"this_device", "devices", "sent", "applied", "skipped", "truncated"}`.
`this_device` is `applied`, `not_supported`, `failed`, or `not_included` for a
single-device send. Each entry of `devices` is `{"name", "address", "port", "result"}`
(a single-device send lists its one target without a name) with `result` one of:

| `result` | Meaning |
|---|---|
| `applied` | The target verified the packet and spoke the text. |
| `not_supported` | The target verified the packet but has no speaker. |
| `unpaired` | The target has no house key, another key, or runs older firmware. |
| `failed` | The target answered, but not with a successful result. |
| `unreachable` | No answer inside the fan-out budget (about 3 seconds). |

Devices of another house and devices that are off are counted in `skipped` or
reported as `unreachable`. The packet is signed with the house key but not
encrypted: the text is spoken aloud on each receiving device, so do not put
secrets in it. Do-not-disturb, two-way calls, Drop In and voice-started calls
are not part of this slice.

**POST /api/v1/peer/announce** is device-to-device and needs no session or CSRF
token; the signed packet is its credential. The body is the sealed packet
`LESIG1 <key_id> announcement <ts> <nonce> <mac>`, newline, then the text. The
target checks the packet (house key, 300 second window, replay cache) and the
text (1 to 240 bytes, no control characters). A packet that does not verify
answers 401 `not_verified`; a device without a key answers 409 `not_paired`; a
bad text answers 400; a verified announcement answers 200 `{"spoken": true}`
or, on a device with no speaker, 501 `not_supported`.

Grouping is a first slice. Devices can be grouped and commanded from the
device API. Ring and volume commands, the Web UI for groups, and Home Assistant
entities for each group are not in this release.

#### GET /api/v1/network/wifi/scan

Scan for WiFi networks. Results are ordered with 5 GHz networks first, then by
signal strength (strongest first), with SSID as a stable tie-breaker. The
response is bounded to the first 12 distinct results for the fixed adapter
message size. Every result retains frequency_mhz, channel, band, rssi_dbm, and
advertised security capabilities. WPA3/SAE advertisements remain visible.

While the recovery access point owns the single radio its net-up helper has
stopped wpa_supplicant, so this route serves the scan through the kernel's
AP-forced scan (the `NL80211_SCAN_FLAG_AP` request `iw dev <iface> scan
ap-force` makes) instead of the supplicant. The setup and recovery portals'
automatic and manual **Scan again** actions therefore keep working in the exact
flow that offers them.

`security` is `open`, `wpa2`, `wpa3-transition` (WPA2-PSK and WPA3-SAE),
`wpa3-only`, or `wpa`. `wpa2_attempt` is true only when the advertisement
includes a WPA2/PSK path that the shipped client can explicitly try. A
`wpa3-only` network remains visible but does not receive a WPA2 button.

**Response:**
```json
{
  "ok": true,
  "data": {
    "networks": [
      {
        "ssid": "MyNetwork", "security": "wpa3-transition",
        "capabilities": "WPA2-PSK, WPA3-SAE", "signal": 75,
        "rssi_dbm": -54, "frequency_mhz": 5180, "channel": 36,
        "band": "5 GHz", "wpa2_attempt": true
      },
      {
        "ssid": "WPA3Only", "security": "wpa3-only",
        "capabilities": "WPA3-SAE", "signal": 45,
        "rssi_dbm": -68, "frequency_mhz": 2412, "channel": 1,
        "band": "2.4 GHz", "wpa2_attempt": false
      }
    ]
  },
  "error": null
}
```

#### POST /api/v1/network/wifi/connect

Connect to a WiFi network. The `security` field accepts exactly `open` or `wpa2`;
if omitted, it defaults to `wpa2` for backward compatibility. For a scan result
with `wpa2_attempt: true`, the UI's explicit **Try WPA2** action submits
`security: "wpa2"`. This is a bounded compatibility attempt only: the client
does not claim WPA3/SAE support, and the response/error reports the actual
association result.
Malformed or unsupported security values are rejected with HTTP 400 before any
adapter request is made.

**Request:**
```json
{
  "ssid": "MyNetwork",
  "password": "secret123",
  "security": "wpa2"
}
```

For an open network, use `"security": "open"` and omit `password`. The endpoint
never silently converts an invalid security value to an open or WPA2 network.

**Response:**
```json
{
  "ok": true,
  "data": { "state": "connecting" },
  "error": null
}
```

Invalid security values return the standard error envelope with HTTP 400.

#### POST /api/v1/network/wifi/disconnect

Disconnect from WiFi.

**Response:**
```json
{
  "ok": true,
  "data": { "state": "disconnected" },
  "error": null
}
```

### System Control

#### GET /api/v1/system

Returns system information, NTP synchronization, PMIC RTC persistence, and OTA
state. The hardware clock is maintained in UTC.

**Response:**
```json
{
  "ok": true,
  "data": {
    "update_channel": "stable",
    "ota": {
      "supported": false,
      "design": "A/B",
      "current_slot": "A",
      "inactive_slot": "B",
      "state": "idle",
      "progress": 0,
      "rollback_available": false
    },
    "timezone": "UTC",
    "timezone_name": "",
    "timezone_source": "manual",
    "boot_estimate_seconds": null,
    "ntp": true,
    "ntp_state": "synchronized",
    "ntp_servers": "time.cloudflare.com,time.nist.gov,ntp1.npl.co.uk,ntp2.npl.co.uk",
    "last_sync_epoch": 1784927059,
    "clock_valid": true,
    "clock_source": "ntp",
    "rtc_available": true,
    "rtc_persisted": true
  },
  "error": null
}
```

The legacy `boot_estimate_seconds` field is always `null`: no end-to-end
restart measurement is available. Daemon-start uptime is not a restart duration.
The browser ignores old numeric estimates (including those from older builds)
and shows indeterminate reconnect progress until the device answers again.
No restart duration is persisted or inferred from daemon-only restarts.

#### GET /api/v1/system/boot

Reports the boot-control record `libreecho-init` writes to userdata on every
boot. The preloader refuses a slot whose retry count reaches zero while its
success flag is `0`, and only `libreecho-bootctl confirm` clears that countdown,
so this record is the evidence that explains a device which stopped booting.

`available` is `false` when no record exists on the image; nothing is inferred.
`state` is `booting`, `pending`, `confirmed`, `failed`, `restarting` or
`skipped` (`unknown` if the record is malformed), and `confirmed` mirrors
`state == "confirmed"`. `last_check` names the check that last failed, or
`services-degraded` when the boot/recovery plane passed while the complete
application service graph did not — `strict_graph` records that observation, and
`mode` distinguishes a `first-boot` confirmation from an `ota` one.
`running_slot_tries` is the remaining number of attempts the bootloader will
grant the running slot, and `history` carries one bounded line per boot with the
previous boot's verdict.

**Response:**
```json
{
  "ok": true,
  "data": {
    "available": true,
    "state": "failed",
    "mode": "first-boot",
    "confirmed": false,
    "running_slot": "a",
    "selected_slot": "a",
    "pending_slot": "-",
    "boot_count": 4,
    "attempt": 6,
    "passed": 1,
    "last_check": "services-degraded",
    "strict_graph": false,
    "running_slot_tries": 0,
    "running_slot_success": 0,
    "slot_a": { "priority": 15, "tries": 0, "success": 0 },
    "slot_b": { "priority": 14, "tries": 7, "success": 0 },
    "history": [
      "epoch=1700000000 boot=4 mode=first-boot running=a selected=a pending=- a=15/0/0 b=14/7/0 prev=failed:services-degraded prev_slot=a"
    ]
  },
  "error": null
}
```

#### POST /api/v1/system/reboot

Reboot device. Requires `X-LibreEcho-Confirm: confirm-device-action`.

**Response:**
```json
{
  "ok": true,
  "data": { "accepted": true },
  "error": null
}
```

#### POST /api/v1/system/reboot-bootloader

Restarts the device into the bootloader's installer (fastboot). Requires
`X-LibreEcho-Confirm: confirm-device-action`. The daemon only writes the one-shot
request file `/tmp/reboot.request` containing `fastboot` (the path can be
overridden for tests with `LIBREECHO_REBOOT_REQUEST`); the init supervisor reads
it, writes the bootloader command and performs the reboot. Returns HTTP 503 if
the request file cannot be written and HTTP 501 when the daemon is not running as
root or the backend has no such action. The bootloader clears its one-shot
command on entry, so `fastboot reboot` (or a power cycle) returns to LibreEcho
without reinstalling. The supervisor refuses the request, without rebooting,
unless the Kaeru boot chain is proven present.

**Response:**
```json
{
  "ok": true,
  "data": { "accepted": true },
  "error": null
}
```

#### POST /api/v1/system/shutdown

Shutdown device. Requires confirmation.

#### POST /api/v1/system/factory-reset

Permanently removes every file and nested directory below the product image's
`/data/libreecho/config` and `/data/libreecho/secrets` directories, including
device-local accounts, setup completion, Wi-Fi profiles/PSKs, assistant
credentials, timers, and all mutable user configuration. The daemons that own
that state are stopped first and confirmed stopped -- including the service
supervisor, which would otherwise restart a deliberately stopped daemon or
finish a recovery it had already started, and waked, which opens its microphone
dump output inside the reset scope once its startup work is done rather than
reading it from the persistent configuration -- and any that could not be
stopped aborts the reset before anything is removed. The reset then synchronizes
both persistent directories and reboots. Installed feature payloads, OTA
artifacts, and release identity outside those directories are preserved.
The operation requires `X-LibreEcho-Confirm: confirm-device-action`; missing
directories are accepted, while any unexpected deletion or durability failure
aborts the reboot, restores the stopped daemons, and returns HTTP 503. A
restored microphone and wake-word pair is restarted as a unit, microphone
service first, so the restarted consumer attaches to a stream it can use.
Unprivileged Linux deployments and backends without destructive-action support
return HTTP 501.

#### GET /api/v1/system/update

Reports signed A/B update state: installed and latest verified versions, the
source and channel, check timestamps and errors, pending activation, slots,
rollback state, the identity of the candidate the last completed check
resolved, and whether the installed helper supports unsigned manual uploads.

```json
{
  "ok": true,
  "data": {
    "supported": true,
    "current_slot": "b",
    "inactive_slot": "a",
    "state": "idle",
    "progress": 0,
    "pending_reboot": false,
    "pending_version": "",
    "installed_version": "LibreEcho OS 0.13.9",
    "latest_version": "0.14.0",
    "resolved_release_tag": "radar-puffin-build-0123456-0123456789abcdef-fedcba9876543210",
    "ota_sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
    "channel": "dev",
    "source": "github-releases",
    "source_reachable": "true",
    "check_status": "update-available",
    "check_error": "",
    "last_check_epoch": 1789000000,
    "last_success_epoch": 1789000000,
    "automatic_updates": false,
    "rollback_available": false,
    "rollback_version": "",
    "allow_unsigned": false,
    "max_upload_bytes": 33554432,
    "max_upload_ceiling_bytes": 33554432
  },
  "error": null
}
```

`resolved_release_tag` and `ota_sha256` are additive to the check record written
by the update helper. They name the candidate the last completed check
resolved, so an available development build can be identified exactly rather
than by a version string that successive builds share:

- `resolved_release_tag` is the immutable GitHub release tag the pointer
  resolved to, matching
  `radar-puffin-(build|nightly)-<7 hex>-<16 hex>-<16 hex>`.
- `ota_sha256` is the lower-case SHA-256 the device verifies the OTA download
  against: exactly 64 hexadecimal digits.

Both are empty strings when the check resolved no immutable candidate: a
`stable` candidate (which has no immutable tag of its own), a failed check, a
superseded in-flight status, a device that has not checked yet, or an update
helper older than these keys. The UI must render the version-only result in
that case rather than inventing or remembering an identity, and a client must
treat an absent key, an empty value, and a value that does not match the
grammar above as equally unknown. A malformed or oversized value is never
truncated into a plausible-looking tag or digest; it is reported as empty.

Every field of this response is read from one snapshot of the device's check
record, so a check that lands while the response is assembled cannot describe
two different checks at once: a client never sees an `up-to-date` status beside
the next check's release tag.

#### PUT /api/v1/system/update/channel

Select the signed GitHub Releases channel. Changing the channel clears the
previous check result; run the update check again before installing.

```json
{"channel":"stable"}
```

`channel` must be `stable` or `dev`.

#### POST /api/v1/system/update/upload

Upload a manually selected OTA tar to the inactive slot. The upload is
signature-verified by default and requires `X-LibreEcho-CSRF`.

`GET /api/v1/system/update` reports two sizes for this endpoint:

| Field | Meaning |
| --- | --- |
| `max_upload_ceiling_bytes` | The fixed ceiling, 33554432 (32 MiB). A body larger than this is always refused. |
| `max_upload_bytes` | What this device will actually accept: the ceiling, capped by the free space on the filesystem the package is staged to, less a margin for the installer. Never greater than the ceiling. |

Read `max_upload_bytes` and show it before a file is chosen. The package is
streamed to a file under `/data/libreecho/update/incoming/` before the installer
is handed it, so a device with less free space there than the ceiling cannot
take a package of that size no matter what the ceiling says. Both limits are
checked before the body is read: a body over the ceiling answers `413` with
`reason: update_size` and the generic message, and a body under the ceiling but
over what the device can stage answers `413` naming the device's own limit.
Sending it anyway costs the whole upload before it fails.

The two differing means free space is the binding limit rather than the ceiling,
which is worth telling the user apart — one says the package is too big, the
other says the device needs clearing out.

The device does not report the size of the image already installed in a slot, so
a client can only show the size of the file it is about to send.

`GET /api/v1/system/update` reports `allow_unsigned: true` only when the
installed update helper supports unsigned manual installation. When that flag
is true, clients may send `X-LibreEcho-Allow-Unsigned: 1` for this upload only.
That bypasses signature verification for the selected package; fetched and
automatic updates never honor the header. The UI explicitly warns about this
trust decision before uploading.

#### GET /api/v1/system/ntp

Returns the time servers (#369). `servers` is the saved override as a
comma-separated list, or `""` when the image defaults apply; `custom` says
which. `defaults` lists the image's public servers and `active` the peers the
time daemon is using now (from `/run/libreecho/time.status`).

```json
{ "servers": "192.168.1.1,ntp.lan", "custom": true,
  "defaults": "time.cloudflare.com,time.nist.gov,ntp1.npl.co.uk,ntp2.npl.co.uk",
  "active": "192.168.1.1,ntp.lan" }
```

#### PUT /api/v1/system/ntp

Sets up to four time servers, separated by commas or spaces, as host names or
IPv4/IPv6 addresses. Each is 1–253 characters of letters, digits and `.-_:`,
the same rules `libreecho-timed` applies. They are written atomically as
`server <peer>` lines to `/data/libreecho/config/ntp.conf` (beside
`web-config.json`, mode 0600), the persistent override described in
`docs/TIMEKEEPING.md`. An empty string removes the override so the image
defaults apply again.

```json
{ "servers": "192.168.1.1, ntp.lan" }
```

The time daemon reads its peers only at start, so on a device it is restarted
and the response (the GET body) reports `"applies": "now"`;
`"next-start"` means the file was saved but no restart was possible (the mock
backend). A fifth server, any other character, or a non-string is rejected with
400 and the saved file is left untouched; 503 means the file could not be
written or the time daemon could not be restarted.

#### GET /api/v1/system/timezone

Returns the configured timezone, the IANA name it was picked as, and who sets it:

```json
{ "timezone": "GMT0BST,M3.5.0/1,M10.5.0", "name": "Europe/London", "source": "manual" }
```

`name` is `""` when unknown (an older client, or a zone Home Assistant sent).
`source` is `manual` or `home_assistant`.

#### PUT /api/v1/system/timezone

Sets the timezone as a POSIX TZ string, for example `CST6CDT,M3.2.0,M11.1.0`.
There is no zoneinfo database on the device, so Olson names such as
`America/Chicago` are **not** accepted as `timezone` (400; libc would read the
name as a zone with no offset and silently run on UTC); the web UI maps them
with its own table (`web/js/timezones.js`, generated from tzdata by
`tools/generate-timezones.py`). `name` optionally records the IANA name so the
picker can show it again; it is cleared when omitted.

```json
{ "timezone": "CST6CDT,M3.2.0,M11.1.0", "name": "America/Chicago", "source": "manual" }
```

Angle-bracket names, as tzdata and Home Assistant write zones without a letter
abbreviation (`<+04>-4`), are stored with letters instead (`LST-4`, and `LDT`
for a second name): the offsets and rules are unchanged, only the abbreviation
`%Z` prints differs, and the initramfs only exports plain characters as `TZ`.

`"source": "home_assistant"` makes esphomed take the zone Home Assistant
reports over the ESPHome connection (GetTimeResponse, sent for HA's configured
zone) and store it as `timezone`, with `name` cleared. `timezone` is optional
then: the current zone stays in use until HA reports one. While HA is the
source, the zone in `web-config.json` is authoritative and is never
overwritten by the web daemon's copy.

The daemons that render local time or schedule by it (LED night mode, the
assistant's clock, the live-session time tool, and `timerd`) follow the stored
zone within about ten seconds, so the response reports `"applies": "now"`.
When `timerd` sees a new zone it moves every pending alarm and reminder to the
same local time of day in the new zone (a 09:00 alarm stays a 09:00 alarm);
countdown timers, a ringing alarm and a snoozed alarm are not moved. Every
other daemon gets the zone as `TZ` at the next boot. Anything that is not a plausible TZ string, name or source is
rejected with 400 rather than written.

#### GET /api/v1/system/features

Reports the optional feature switches. They are off by default.

**Response:**
```json
{
  "ok": true,
  "data": {
    "simulation": false,
    "usb_host": false,
    "usb_role": "device",
    "usb_role_supported": true,
    "https": false,
    "https_active": false,
    "https_port": 8443,
    "https_expires": "<certificate not-after date; empty until a certificate exists>",
    "https_fingerprint": "<SHA-256 fingerprint; empty until a certificate exists>",
    "acoustic_events": false,
    "acoustic_events_available": false
  },
  "error": null
}
```

`usb_host` reports whether the OTG port is currently in host mode, `usb_role` is
the raw role read back from the kernel (`device`, `host` or `none`), and
`usb_role_supported` is `false` on hardware or images with no switchable role.

`https` is the persisted preference for serving HTTPS after the next restart;
`https_active` reports whether the HTTPS listener is active now, while
`https_port`, `https_expires` and `https_fingerprint` describe the active
certificate (or are zero/empty when HTTPS is inactive).

`acoustic_events` is a persisted preference reserved for future acoustic-event
detection. Detection is not implemented, so `acoustic_events_available` is
always `false`; clients must gate any acoustic-event UI or claims on that field
rather than on the preference alone.

`simulation` gates `POST /api/v1/audio/simulate`, which plays rendered speech
into the microphone path so wake-word detection, speech-to-text and the
assistant can be exercised without speaking in the room. It is a testing
capability rather than something a live device should offer, so while it is off
the endpoint answers `403` and the web interface hides its Simulation page.

`https` is the persisted HTTPS switch; `https_active` reports whether the TLS listener is serving on this boot, and `https_port`, `https_expires` and `https_fingerprint` describe the listener and the self-signed certificate the device generates and keeps beside its configuration.

#### PUT /api/v1/system/features

Switches one or more feature settings on or off. The persisted settings are
saved with the rest of the configuration, and the response is the new feature
state. Send any supported boolean field; `simulation` is not required when
updating only `acoustic_events` (or `https`).

```json
{ "acoustic_events": true }
```

`simulation`, `https` and `acoustic_events` must each be booleans when present;
anything else is rejected with `400`, including a mixed update where one field
is valid and another is not. `acoustic_events` only stores a preference for the
future detector: because detection is not implemented,
`acoustic_events_available` remains `false` and clients must not present the
preference as active detection.

```json
{ "simulation": true, "acoustic_events": false }
```

`simulation` gates `POST /api/v1/audio/simulate`, which plays rendered speech
into the microphone path so wake-word detection, speech-to-text and the
assistant can be exercised without speaking in the room. It is a testing
capability rather than something a live device should offer, so while it is off
the endpoint answers `403` and the web interface hides its Simulation page.

`https` stores whether the HTTPS listener should be enabled after the next
restart; it does not take effect until then.

`usb_host` moves the OTG port between host mode, where an attached USB drive is
enumerated, and device mode, where the port serves ADB:

```json
{ "usb_host": true }
```

The port cannot do both at once. Unlike `simulation` this is **not persisted**:
`libreecho-init` pins the role back to device on every boot, so a stored setting
can never leave the ADB gadget — this device's only recovery path — switched
off. It is applied immediately and answers `501` when the running kernel exposes
no switchable USB role.

The switch is written to the kernel's `usb_role` class, not to the MUSB `mode`
attribute. Writing `mode` blocks until a USB session that cannot occur while the
port is powered by a host, and takes the ADB gadget down with it; the role
switch is register writes only and returns immediately.

`https` enables or disables the HTTPS listener:

```json
{ "https": true }
```

The listener binds at startup, so the change is stored and applies after a restart; disabling it also removes the persisted sessions.

### HTTPS certificate and private CA

Both routes need the CSRF header on writes. Each returns the usual envelope; a
failed write changes nothing on disk. On builds without TLS (`tls_available`
false) every write answers 501.

**`GET /api/v1/https/certificate`** returns `tls_available`, `custom` (an owner
certificate is installed), `https_expires` and `https_fingerprint` for the
certificate in use. The private key is never returned.

**`PUT /api/v1/https/certificate`** takes `{"certificate_pem": "...", "private_key_pem": "..."}`.
The certificate must parse, the key must be unencrypted and match it, and the
certificate must not have expired; otherwise the answer is 400. A valid pair
replaces the self-signed certificate in the configuration directory. New TLS
connections use it immediately, and boot keeps it rather than regenerating a
self-signed pair while the custom marker exists.

**`DELETE /api/v1/https/certificate`** removes the owner certificate and generates a
new self-signed pair.

**`GET /api/v1/https/private-ca`** returns `configured`.

**`PUT /api/v1/https/private-ca`** takes `{"ca_pem": "..."}` with one or more CA
certificates (basic constraints CA:TRUE). The system roots and the CA are written
to `trust-bundle.pem` in the configuration directory, so the CA is added to the
roots and never replaces them. Verification stays on. News refresh reads the bundle
right away; the LLM agent, live voice and Home Assistant services (`agentd`,
`lived`, `esphomed`) read it when they next start.

**`DELETE /api/v1/https/private-ca`** removes the CA and the bundle built from it.

The web UI does not yet have a certificate page; these routes are the supported
path for now. Radio streams and OTA downloads are outside this change (see the
release notes).

### Configuration

#### GET /api/v1/config

Returns API configuration.

**Response:**
```json
{
  "ok": true,
  "data": {
    "api_version": 1,
    "os_version": "LibreEcho OS 0.14.0",
    "csrf_token": "<64-character per-boot token>",
    "authentication": "development-disabled",
    "bind_policy": "lan-development",
    "max_request_body": 16384,
    "ui_theme": "classic",
    "color_mode": ""
  },
  "error": null
}
```

`ui_theme` (`classic` or `setup`) and `color_mode` (`dark`, `light`, or `""`
when not chosen on the device) are the saved appearance, public so that pages
can apply it before sign-in. They are cosmetic and carry nothing sensitive.

#### GET /api/v1/ui/preferences
#### PUT /api/v1/ui/preferences

Read or set the appearance (#188): `{"ui_theme":"classic"|"setup","color_mode":"dark"|"light"|""}`.
`color_mode` is `""` until the owner picks one; a PUT with `"color_mode":""`
clears the device choice again, so a client can save back the body GET returned.
A PUT may send either field or both; any other member, a duplicate, an unknown
value or an empty object is `400`, and nothing is changed. The values are saved
in `web-config.json` and carried by configuration export/import. `setup` applies
the setup wizard's palette to the control centre in dark mode; light mode keeps
the classic light theme. Until the owner picks a `color_mode`, each browser keeps
its own light/dark choice; the header ☼ button saves one.

**Response:** `{"ui_theme":"setup","color_mode":"dark"}`.

#### GET /api/v1/radio
#### PUT /api/v1/radio

Read or set the EFR32 802.15.4 personality: `thread` or `none`. This endpoint
is compiled only into an image whose target carries the radio API; every other
image answers `404`. A PUT takes `{"radio":"thread"|"none"}`; any other value
is `400` and nothing changes. Switching the stock Zigbee firmware is not
implemented, so `zigbee` is rejected rather than stored as if it were applied.
A `zigbee` value left in `web-config.json` by an older build loads as `none`
and is never reported active. The value is saved in `web-config.json` and
carried by configuration export/import; the thread service applies it at its
next start, not on the PUT itself.

**Response:** `{"radio":"thread"}`.

#### GET /api/v1/config/export

Export the confirmed-safe configuration as JSON. The export remains useful on
Linux when an optional hardware adapter is absent: `partial` is `true` and
the omitted field names are listed in `unsupported`. Passwords, Wi-Fi PSKs,
authentication material, logs and media metadata are never included.

**Response:** The configuration object is returned in the normal API envelope.
The mock backend normally returns `partial: false` and `unsupported: []`.
`hostname_persisted: true` distinguishes a user/config-selected hostname from
the IDME-derived first-boot default. When audio is available the export also
holds the owner equaliser and speaker boost as `eq_preset`, `eq_bass`,
`eq_low_mid`, `eq_high_mid`, `eq_treble` (dB, steps of 0.5) and `boost_db`;
import accepts them optionally with the rules of `PUT /api/v1/audio`.

#### POST /api/v1/config/import

Import configuration from JSON.

The import runs on any backend. The `integrations` field carries bit 0 for
Home Assistant and bits 8, 16, 32 and 64 for Bluetooth, AirPlay, Spotify and
Sendspin. Each of those handlers starts its service as well as setting the bit,
so a real backend does not apply those bits on import and keeps its current
values; a restore therefore cannot report an integration whose service it never
started. The mock backend applies the file because it simulates those services.

**Request:** Raw config JSON (same format as export).

**Response:**
```json
{
  "ok": true,
  "data": { "restored": true, "schema_version": 1 },
  "error": null
}
```

### Logs & Diagnostics

#### GET /api/v1/logs

Returns recent log entries.

**Response:**
```json
{
  "ok": true,
  "data": {
    "entries": [
      {
        "timestamp": 1721476800,
        "boot_seconds": 42,
        "level": "info",
        "message": "LibreEcho web daemon started"
      }
    ],
    "bounded": true,
    "capacity": 128
  },
  "error": null
}
```

#### GET /api/v1/logs/stream

Returns SSE-formatted log stream (one-shot). Each entry includes
`boot_seconds` when produced by the current logging protocol; this monotonic
value remains useful when the device wall clock is not synchronised.

#### GET /api/v1/diagnostics

Returns diagnostic information. The `wake word` check requires recent capture
and inference progress, not just a reachable process, loaded model, or positive
voice activity detection. It reports `degraded` for missing/stale evidence,
`disabled` when wake is intentionally disabled, and `muted` when microphone
privacy is enabled. Healthy mock fixtures report `development`, never hardware
acceptance.

**Response:**
```json
{
  "ok": true,
  "data": {
    "checks": [
      { "name": "configuration", "status": "ok" },
      { "name": "backend", "status": "ok" },
      { "name": "hardware adapters", "status": "development" }
    ]
  },
  "error": null
}
```

#### GET /api/v1/storage/usb

Lists a USB drive attached to the OTG port.

**Response:**
```json
{
  "ok": true,
  "data": {
    "present": true,
    "device": "sda",
    "partition": "sda1",
    "size_bytes": 124006694912,
    "filesystem": "exfat",
    "mounted": true,
    "path": "/run/libreecho/usb",
    "entries": [{ "name": "Music", "directory": true, "size_bytes": 0 }],
    "entry_count": 1
  },
  "error": null
}
```

The port must be in host mode first — `PUT /api/v1/system/features {"usb_host":
true}`. In device mode the kernel enumerates no disk and this answers
`present: false`, which is the same answer as no drive being plugged in.

The mount is read-only (`MS_RDONLY|MS_NOSUID|MS_NODEV`) and nothing in this
endpoint writes to the drive. Bounded like the rest of the API: the first disk,
its first partition, and at most 64 top-level entries. Invalid paths return
`400`; methods other than `GET` return `405`.

#### POST /api/v1/storage/usb/play

Starts an MP3 file from the attached USB drive through `radiod`. The request
body must contain a path relative to the drive root:

```json
{ "path": "Music/track.mp3" }
```

The path is limited to 255 bytes and is rejected if any path component is `.`
or `..`, contains a backslash, or starts with a slash. Ordinary names such as
`a..b.mp3` are allowed. The file must exist, be a regular file, and have
an `.mp3` extension. Other formats return `415` because this image has no AAC
decoder. The response is an ordinary success envelope; the shared radio stop
operation (`POST /api/v1/integrations/radio/stop`) also stops USB playback.
Methods other than `POST` return `405`.

#### GET /api/v1/diagnostics/kernel

Returns the tail of the kernel ring buffer, most recent last, bounded to the
last 80 records and drained non-blocking from `/dev/kmsg`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "lines": ["usb 1-1: new high-speed USB device number 2 using musb-hdrc"],
    "count": 1
  },
  "error": null
}
```

This exists because switching the USB port to host mode removes the ADB gadget,
which is the only root shell this image offers (SSH, when included, signs in as
non-root web accounts). The kernel
log therefore becomes unreadable over USB at precisely the moment it matters,
such as when checking whether an attached drive enumerated. Reading it over the
network closes that gap.

#### GET /api/v1/diagnostics/kernel.log

Streams the complete output of `dmesg` as an attachment. The response is
`text/plain; charset=utf-8` with `Content-Disposition:
attachment; filename="libreecho-kernel.log"` and chunked transfer encoding; it is
not wrapped in the JSON response envelope. If kernel-log access is unavailable,
it returns HTTP 503 with the standard JSON error envelope before sending any
success headers. The server allows at most four concurrent kernel-log workers.

#### POST /api/v1/diagnostics/export

Create and return a bounded structured diagnostic bundle for attachment to a
private or public report. The action requires the normal authenticated API
session (when authentication is configured) and `X-LibreEcho-CSRF`; an empty
JSON object is the request body. The response is ordered consistently and is
capped at 24 KiB of bundle data, so this endpoint does not create a server-side
temporary file or archive.

The bundle includes public-safe product/release identity (including source
commit/digest, running web-service identity, channel, slot/update state and
kernel/UI/platform fields when available), system resource summaries,
reset/pstore summaries, network liveness without SSID/addresses, audio and
voice health, Bluetooth/profile state without remote identifiers, playback
state without media metadata, privacy/button capability state, and up to eight
recent web log entries. Unavailable or malformed subsystem data is represented
as `available: false` or a bounded placeholder and does not abort the export.

**Response:**
```json
{
  "ok": true,
  "data": {
    "schema_version": 1,
    "format": "libreecho-diagnostic-bundle",
    "bounded": true,
    "max_bytes": 24576,
    "summary": "backend=mock;network=healthy;audio=available;bluetooth=disabled",
    "release_identity": {
      "product_version": "LibreEcho OS 0.13.5",
      "channel": "stable",
      "active_slot": "unavailable",
      "pending_slot": "unavailable",
      "ota_state": "idle",
      "source_commit": "public-build-identity",
      "running_service": { "name": "libreecho-web", "version": "LibreEcho OS 0.13.5" }
    },
    "network": { "available": true, "connectivity": "healthy", "gateway_reachable": true },
    "manifest": {
      "redactions": ["wifi_credentials", "ssid_bssid", "ip_addresses", "bluetooth_addresses", "owner_identifiers", "tokens_cookies", "private_paths", "media_metadata"]
    }
  },
  "error": null
}
```

The manifest also lists omitted private keys, OTA signing material, raw pstore
and requester-supplied paths. The browser's **Download diagnostic bundle**
action downloads this response as JSON and offers its short `summary` for
copying into an issue template. No server-side temporary file is created.

### Wake Word

Read-only health fields: `health_available`, `model_loaded`, `capture_active`,
`processed_frames`, `capture_age_ms`, `inference_active`, `inference_age_ms`.
Ages use monotonic time; `-1` means no usable observation. Capture is fresh for
2,000 ms and inference for 5,000 ms. Silence counts as capture progress; VAD
indicates speech, not stream liveness. Missing fields from an older daemon are
unknown, not healthy. A loaded model with stalled capture or inference is
reported degraded in diagnostics. These fields cannot be changed through PUT.

Returns wake word state. When the wake-word service is absent, this remains a
successful `200` response with `data.available: false` and
`data.unavailable: true`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "enabled": true,
    "wake_word": "Alexa",
    "wake_engine": "executorch",
    "executorch_sensitivity": 68,
    "microwakeword_sensitivity": 50,
    "sensitivity": 68,
    "cooldown_ms": 2000,
    "model_status": "loaded",
    "detected_count": 5,
    "cpu_cost_percent": 15,
    "memory_cost_mb": 50,
    "local_processing": true
  },
  "error": null
}
```

#### PUT /api/v1/wake-word

Select the on-device engine and update its detection sensitivity. `wake_engine`
is `executorch` or `microwakeword` (new install default). Both bundled models
use **Alexa**. Engine selection does not select STT/TTS or enable server-side
wake detection. In the dual-engine payload, `/usr/local/share/libreecho/wakeword/`
contains sibling `openwakeword/` and `microwakeword/` directories. Init also
reads older payloads in place without moving owner models or changing settings.
microWakeWord requires its own compatible model pair under the wakeword root: `microwakeword/alexa/alexa.json` and
`microwakeword/alexa/alexa.tflite`; an ExecuTorch model cannot run there.

`GET /api/v1/wake-word` includes the configured `wake_engine`,
`executorch_sensitivity` and `microwakeword_sensitivity` (integer 0–100), including
when the service is unavailable. `sensitivity` is the active engine's value.
When the service is available, `active_wake_engine` identifies the actual running
engine and `engine_fallback` reports startup fallback or a failed live replacement;
these are separate from configured `wake_engine`. An invalid microWakeWord model
at startup falls back to ExecuTorch without rewriting the saved preference.
Each engine keeps its own value. A switch without `sensitivity` restores that
engine's saved value; a switch with `sensitivity` updates only the target engine.
Legacy configurations without `wake_engine` select ExecuTorch and migrate their
`wake_sensitivity` to its saved sensitivity. The other engine defaults to 50.
Configuration export/import persists both values plus the active
`wake_sensitivity` compatibility field. Reading settings does not rewrite them.
Unknown/empty engines, wrong JSON types, duplicate fields and values outside
0–100 return `400` before live changes. A missing/incompatible engine fails
rather than silently changing to another engine.

**Request:**
```json
{
  "sensitivity": 75
}
```

Send `{"wake_engine":"microwakeword","sensitivity":50}` to select the
microWakeWord engine, or `{"wake_engine":"executorch"}` to restore ExecuTorch's
saved sensitivity. `wake_word`, when supplied, must be `Alexa`. The phrase stays
read-only in the UI. Training is not part of this API.

ESPHome exposes a config-category **Wake engine** select with options
`executorch` and `microwakeword`, plus the existing **Wake word sensitivity**
number for the active engine. It polls the running daemon so web-side engine
changes are reflected in Home Assistant. The separate wake switch and native
Alexa selection still control whether wake activation is enabled.

Custom voice mode selects STT/TTS engines, not another wake model. Home
Assistant can select or disable the installed Alexa model through the ESPHome
native API; its `esphome_active_wake_word` setting is separate from saved
Local/Custom preferences. The web page reports the wake adapter, not that HA
selection or proof that voice capture is active. Existing settings are not
migrated or rewritten by viewing the page or saving sensitivity.

With microWakeWord selected, `/wake-word/models` reports only bundled `alexa`
and no custom folders. Selecting an ExecuTorch custom folder or staging files
returns `400`; `{"model":"alexa"}` (or empty) selects its bundled model without
changing the retained ExecuTorch selection. The following owner-staged model
API applies to ExecuTorch only.

#### Owner-staged wake models

An owner-staged model is a folder under `/data/libreecho/wakeword-models/<name>/`
holding `melspectrogram.onnx`, `embedding_model.onnx` and `alexa_v0.1.onnx` (the
classifier, whatever the word is). The contract is in
`docs/wake-word-training.md` in the product repository. The stock model is
always installed and remains the default. Folder names may use letters, digits,
`.`, `_` and `-`, may not start with `.`, may be 63 characters at most, and
`alexa_v0.1` is reserved for the stock model.

Uploads are chunked because a request body is capped at 16 KiB: each file is
sent as base64 chunks that decode to at most 8192 bytes, each file is at most
8 MiB, and a chunk's `offset` must equal the bytes already staged for that file.
Nothing is installed until `commit` passes.

`GET /api/v1/wake-word/models` lists committed folders with validation results:

```json
{
  "ok": true,
  "data": {
    "stock": {"name": "alexa_v0.1", "wake_word": "Alexa"},
    "selected": "my-word",
    "selection_error": false,
    "models": [
      {"name": "my-word", "valid": true, "reason": "", "bytes": 2650112, "selected": true}
    ],
    "truncated": false,
    "limits": {"files": 3, "file_bytes_max": 8388608, "chunk_bytes_max": 8192}
  },
  "error": null
}
```

`PUT /api/v1/wake-word/model` with `{"model": "my-word"}` selects a committed
folder; `{"model": "alexa_v0.1"}` or `{"model": ""}` selects the stock model. The
response carries `restart_required: true`: the wake service reads the selection
when it starts, so the change applies after a reboot or
`/etc/init.d/libreecho-waked.init restart`. A folder that fails the check cannot
be selected (`400`), and a missing one returns `404`.

`POST /api/v1/wake-word/models/{name}/files/{file}` with
`{"offset": 0, "data": "<base64>"}` stages one chunk. `file` is one of the three
names above.

`POST /api/v1/wake-word/models/{name}/commit` checks the staged files and moves
the folder into place. The check covers the names and sizes of the three files,
the graph input and output names, the operators, opset 13 and Sigmoid output of
the classifier, and the absence of external weight data. A folder that fails is
discarded and the `422` response says why. Shapes are not checked here; the
detector refuses a model it cannot load and falls back to the stock model.

`DELETE /api/v1/wake-word/models/{name}` removes a folder. The selected folder
cannot be removed (`409`); select the stock model first.

The wake status reports the loaded model: `wake_word` is `Alexa` for the stock
model and the folder name for an owner-staged one, and `model` is `alexa_v0.1` or
the folder name. Detection events carry at most 23 characters of the name. The
ESPHome/Home Assistant wake selection still reports and accepts only `Alexa`.

#### POST /api/v1/wake-word/test

Trigger wake word test.

**Response:**
```json
{
  "ok": true,
  "data": { "detected": true },
  "error": null
}
```

### Buttons

#### GET /api/v1/buttons

Returns the saved button settings and the live capability state reported by
`libreecho-buttond`. `available` is true only for a fresh connected status
record. `volume_capable`, `hardware_mute`, and `action_capable` reflect the
keys found on the currently discovered evdev devices; `stale` is true when the
status record is missing, disconnected, or older than 15 seconds.

`privacy_latch` reports the kernel's privacy latch, which lights the lamp in the
mute button: `true` when it is engaged, `false` when it is released, and `null`
when there is no fresh reading — absence of a reading is not evidence that the
latch is released. Software cannot assert or release that latch, and while it is
engaged the button owns the lamp. `hardware_mute` above is a capability ("this
device has a mute button"), not a state. On an image without the mute-lamp
control the latch is the only source for the lamp's state: a software mute
(`microphone_muted` on `/audio`) lights the light ring and leaves the lamp dark,
because the lamp is wired to the latch rather than to the audio path. Where
`lamp_control` below is `true`, a software mute lights that lamp as well, which
is what that field reports.
`lamp_control` reports whether software can light the lamp in the mute button at
all: `true` when the kernel exposes the mute-lamp control and last accepted a
write, `false` when the kernel refuses the write outright (a board whose hardware
latch owns the line) or software cannot write the attribute at all (an image that
predates the control, or a driver that has not bound yet), and `null` when there
is no fresh reading or nothing has tested the control yet — a daemon that has not
tried to write it has not learned that software cannot. Only a definite kernel
refusal settles the question: a missing attribute, or any failure that may pass,
is probed again, so a driver that binds later turns the field `true` without
restarting the daemon. A write the kernel defers while the button's latch is
engaged is not a refusal either: the request is recorded and applied when the
line is free, so the field keeps the answer it already had — `null` while nothing
has tested the control, and `true` where a write has already been accepted, since
a deferral does not unlearn proven support — rather than becoming `false`. It is
what the UI uses to describe the lamp: with the control, a software mute lights
it, and without it the lamp can only follow the button.
Both fields describe the lamp indication; neither reports that software engaged
the hardware privacy latch, which only the button can do.

`available_sounds` lists the installed raw sounds that can be previewed, and
`action_sounds` is the comma-separated rotation list in play order. Sound names
are lowercase letters, digits, hyphens, or underscores and are at most 48
characters each; an empty `action_sounds` disables sound playback while keeping
the action-button ring flash.

#### PUT /api/v1/buttons

Update any supported button setting. The request is persisted after every
successful update. `tones` controls the short rising/falling press cues;
`action` controls the separate action-button behavior, and `action_brightness`
and `mute_brightness` are LED-ring brightness values from 0 to 100. `action`
is one of `sound`, `noise`, `listen`, `playpause` or `disabled`:

- `sound` plays the next sound in `action_sounds`.
- `noise` makes the action button a sleep-sound switch: a press while no sleep
  sound is playing starts white noise with no timer (level 40), and a press
  while any sleep sound is playing stops it.
- `listen` starts a voice request as if the wake word had been heard
  (push-to-talk), in whichever voice mode is active: on-device, Home Assistant
  or a live session. `libreecho-waked` publishes the same `wake_detected` event
  a detection does, with `model` set to `button`, and lights the listening
  ring. While the microphone is muted the press is refused with a low tone and
  a ring flash, since the request could not hear anything.
- `playpause` pauses internet radio and resumes it on the next press. A sleep
  sound has no pause, so it is stopped and the next press starts it again with
  the same source, bed and level (without its timer). AirPlay and Bluetooth are
  controlled from the phone; with only those playing, or nothing at all, the
  press is refused with a low tone and a ring flash.
- `disabled` does nothing.

`action_long` is what holding the action button does: `same` (the default) or
any `action` value. With `same` there is no separate long press and the button
acts the moment it is pressed, as before. With any other value a press held
for 800 ms runs `action_long` while the button is still down, and a shorter
press runs `action` when the button is released.

Whatever the action, a press while a Home Assistant voice request is in
progress (listening, thinking or replying) cancels that request instead; a
`disabled` button stays inert. See `docs/HOME_ASSISTANT_VOICE.md`.
`action_sounds` is a comma-separated list of installed sound names in rotation
order. Each name follows the same 1–48-character lowercase-name rule as the
preview endpoint; an empty string is valid and means no sound is played.
At least one recognized button field is required. The legacy `short_press` and
`long_press` strings are limited to 31 bytes each; they are stored and returned
for compatibility, but no daemon acts on them and the web UI no longer offers
them: `action` and `action_long` are the action button's short and long press. Missing settings, malformed
fields, unsupported actions, and brightness values outside 0–100 return the
standard 400 error envelope. If persistence fails, the API returns 503 and the
previous in-memory preferences remain active.

**Request:**
```json
{
  "short_press": "Start listening",
  "long_press": "Open pairing mode",
  "tones": true,
  "action": "sound",
  "action_long": "same",
  "action_sounds": "action-1,action-2,action-3",
  "action_brightness": 70,
  "mute_brightness": 60
}
```

**Response:**
```json
{
  "ok": true,
  "data": {
    "short_press": "Start listening",
    "long_press": "Open pairing mode",
    "available": false,
    "state": "stale",
    "volume_capable": false,
    "hardware_mute": false,
    "privacy_latch": null,
    "action_capable": false,
    "stale": true,
    "tones": true,
    "action": "sound",
    "action_long": "same",
    "action_sounds": "action-1,action-2,action-3",
    "available_sounds": ["action-1", "action-2", "action-3"],
    "action_brightness": 70,
    "mute_brightness": 60
  },
  "error": null
}
```

Configuration export/import includes `button_action_sounds` and
`button_action_long` alongside the other button settings. Imports from older
exports may omit them; omitted values retain the current setting, while any
present value is validated and restored.

### Bluetooth

#### GET /api/v1/bluetooth

Returns native HCI controller state, Classic/LE capability flags, active
discovery results, stored bond records, and any pending pairing request. When
the Bluetooth adapter is absent, this remains a successful `200` response with
`data.available: false` and `data.unavailable: true`.
The response also includes `profile_state`, `profile_error`, and
`profile_services`. Kernel protocol support is not reported as a userspace
profile: `profile_services` is true only when the corresponding SDP/profile
service is registered and supervised. The current production image reports
`profile_state: "pairing-only"` until an SDP/profile implementation is added.

The response also includes `last_disconnect_reason` and
`last_connect_failed_status`: the most recent MGMT device-disconnected reason
(for example `remote-terminated (0x03)`) and connect-failed status (for
example `connect-failed (0x04)`), retained for pairing/connection triage. Both
are empty strings until the first event of each kind has been observed in this
boot. Connection failures additionally populate `last_error`.

The response also includes `address`, `address_factory`, and
`address_configured` for the controller. `address` is the live HCI address,
`address_factory` is the board-recorded address when available, and
`address_configured` is the persisted override (empty means no override).

The response also includes `wall_clock`, the Echo Wall Clock support (see
`docs/ECHO_WALL_CLOCK.md`):

```json
{ "wall_clock": { "enabled": false, "connected": false } }
```

`enabled` is the owner's switch and is `false` until it is turned on.
`connected` is `true` while a clock has answered on RFCOMM channel 4. The SPP
service only appears in `profile_services.rfcomm` while the switch is on; it
never affects `profile_state`.

#### PUT /api/v1/bluetooth

Update one controller setting:

```json
{ "enabled": true }
```

`discoverable` and `connectable` can also be supplied as booleans. Enabling
the controller is explicit and is limited to one activation attempt per boot.
A successful `enabled` change is saved as the `bluetooth` integration (the same
setting as `PUT /api/v1/integrations/bluetooth`), so it survives a reboot; if
the save fails the response is 503 `io_error`.

`wall_clock` turns Echo Wall Clock support on or off:

```json
{ "wall_clock": true }
```

It is off by default. While it is off, `btd` publishes no SPP record, opens no
RFCOMM channel 4 listener, dials no device and does not poll `timerd`. When it
is on, `btd` dials RFCOMM 4 only to a device that has answered as a gadget
before, or to a bonded device whose stored name is an Echo Wall Clock's, never
to phones or headphones. `btd` keeps the choice in
`/data/libreecho/config/bluetooth.wall-clock`, so it survives a reboot.
Turning it off closes any open clock session at once. If `btd` cannot store
the choice the response is 501.

#### POST /api/v1/bluetooth/clock-resync

Re-set the Echo Wall Clock's time:

```json
{}
```

A connected clock is sent the current local time at once; otherwise the
stored last-sent time is cleared, so the next connect sends it. The clock
answers a time update by driving its hands round from 12:00, which takes about
204 seconds, so this is meant for a daylight-saving change, a battery swap or
a long power loss rather than routine use. `btd` already sends the time once
per half hour while a clock is connected.

Returns `200` with `{ "resynced": true }`. Returns `503` when Echo Wall Clock
support is off or `btd` is not answering, and `501` on a backend without
Bluetooth.

#### POST /api/v1/bluetooth/pairing-mode

Enter or leave pairing mode:

```json
{ "enabled": true }
```

Entering pairing mode automatically makes the controller connectable,
discoverable, and bondable. It also starts a yellow breathing LED pattern;
leaving it restores the controller settings that were active beforehand.

#### POST /api/v1/bluetooth/scan and POST /api/v1/bluetooth/scan/stop

Start or stop a combined Classic + LE discovery scan. Results are returned by
`GET /api/v1/bluetooth`.

Starting a scan clears the previous discovery results, so `discovered` is empty
in the response to the `POST` itself. The scan then ends by itself when the
controller's inquiry period expires; there is no completion callback, so a
client polls `GET /api/v1/bluetooth` and treats `scanning` returning to `false`
as the end of the scan, with `discovered` then holding what that scan found.
Starting a second scan while one is running discards the results collected so
far. Only devices that are bonded or connected survive into the next scan.

The status snapshot travels in one bounded adapter message. When more devices
are present than fit, `known_devices` is written first and `discovered` is
clipped to what remains, and the clipping is logged; the snapshot is never
dropped. `GET /api/v1/bluetooth` therefore always reports the bonds even in a
crowded radio environment.

Each `discovered` and `known_devices` entry includes `name`, `rssi`, and
`rssi_valid`. Names are refreshed from the remote device's connected EIR data
and persisted with the bond. Connected BR/EDR devices are queried with the
controller's Read RSSI command; `rssi_valid: false` means no current or
persisted measurement is available, not that the signal is 0 dBm. A valid RSSI
is a signed dBm value and may be negative, for example:

```json
{
  "address": "AA:BB:CC:DD:EE:FF",
  "name": "iPhone",
  "type": 0,
  "rssi": -54,
  "rssi_valid": true,
  "paired": true,
  "connected": true
}
```

#### POST /api/v1/bluetooth/pair

Start pairing with a discovered or known device:

```json
{ "address": "AA:BB:CC:DD:EE:FF", "type": 0, "io_capability": 3 }
```

The UI handles pending confirmation, passkey, and PIN requests through
`POST /api/v1/bluetooth/pairing/response`. `POST /api/v1/bluetooth/unpair`
removes the bond and stored controller keys; `POST
/api/v1/bluetooth/disconnect` terminates an active connection.

The LED adapter protocol defines transient `pulse`, `flash`, and
`full_ring_flash` patterns. `half_ring`, `chase`, `dance`, and `random` are
reserved for the per-pixel LED backend; the current full-ring backend rejects
them explicitly rather than pretending to render them.

### Privacy

#### GET /api/v1/privacy

Returns the privacy settings and the effective audio-retention state. Audio
retention is explicit: `none`, `local`, or `remote`. `remote` is only a
configuration contract in this release: the destination uses an HTTPS URL and
credentials are supplied out of band, but the upload transport is not shipped
on the host-verifiable image. Therefore a configured remote target reports
`state: "unavailable"`, `available: false`, `effective_mode: "none"`, and
`fallback: "disabled"`; the device does not silently fill local storage or
pretend that audio was delivered.

The duration is bounded to `24`, `168`, or `720` hours and the size cap is
bounded to `16`, `64`, or `256` MiB. Remote URLs are limited to 255 characters,
require `https://`, and cannot contain embedded credentials, query strings, or
fragments. Configuration exports may include the destination URL, but never
contain remote credentials, API keys, or microphone audio.

**Response (remote configured but unavailable):**
```json
{
  "ok": true,
  "data": {
    "audio_retention": "remote",
    "audio_retention_mode": "remote",
    "audio_retention_hours": 24,
    "audio_retention_max_mb": 64,
    "audio_remote_destination": {
      "configured": true,
      "url": "https://nas.example/retained-audio",
      "transport": "https-post",
      "authentication": "required-out-of-band",
      "credential_state": "not-configured",
      "available": false,
      "state": "unavailable",
      "effective_mode": "none",
      "fallback": "disabled",
      "last_error": "Remote retention transport is unavailable on this release"
    }
  }
}
```

#### PUT /api/v1/privacy

Update privacy settings. The request requires `X-LibreEcho-CSRF` and the normal
same-origin/authentication checks. `audio_retention: "24h"` remains accepted as
a compatibility alias for `local`.

**Request:**
```json
{
  "local_only": true,
  "audio_retention": "remote",
  "audio_retention_hours": 168,
  "audio_retention_max_mb": 64,
  "audio_remote_url": "https://nas.example/retained-audio",
  "diagnostic_telemetry": false,
  "crash_reports": false,
  "log_retention_hours": 24
}
```

Remote mode without a valid HTTPS destination is rejected with `400`. All
mutations persist atomically using the existing `0600` configuration store.

### Integrations

#### GET /api/v1/voice/clips

Lists wake near-miss clips. A near miss is a wake score that reaches the
near-miss floor (0.35) with speech present but stays under the detection
threshold. Clip capture is off by default. The response reports
`near_miss_enabled`, `count`, `bytes`, the store `limits` (`max_count` 32,
`max_bytes` 4 MiB, `max_samples` 32768, `sample_rate` 16000) and the clips
newest first as `{id, kind, created, bytes}`. Clips are kept under
`/data/libreecho/voice-clips` as 16 kHz mono WAV files at mode 0600, and the
oldest are removed first when a bound is reached.

#### PUT /api/v1/voice/clips

Enables or disables near-miss clip capture. Requires `X-LibreEcho-CSRF`.
Body: `{"near_miss_enabled": true}`. Disabling stops new clips; saved clips
stay until deleted. A non-boolean value returns 400.

#### GET /api/v1/voice/clips/{id}

Downloads one clip as `audio/wav`. This is the only response that is not a JSON
envelope. An unknown or malformed id returns 404 with the JSON error envelope.

#### DELETE /api/v1/voice/clips/{id}

Deletes one clip. Requires `X-LibreEcho-CSRF`. Returns 404 when the clip does
not exist.

#### POST /api/v1/voice/clips/clear

Deletes every saved clip. Requires `X-LibreEcho-CSRF`. Returns
`{"removed": N}`.

#### GET /api/v1/spotify

Returns the current Spotify Connect status. This endpoint is read-only; `HEAD`
and other unsupported methods return `405`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "installed": true,
    "enabled": false,
    "playing": false,
    "device_name": "LibreEcho (mock)",
    "status": "stopped"
  },
  "error": null
}
```

`installed` reports whether the Spotify Connect daemon is present in the image;
it is separate from `enabled`. `status` is `unavailable` when the daemon is not
installed, `stopped` when installed but disabled, `ready` when enabled, and
`playing` during playback. `device_name` is the name shown by Spotify and is
JSON-escaped, including when it contains quotes or backslashes.

#### GET /api/v1/sendspin

Returns the Sendspin player status (Music Assistant multiroom). Read-only;
other methods return `405`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "installed": true,
    "enabled": true,
    "running": true,
    "state": "connected",
    "listening": true,
    "discoverable": true,
    "connected": true,
    "paired": true,
    "streaming": false,
    "time_synced": true,
    "volume": 64,
    "muted": false,
    "server": "Music Assistant"
  },
  "error": null
}
```

`installed` reports whether the audio feature carries the player; `enabled` is
the `sendspin` integration (bit 64 of `integrations`, off by default). `state`
is `unavailable` (not installed), `disabled`, `starting` (enabled but the player
is not yet listening), `waiting` (listening and advertised over mDNS, no server
connected), `connected` or `playing`. The other fields come from the running
player: `volume` is `null` while it is not running, `server` is the connected
server's JSON-escaped name or `null`, and `paired` is true when that server
connected with a stored pairing. `unpaired_access` is the play-without-pairing
choice (see `PUT /api/v1/sendspin/unpaired-access`); it is kept while the player
is stopped. Status never contains pairing material.

Sendspin volume is the device volume: a server volume change is applied like
the volume buttons, and local changes are reported back to the server. A
server mute silences Sendspin audio only; alarms, timers and voice still play.

#### POST /api/v1/sendspin/pairing

Returns the player's pairing token, to paste into Music Assistant (or show as
a QR code) to pair this player. Requires authentication and the CSRF header
like every changing request.

**Response:**
```json
{ "ok": true, "data": { "pairing_token": "SP:..." }, "error": null }
```

- **409** — Sendspin is disabled.
- **503** — the player is not running yet.

The token is never part of status, logs or configuration export, and clients
must not store it.

#### PUT /api/v1/sendspin/unpaired-access

Sets whether Music Assistant servers that have not paired with this player may
play to it. Off by default on every install, and paired servers are never
affected. Body: `{ "enabled": true }` or `{ "enabled": false }`. The choice is
stored by the supervisor and applied by restarting the player when it is
running. Requires authentication and the CSRF header.

**Response:**
```json
{ "ok": true, "data": { "unpaired_access": true }, "error": null }
```

- **400** — the body has no boolean `enabled`.
- **503** — the choice could not be stored.

The pending-approval queue (holding a first connection from a new server until
the owner approves it) is not part of this setting and is not implemented yet.

#### POST /api/v1/sendspin/unpair

Forgets every server paired with the player. The player is stopped, its
pairing state is removed and, when Sendspin is enabled, it restarts with a new
identity and a new pairing token, so each server has to pair again. Allowed
while Sendspin is disabled (it only clears state). Requires authentication
and the CSRF header.

**Response:**
```json
{ "ok": true, "data": { "reset": true }, "error": null }
```

- **501** — this image has no Sendspin player.
- **503** — the reset could not be applied.

#### PUT /api/v1/integrations

Update integration toggles. The `rest` integration is the canonical LAN REST API access control: its `enabled` value mirrors the effective LAN API state, and its `forced` value is true when development binding keeps access enabled regardless of persisted `api_lan`.

The `home-assistant` toggle also selects the active voice pipeline. Enabling it
persists `home-assistant` mode, records the previous pipeline so a later disable
restores it, and clears local-only processing in the same transition (microphone
audio leaves the device). Disabling it persists and restores the saved pipeline,
or `local` when none was recorded. Home Assistant mode stops the local
assistant and speech-to-text daemons but keeps the text-to-speech daemon
running, because reminders and the `announce` device action speak through it.

Because the pipeline transition restarts daemons, the response is asynchronous
on the Linux backend:

- **200** — the toggle and any pipeline change were applied; the body is the
  integration list.
- **202** — the Home Assistant pipeline transition was accepted and is still
  running. The body is the voice-pipeline document (`/api/v1/voice-pipeline`
  shape) whose `restart.state` is `pending`.
- **409** — a voice pipeline restart is already in progress.
- **501** — the Home Assistant voice pipeline is not installed on this image.
- **503** — the integration change could not be saved or applied.

**Request:**
```json
{
  "enabled": true
}
```

(Use query parameter or path to specify integration: `?integration=home-assistant`)

The `mqtt` entry stores a setting only: the image has no MQTT client yet, so the web UI does not show it.

**Response (200):**
```json
{
  "ok": true,
  "data": {
    "items": [
      { "id": "home-assistant", "name": "Home Assistant", "enabled": true },
      { "id": "mqtt", "name": "MQTT", "enabled": false },
      { "id": "rest", "name": "Local REST API", "enabled": true, "forced": false },
      { "id": "bluetooth", "name": "Bluetooth audio", "enabled": false },
      { "id": "sendspin", "name": "Sendspin (Music Assistant)", "enabled": false, "installed": true }
    ]
  },
  "error": null
}
```

**Response (202, pending pipeline transition):**
```json
{
  "ok": true,
  "data": {
    "mode": "home-assistant",
    "home_assistant": { "ready": true },
    "stt": { "engine": "sherpa", "reachable": false },
    "tts": { "engine": "sherpa", "reachable": false },
    "restart": { "state": "pending", "phase": "starting", "error": "" }
  },
  "error": null
}
```

#### GET /api/v1/integrations/radio

Returns the stored internet radio stations. A station is asked for by its
`word`; `name` is what is displayed and `url` is the stream.

**Response:**
```json
{
  "ok": true,
  "data": {
    "max_stations": 32,
    "playback_supported": true,
    "playing": true,
    "playing_url": "https://ice1.somafm.com/groovesalad-128-mp3",
    "stations": [
      {
        "word": "groove",
        "name": "Groove Salad",
        "url": "https://ice1.somafm.com/groovesalad-128-mp3",
        "enabled": true
      }
    ]
  },
  "error": null
}
```

`playback_supported` is answered by asking radiod rather than by a constant, so
an image without a stream player reports `false` and a client can say so rather
than implying playback works.

`playing` is radiod's own state and is the authoritative answer to whether a
stream is running; `playing_url` is empty when it is not. The track title and
station name radiod read off the stream are reported by
`GET /api/v1/playback` rather than here, so a client shows now-playing from one
document. A client verifying
that playback stopped should read `playing` rather than a log line. The
amplifier reported by `GET /api/v1/audio` as `amplifier_on` is a useful second
witness — it powers up only when PCM is actually flowing — but it is not a
substitute: it also stays up while the device speaks, so it lags the stream.

#### POST /api/v1/integrations/radio/play

Starts the station whose `word` matches, by its stored URL.

**Request:**
```json
{ "word": "groove" }
```

| Status | Meaning |
| --- | --- |
| `400` | `word` was missing or empty |
| `404` | no station has that word |
| `409` | the station exists but is switched off |
| `501` | this image has no stream player |
| `503` | the station could not be played |

The successful response has the same shape as `GET`, so `playing` and
`playing_url` come back with it.

Supported stream formats: MP3 and AAC (ADTS) over HTTP(S) in Icecast/Shoutcast
style, and HLS playlists (`.m3u8`, or a playlist content type) whose segments
are MPEG-TS carrying AAC-LC or HE-AAC v1 — this covers BBC radio. Not
supported: fragmented-MP4 HLS, encrypted (AES-128) HLS and HE-AAC v2. HLS
playlists may redirect up to three times and are restarted as a whole when the
stream drops. No station name or now-playing title is invented for HLS: the
fields stay empty unless the stream provides them.

The assistant does not reach this endpoint. `agentd` has no radio path at all,
so a spoken request for a station cannot start one; playback is started over the
API today.

#### POST /api/v1/integrations/radio/stop

Stops whatever radiod is playing. Stopping a stream that is already stopped is
not an error, so this is safe to send unconditionally as cleanup. Answers `501`
when the image has no stream player and `503` when the stop failed. The
successful response has the same shape as `GET`.

This is the only way to stop the radio today, for the same reason: `agentd` has
no radio path, so "stop" spoken over the music does not reach radiod.

#### PUT /api/v1/integrations/radio

Replaces the whole list. The body is **flat and numbered** rather than an array:
the daemon reads JSON scalars by key and has no array parser, and hand-rolling
one for client-supplied nested data is the sort of code that turns into a buffer
bug. Reads still return a proper array, which is what clients want.

**Request:**
```json
{
  "station_count": 2,
  "station_0_word": "groove",
  "station_0_name": "Groove Salad",
  "station_0_url": "https://ice1.somafm.com/groovesalad-128-mp3",
  "station_0_enabled": true,
  "station_1_word": "drone zone",
  "station_1_name": "Drone Zone",
  "station_1_url": "https://ice1.somafm.com/dronezone-128-mp3",
  "station_1_enabled": false
}
```

For every index `i` below `station_count`, `station_i_word` and `station_i_url`
are required; `station_i_name` and `station_i_enabled` are optional.

| Field | Rule |
| --- | --- |
| `station_count` | 0 to 32 |
| `station_i_word` | 1-31 characters of lowercase letters, digits, spaces or hyphens; no leading or trailing space; unique across the list |
| `station_i_name` | under 64 characters; defaults to the word when blank or absent |
| `station_i_url` | starts `http://` or `https://`, printable ASCII with no spaces, under 512 characters |
| `station_i_enabled` | boolean; defaults to `true` |

Nothing is written unless every station validates, so a rejected request leaves
the stored list untouched. A failure answers `400` with a message describing the
rule that was broken; surface that message rather than a generic error. The
successful response has the same shape as `GET`.

The list is stored beside the other configuration as `radio-stations.json`.

### Events

#### GET /api/v1/events

Returns SSE-formatted event stream (one-shot snapshot).

**Response:** `text/event-stream`
```
id: 1
event: log
data: {"timestamp":1721476800,"boot_seconds":42,"level":"info","message":"started"}

id: 2
event: audio
data: {"changed":true}

event: status
data: {"refresh":true}
```

## Feature-batch additions (0.14)

Endpoints added or extended for the 0.14 feature batch. All responses keep the
`{ok,data,error}` envelope; auth and CSRF are unchanged, and no route here (the
recovery routes included) bypasses the management auth/CSRF gate.

### LED
- `GET /api/v1/led` — `data` now also carries `idle_mode`,
  `idle_auto_off_minutes`, `idle_asleep` and the `sleep_light`,
  `output` and `music` objects matching `ledd` status. Existing controls
  (`colour`/`brightness`/`visualizer_enabled`/`night`/`profiles`) are preserved.
- `PUT /api/v1/led/idle` — `{"mode":"off"|"indicator"|"always"|"aurora"}` (required) ->
  `set_idle_mode`; a missing or unknown mode is `400`. The default is
  `indicator`: the two front-centre pixels lit green at 20% brightness while the
  device is idle and listening for the wake word. `off` is fully dark; `always` lights
  the whole ring in the saved colour; `aurora` slowly cycles the whole ring from
  emerald through chartreuse and warm gold to amber and back (160 s per loop,
  clear of the blue, violet, pink and red state colours) at the saved brightness,
  capped by night mode and paused by idle auto-off. On the first boot of 0.14, `ledd` resets
  the idle mode of every existing device to `indicator` once (the persisted
  `idle.policy` marker records that this happened); a mode the owner chooses
  afterwards is kept across reboots and updates.
  Optional `auto_off_minutes` (`0`, `5`, `10`, `30` or `60`; anything else,
  including a fraction or a string, is `400`) turns the idle light off after that
  long with no activity; `0` (the default) keeps it on, and omitting the field
  keeps the stored value. Only the resting base goes dark: mute, setup/recovery,
  errors, voice, Bluetooth pairing, announcements, playback and the sleep light
  are never suppressed, and the sleep light suspends the countdown. Any LED
  request other than a status read is activity (a pattern or meter stop only
  when one was showing), and a web volume change sends `ledd` an `activity`
  request. `idle_asleep` reports whether the idle light is off right now.
- `PUT /api/v1/led/sleep` — `{"mode":"off"|"solid"|"pulse"}` (required) with
  optional `brightness` (0..20), `period_ms` (3000..15000), `timer_minutes`
  (0..720) and `restore_on_boot` (bool). A missing field keeps the current daemon
  value; a malformed, out-of-range or duplicated field is `400`. Returns the
  extended LED state.

### Audio / sleep noise
- `POST /api/v1/audio/noise` — see above; additive `source`/`bed`/`tempo`/
  `fade_seconds`, existing `colour`/`level`/`minutes` retained, `DELETE`
  unchanged. Sound effect only, no medical claim; master volume untouched.

### USB storage / playback
- `GET /api/v1/storage/usb` — adds `playable_formats`: `["mp3"]`, or
  `["mp3","opus","ogg"]` only when `radiod` reports a working Opus decoder. A missing or
  unknown capability reads as `["mp3"]`.
- `POST /api/v1/storage/usb/play` — independently capability-gates `.opus` and
  `.ogg` (radiod sniffs the Ogg container, so either extension can carry Ogg
  Opus): refused with `415` unless `radiod` reports the decoder, checked before
  the file is opened so an unknown capability fails closed; the
  `playable_formats` hint is not the enforcement. Path confinement unchanged.

### Voice history
- `GET /api/v1/assistant/history` -> `voice_history` collection (capacity 10,
  `history_generation`, bounded previews).
- `GET /api/v1/assistant/history/{id}` -> `voice_history_entry` (bounded full
  transcript/response); a non-numeric or unknown id is `404`.
- `DELETE /api/v1/assistant/history` -> `voice_history_clear` (requires CSRF).
- `POST /api/v1/assistant/history/clear` -> `history_clear` (clears both rings).
- `GET /api/v1/assistant/latency` -> the unchanged legacy latency history
  (twelve timing-only records) the Simulation page depends on.

### Network / recovery
- `GET /api/v1/network` — adds `mode` and a `recovery` object matching `networkd`
  (`mode`, `trigger`, `available`, `ssid`, `address`, `reason`, `error`,
  `secret_available`, `led_owner`, `enabled`, `net_configured`, `auto_enabled`,
  `auto_timeout_ms`, `auto_pending`, `auto_countdown_ms`, `rate_count`,
  `children`). `address` is the recovery AP's portal IPv4 (not a secret). No
  Wi-Fi PSK or internal `psk_path` is exposed in this status.
- `PUT /api/v1/network/recovery` — `{"enabled":bool,"auto_enabled":bool,
  "timeout_seconds":30..600}` (all required). The API maps `timeout_seconds` to the
  daemon `auto_timeout_ms`. The getter is `GET /api/v1/network`.
- `POST /api/v1/network/recovery/prepare` — authenticated owner plus CSRF,
  client-connected only; returns `{ssid,psk}` with `Cache-Control: no-store`. The
  secret is rendered only on an explicit user action and never stored in
  `localStorage` or logs; the persistent PSK lives in
  `/data/libreecho/config/recovery-psk`, not tmpfs. Refused (`409`/`501`) rather
  than returning a fake secret.
- `POST /api/v1/network/recovery/stop` — auth/CSRF; stops recovery mode.

#### Captive portal (recovery AP only)
While `networkd` reports the recovery AP actively serving (`recovery.mode ==
"recovery-ap"`), the web layer makes joining the AP land on the recovery
sign-in page, and only then:
- a captive-probe path (`/generate_204`, `/gen_204`, `/hotspot-detect.html`,
  `/library/test/success.html`, `/connecttest.txt`, `/ncsi.txt`,
  `/canonical.html`, `/success.txt`), a request whose `Host` is not the portal
  address, or a bare `GET /` all answer `302` with
  `Location: http://<portal-address>/?recovery=1`;
- `GET /?recovery=1` (and any hinted root) is served as `setup.html`, the
  recovery sign-in landing.

The redirect target is the unauthenticated login landing, so no authenticated
surface or secret is exposed by it. Outside recovery mode every request is
served exactly as before (no redirect). The generated dnsmasq config also
advertises RFC 8910 DHCP option `114` pointing at the same recovery page so a
joining client is directed there without a probe round-trip.

Contract tests: `tests/test_feature_batch_api.sh` drives every route above over a
real mock-backend server, with `tests/test_feature_batch_api_agent.py` standing
in for `agentd` (validation, auth/CSRF denial, capability gating, recovery secret
handling and the voice-history routes). `tests/run_recovery_backend_integration.sh`
drives the same routes through a real `networkd` and additionally proves the
captive redirect fires only while the recovery AP is active.

## Error Codes

| Code | HTTP | Description |
|------|------|-------------|
| `not_supported` | 501 | Hardware daemon not running |
| `invalid` | 400 | Invalid request (bad JSON, missing field) |
| `io` | 503 | I/O error (hardware unavailable) |
| `busy` | 409 | Resource busy (e.g., scan in progress) |
| `auth` | 401/403 | Authentication/authorization failed |

## Rate Limits

- Max 16 concurrent HTTP clients
- Max 16KB request body
- Max 12 WiFi scan results
- Max 128 log entries in memory
- Max 4 adapter clients per daemon

#### GET /api/v1/provenance

Returns additive build provenance and the bounded, read-only feature component
observations used by About, System, OTA status, and diagnostic export. The
`components` array follows the Platform feature manifest and
transaction journal contract; the UI does not derive a release from the OS
version, filenames, mutable installed manifests, or a legacy manifest that lacks
release identity. Missing or malformed values are reported as `"unavailable"`;
`effective` is `present` only when the bounded hash of the canonical
`payload.squashfs` (and, for a runtime manifest, `runtime.squashfs`) matches its
expected metadata. Hashing is performed incrementally by the daemon's existing
event loop, in bounded chunks under a per-tick time budget so requests are still
served; while an actual artifact is being verified, its observation is
`pending`, and no manifest hash is reported as verified. `present` is emitted
only after the actual bytes match metadata. Digests of payloads inside an
immutable OTA v3 generation are recorded in `update/feature-hash-cache` (mode
0600, atomic replace) keyed by the file's device, inode, size, mtime and ctime,
so each generation is hashed once rather than on every boot; any identity change
forces a re-hash, and an unreadable, linked or group/world-writable cache is
ignored. Reuse after deletion would need a recreated file with the same inode,
size and nanosecond mtime and ctime at the same generation path; generations are
never rewritten in place, so this is accepted. Each artifact is limited to 512 MiB
(536870912 bytes): an oversized artifact, read error, growth or other
identity/stat instability is `unavailable`. Feature metadata is bounded to 256
KiB (262144 bytes) inclusive; signed OTA control input is bounded to 64 KiB
(65536 bytes) inclusive, and transaction records to 8192 bytes inclusive. A
missing artifact remains `missing`, while a readable same-identity artifact
whose bytes do not match remains `mismatch`.
The settled `effective` value is `missing`, `mismatch`, or `unavailable` for
the distinct observations above. The
`candidate_kind`, `candidate_payload_sha256`, and `candidate_status` fields are
independent staged-asset observations: candidate kind is `runtime` only for a
`.runtime.squashfs` asset and `replacement` only for a `.payload.squashfs`
asset, so a full replacement cannot be presented as a runtime capsule. `candidate_status` is `missing` only when no feature candidate is declared; an unreadable or malformed declaration remains `unavailable`.
`runtime_capsule_sha256` is `null` when no matching runtime capsule hash was
observed. The array is limited to the five allow-listed feature IDs and the
encoded component data is bounded to 8192 bytes.

`authority_provenance` is a separate read-only signed-authority observation, also
included in diagnostic export. The UI asynchronously runs Platform's existing
`libreecho-feature-transaction provenance` command; it does not introduce a second
signature verifier or verify signatures in the HTTP request handler. The helper
verifies committed system authority, retained runtime authority, the installed
transaction identity, and current canonical bytes before emitting identity.

On success it has `available: true`, schema `libreecho-feature-provenance-v1`,
`transaction_id`, `installed_sha256`, `manifest_sha256`, `manifest_sig_sha256`, and
five `features`. Each feature has `feature_id`, `action` (`preserve`, `runtime`, or
`replace`), `kind` (`base` or `runtime`), signed authorizing `release` and
`source_commit`, `payload_sha256`, `manifest_sha256`, nullable `runtime_sha256` and
`runtime_manifest_sha256`, and `daemon_sha256`. The latter measures the mounted
executable, **not a running process**. A preserved runtime capsule retains its own
older signed authority. These are authorizing identities, not a claim of the
original feature build's source; they do not replace the legacy `components`
identity fields.

On OTA v3 devices the helper hands off to Platform's generation engine, which
verifies the signed `target.manifest`, the active immutable generation named by
`/data/libreecho/update/current`, and every feature payload and manifest hash
before printing schema `libreecho-feature-provenance-v3`. The UI accepts that
output only when every observed hash equals its signed target hash and the
generation equals `update/current`, then reports `available: true`, schema
`libreecho-feature-provenance-v3`, `generation`, `release` and `version` (read
from the verified signed target manifest), `target_manifest_sha256`, and five
`features` with `feature_id`, `payload_sha256` and `manifest_sha256`.

Because the helper re-hashes every payload, a verified v3 observation is stored
in `/data/libreecho/update/authority-provenance-cache` (owner-only `0600`,
atomic temp + `fsync` + rename) together with the device/inode/mode/size/mtime/
ctime identity of `update/current`, `update/pending` and every generation file.
The helper, verifier, generation tools, target-manifest checker, target file and
public key live on the boot-time ramfs rootfs, which is recreated (new inodes
and times) on every boot, so they are recorded by file type/permissions, size
and SHA-256 of their bytes instead. Later boots reuse the observation without
running the helper only while every one of those identities is unchanged; a
symlinked, group/world-accessible, malformed, or other-generation cache is
ignored and the helper runs again. Each OTA creates a new generation, so it is
verified once after the update. Once loaded, an unchanged rootfs file keeps its
recorded hash while its full stat identity is unchanged; any stat change causes
the bytes to be re-hashed (at most a few hundred KiB in total).

Missing, stale, partial, tampered, timed-out, or otherwise unverifiable evidence
produces `available: false`, the same schema, `reason: "unavailable"`,
`transaction_id: null`, and `features: []`, with no release/source claims. Relevant
canonical payload, manifest, mounted daemon, authority/signature, transaction,
public-key and verifier changes invalidate the observation. Failed verification
is retried up to three times at 5-second intervals and then every 5 minutes, so a
persistently unverifiable state cannot keep re-hashing payloads; the helper is
given up to 120 seconds; the HTTP loop remains serviceable. No OTA state,
confirmation, settings, or feature data is changed by this read-only path. About
and System display signed authorizing identity in native expandable details,
separate from measured component status and running-process hashes.

Host verification after `make`:

```sh
LIBREECHO_PLATFORM_SRC=/path/to/companion-platform python3 tests/test_authority_provenance_integration.py
```

The dedicated `Signed provenance integration` workflow pins the companion
Platform commit and uses fresh ephemeral test keys, not release signing keys.
Host passes do not claim hardware acceptance or establish target verifier timing.

```json
{
  "ok": true,
  "data": {
    "os_version": "LibreEcho OS 0.13.11",
    "source_commit": "public-build-identity",
    "source_dirty": false,
    "source_digest": "public-build-digest",
    "transaction_state": "none",
    "last_transaction_result": "idle",
    "authority_provenance": {"available": false, "schema": "libreecho-feature-provenance-v1", "reason": "unavailable", "transaction_id": null, "features": []},
    "components": [
      {
        "feature_id": "tts",
        "release": "unavailable",
        "source_commit": "unavailable",
        "effective_payload_sha256": "unavailable",
        "runtime_capsule_sha256": null,
        "candidate_kind": "unavailable",
        "candidate_payload_sha256": "unavailable",
        "candidate_status": "unavailable",
        "running_daemon_sha256": "unavailable",
        "running_daemon_status": "unavailable",
        "effective": "missing",
        "activation": "unavailable",
        "last_transaction_result": "idle"
      }
    ]
  },
  "error": null
}
```

The same `components`, `transaction_state`, and `last_transaction_result` fields are additive in
`GET /api/v1/system/update` and in `POST /api/v1/diagnostics/export`. The
Platform-side mapping is read-only: mutable feature manifests supply only the
expected artifact hashes and canonical filenames for byte observations. Release
and source identity are emitted only when a verified committed authority is
available (`committed-manifest`/`.sig` or the corresponding committed runtime
authority); this UI does not verify signatures and therefore reports those
identity fields as `"unavailable"` rather than treating mutable installed
records as provenance. The UI hashes the canonical filenames `payload.squashfs`
and (for runtime actions) `runtime.squashfs` directly with bounded reads and a
keyed stat cache. Candidate metadata comes from `/data/libreecho/update/staging/manifest`;
its actual bytes are read only from the corresponding safe staged feature path
and are reported separately as runtime or replacement. The staging manifest also
supplies reboot activation and signed transaction identity; the feature
transaction journal supplies the observed result. No Platform fields are
invented by the UI.

### Wake Word

### Deterministic local voice stop (0.14 candidate)

Imperative stop/quiet commands bypass model access and sign-in. A ringing timer
has priority; otherwise device-owned radio, queued speech, and the noise machine
stop together. Idle/repeated stop is silent and never opens a follow-up turn.
Negations and unrelated text are not treated as stop commands. Adapter failure
is reported rather than claiming success. Phone-owned AirPlay/Bluetooth transport
is not stopped remotely: a deterministic response explains that the sender owns
it. The assistant feature payload must be rebuilt to deploy this change.

Wake interruption during active playback permits one above-threshold supporting
frame only when the peak itself has playback activity and VAD. Quiet-room
corroboration, acceptance threshold, sample attribution and lockout remain in
force. This policy needs final-image false-activation and interruption acceptance
on hardware; host decoding tests do not establish acoustic performance.

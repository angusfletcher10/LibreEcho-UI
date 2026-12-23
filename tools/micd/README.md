# micd · microphone array lab

Use this prototype to hear what each beam picks up, choose the direction that
said a wake word and replay exactly the same microphone data after a DSP change.
The native processes run locally. `micd` owns capture, tracking, directional
audio and a three-second microphone history. `waked` runs the trained Alexa
model and reports who spoke. Optional [`ringd`](#directional-led-ring)
shows the tracked directions and highlights the wake. [Listen and evaluate](eval/ALEXA.md) covers the
measured tradeoffs. The browser plays saved reports offline.

Run `make scorecard` for the 232-clip comparison with stock LibreEcho.
See the [Dot timing results](eval/PAIRED.md). Run `make evaluate` to replay
the listener on every clip with the local evaluation cache. `waked` is a
hybrid listener. The replay scorecard measures the original single-extra-source
policy. The optional Dot launcher enables Priority with two isolated
workers. The earlier full and discovery-only listeners were removed.
Their scores stay in the scorecard as frozen references.

The [tracking profile](../../docs/architecture/micd.md) is experimental
and off by default. It uses the same [native code](../../src/adapter/tracking/)
as this lab. Leave `libreecho-audiod` running for playback and software mute.
The [optional local service](#run-as-the-dot-listener) keeps the installed
binaries intact for rollback.

## Monitor a live Dot from a Mac

Use [Dot Monitor](monitor/README.md) to see directions, audition isolated
sources, raw microphones and the agent feed, and scrub the last minute.
With the hybrid listener running and USB connected, use
`python3 -B monitor --open` from this directory. Playback starts muted.

## Listen to a simulated room

From this directory, build with a C++20 compiler, make and Python 3. The
scene generator and tests also need NumPy. Dot Monitor tests use Node.js.
The executable itself needs only libc, libm and the C++ runtime on a
little-endian system.

```sh
make
python3 -B scene.py build/tones --micd build/micd
make test
```

Open `build/tones/replay/index.html`. For a speech example on macOS with
Samantha, Daniel, Karen and ffmpeg available, run the following command.

```sh
python3 -B scene.py build/speech --speech --micd build/micd
```

Use a fresh output directory each time. The speech example writes synthesised
voices to temporary files. To supply your own mono 16 kHz PCM16 recordings,
replace `--speech` with `--voices DIR` containing `wake.wav`, `target.wav`,
`tv.wav` and `other.wav`.

1. Open `build/speech/replay/index.html`. Press **Next wake** to see which
   direction won. The voice asking about lights and a timer starts at 316°
   and moves clockwise across 0° to 24°. The forecast is already playing.
2. Drag over about 3.3–7.2 seconds and enable **Loop**. Switch between **Array
   mix**, **Delay & sum**, **Beam only** and **Wake target** while playing.
   The last two let you hear the extra suppression and any speech distortion
   from the post-filter.
3. Audition each **Source** and try **Raw mic**. In the reference speech run,
   sources 1, 2 and 3 correspond to the forecast, the wake speaker and the
   visitor, respectively. The numbers are reusable tracking slots. Each
   output can contain other sounds arriving from the same direction.
4. Compare 500 Hz and 2 kHz. Point at the polar plot for gain in dB. The solid
   contour uses the actual linear weights at the selected frequency, before
   the nonlinear filter. The dashed curve is the delay-and-sum reference.
   The blue spokes and timeline show relative evidence for direction.
   The model assumes ideal far-field waves and the configured geometry.
5. Double-click the timeline to clear the selection. **Save WAV** or **Save
   selection** exports the active channel, including individual raw mics.

The generator prints scale-invariant signal-to-distortion ratio (SI-SDR)
against the clean moving voice for the same 3.30–7.20 s interval. Higher is
better. It also saves known angles in `truth.json`. This is a repeatable
algorithm check in an idealised room. It uses the same wake utterance as the
template and in the mixture. Test independent utterances, acoustic reflections,
music and false wakes on real recordings before drawing conclusions about
wake accuracy or room performance.

## Live signal path

```mermaid
flowchart LR
  T["tinycap · seven microphones"] --> A["micd"]
  A --> R["Rolling raw history · 3 s"]
  A --> S["Isolated mono streams · one per ID"]
  A --> D["Center and background-suppressed discovery audio"]
  S --> W["waked · Alexa on discovery plus up to two sources"]
  D --> W
  W -->|Wake event and capture ID| G["agentd"]
  W -->|Optional indexed mono audio| V["Legacy clients"]
  W -->|Track bearings, focus and wake| L["ringd"]
  L -->|RGB frames| LED["LibreEcho ledd"]
  G -->|Subscribe from the wake sample with pre-roll| A
  R -->|Steered history| G
  A -->|Live command audio| G
```

The listener gets a fixed-size [versioned packet](../../src/adapter/tracking/listener.h) each 16 ms
over `subscribe_listener`. With `--libreecho` it uses `subscribe_detector`,
which prefixes the same packets with one 64-bit capture ID per connection.
The center and source streams correspond to
`sample`. The discovery stream finishes one hop later and represents
`sample - 256`. Its bearing comes from spatial evidence in the recent
audio. Each stream has independent model history and speech gating.
Only `micd` knows microphone geometry and beamforming weights.

Between conversations, the default policy hears Discovery even when
there are no tracked sources. It also hears at most one isolated source
while sources compete. The model never hears the center stream. The Action
button and compatibility stream use it for command audio.

By default, two sources at least 40° apart must have recent
audio above 32 RMS on the PCM16 scale. Every 80 ms, the listener compares each
source's power with its moving background. It favors a rise of at least
1.5× and weights directions ranked by `micd`. This estimates competing
sound. It cannot tell whether the second sound is a person or a TV.

The extra listener stays with one ID for a 1.28 s window unless the ID
disappears. Its independent Alexa model state runs on a second thread.
The shared weights are loaded once. The two streams meet on the same
audio clock after discovery's extra hop. Discovery wins coincident hits.
For a late ID, discovery covers the onset. The default policy does not
replay history.

The experimental Dot launcher passes `--priority` to waked. This policy
scores up to two active IDs more than 20° from Discovery. A lone
uncovered source qualifies. Both workers keep scoring their own ID
while eligible unless another candidate wins a turn. Priority uses a
−80 dBFS activity threshold, penalizes sustained directions and favors rising or waiting sources.
When a third ID waits, a normal turn lasts at least 12 blocks (960 ms). A 4× rise over the smoothed
background plus a noise floor can interrupt steady audio. A score of
at least 0.20 protects the next two eligible blocks. The listener can
score one previous block before the current one. With three or more
packets waiting it drops that catch-up block. See [Reading Priority](monitor/README.md#reading-priority).

On Linux with CPUs 1, 2 and 3 available, Priority pins Discovery to
CPU 1 and the isolated workers to CPUs 2 and 3. Other threads keep
their usual affinity. If the CPU set is restricted or pinning fails,
the listener can still run with normal scheduling.

A microphone service that marks an agent conversation in the listener
packet pauses all three detectors while the stream is open. Capture and
audio delivery continue. The first complete block after the conversation
starts fresh histories. A legacy producer leaves the marker at zero.
The monitor and ordinary audio subscriptions never start a conversation.

When eight more 16 ms packets are waiting after a read, the listener
reserves the next five model blocks for discovery. Continuing pressure
extends this pause. The extra listener starts with fresh history after any
gap or ID change. This can cost an isolated-stream detection. The 64-packet
queue still closes on overflow. Use `--stats` for packet counts, peak queue
depth, maximum time from socket read through inference, packets exceeding
80 ms, model block counts and paused blocks on stderr. On disconnect,
queued audio is discarded, including any trailing silence.

The listener merges simultaneous detections for 160 ms and emits one JSON
line. `path` names the winning stream. Discovery (`spatial`) gets first
choice, then the highest qualifying isolated peak (`source`). A discovery wake takes an ID
only when exactly one tracked source lies within 20° of its bearing.
Otherwise `source_id` is `null`. Every wake has a bearing.

Growth alone cannot trigger a wake. It only steers which source the extra
stream follows. `growth_rank` is the one-based rank of the rising direction
within 20° of the bearing, or zero for no match. Confidence is the winning
model score. It is uncalibrated. `held` confirms that the five-second
request to retain the ID succeeded. A rejected hold still emits the wake.

```json
{"type":"wake","sample":62720,"emitted_sample":64000,"path":"spatial","source_id":2,"azimuth_deg":310,"confidence":0.991496,"growth_rank":1,"held":true}
```

A downstream process can open its own connection while the listener keeps
running. It can also request history before the wake decision to recover
the first words of the command. The following calls use [client.py](client.py).
Use each subscription as a context manager and consume the iterator it yields.

| Call | Result |
| --- | --- |
| `subscribe_source(path, id=2)` | Mono PCM16 for that ID until it expires |
| `hold_source(path, id=2, duration=5)` | Retain that active ID through pauses for up to 30 seconds. Use zero to release. |
| `subscribe_direction(path, azimuth=145)` | Beam at any integer bearing, including untracked directions |
| `subscribe_direction(path, azimuth=145, follow=True)` | Start near the wake bearing, freeze the background and follow nearby speech |
| `subscribe_raw(path)` | Original nine lanes, including seven microphone channels |
| `get_history(path, duration=3)` | Up to three seconds of raw audio from this capture session |
| `get_history(path, duration=1, azimuth=145, end=65280)` | Mono delay-and-sum history ending just before that sample |

A history-only request cannot start capture. Unavailable intervals return
empty bytes. Times for the listener and history are on the shared 16 kHz
session clock. Active streams are 256 frames per block. A fixed or following
beam needs a hop of lookahead. No downstream agent or cloud calls are included.

## Directional LED ring

While the microphone is live, each of the Dot’s 12 LEDs shows a direction.
Empty directions are pale blue (#99D9FF at 70%). Tracked sources are red at
100%. Each source lights the nearest LED, or both LEDs at an exact boundary.

An Alexa detection flashes the ring green for up to 200 ms. The legacy
audio stream highlights a selected source in green for up to five seconds.

An open `agentd` call takes precedence over both effects. The background
turns yellow, the live beam direction turns green and other sources stay
red. Green wins if directions share an LED. The beam can move and stays
visible even without a track ID. Action starts use the centre microphone,
so there is no green direction. Closing the call returns the ring to blue.

This requires a LibreEcho-UI LED daemon with the local `visualizer` action
`rgb` and `visualizer_rgb_supported` in its status. Stock 0.14.7 only accepts
music levels. On an older daemon this display stays inactive. Build `micd`,
`waked`, `agentd` and `ringd` together for the call display. The private v3
ring snapshot carries the call direction. `ringd` also accepts v2 snapshots
from older listeners.

Build with `make all waked` using the [local ONNX assets](eval/ALEXA.md).
Run alongside [the private audio server](#serve-live-audio-without-recording)
on the Dot, using the same account and mode-0700 directory. Use ARM builds
and set `ORT_LIB` and `MODELS` to the local runtime library and Alexa model
directory. When staging a separate musl runtime, run `waked` through its
matching loader. Keep a single owner of the microphone device.

```sh
./ringd --socket sessions/private/ring.sock &
display=$!
./waked --socket sessions/private/sources.sock \
  --models "$MODELS" --runtime "$ORT_LIB" --ring sessions/private/ring.sock
kill "$display"
wait "$display"
```

`waked` forwards the bearings supplied by `micd`, the current source slot
selected by ID and wake events. [Nonblocking local datagrams](../../src/adapter/tracking/ring.h)
contain no audio. The ring receives a snapshot roughly every 48 ms and
on a wake, focus change or track count change.
It can restart independently. Disconnect or mute ends the display, and
updates older than 250 ms expire. Without `--ring`, the listener sends nothing.

`ringd` sends RGB frames to `/run/libreecho/led.sock`. Enable the visualizer
and, when available, listening direction in the LED settings. Brightness
percentages are relative to the lower of the global and listening limits.
LibreEcho still applies its output limits. The display yields to system
patterns, volume, sleep and other visualizers. Shutdown releases only its
own frames. Use `--verbose` to inspect requested colours without recording.

**Calibration.** The front (volume down) lies between pixels 10 and 11.
The default pixel centers start at 45° and advance clockwise by 30°.
Check speech from the front and both sides before trusting the microphone
lane map. If motion is mirrored, try `--reverse`. Use `--offset 30` when
the front reference reads 30° in the microphone coordinates. These flags
affect the display only.

## Run as the Dot listener

The [foreground service](service/run) targets a second-generation Echo Dot
with LibreEcho's local service supervisor. It checks the target, files,
Alexa models and installed UI revision before switching to the local RGB
LED, microphone and wake services. The launcher stops the installed wake
listener before switching microphone providers. It discards wake JSON on
stdout and records no PCM to disk.

`libreecho-micd --tracking-socket PATH` serves both the private tracking
socket and the standard `/run/libreecho/mic.sock` from one capture.
Existing clients can still call `status`, `beams`, `set_mix`, `set_lane`,
`stream_raw` and `stream_mono`. Factory calibration applies to tracking and
mono audio. Raw samples stay unchanged. Mix and lane controls select the
standard mono output. The hybrid listener independently selects a tracked
speaker. Hardware mute, software mute or unreadable privacy state stops
capture and discards history.

The daemon runs acoustic echo cancellation (AEC) on all seven microphones
before tracking, using the rendered speaker mix. Check `pipeline.aec` in
micd status during playback. A missing reference leaves capture running
without cancellation. See the [signal path](../../docs/architecture/micd.md#what-micd-does-every-16-ms)
and run `python3 -B tests/test_mic_tracking.py` for the synthetic echo test.

With `--libreecho /run/libreecho/wakeword.sock`, the listener provides v1
`status`, `listen`, `subscribe` and `stream_audio`. The private `subscribe_trace`
command sends a JSON line per 80 ms block with the active policy, sample
index, scores, selection and decision. It sends no audio. Mute closes the
subscription. The current
[agentd](../../docs/architecture/micd.md#agentd-conversation-audio) gets
the tracking socket through `subscribe` and requests its own directional
turn directly from `micd`. Phase 1 consumes this audio locally.

The compatibility stream shown by Dot Monitor is indexed 16 kHz mono
PCM16 with a 24-byte LVS1 header. The older installed agent buffers
center-mic audio up to the decision. On a wake with a known source, the
next five seconds use that source while it exists. If the ID disappears
or is unknown, audio falls back to the center mic. Mute closes the stream
and discards queued audio. Unmute creates a new detector and sample clock.

The agent's own enablement, provider and credentials are independent of
the listener.

### Stock features missing from the hybrid listener

- **Wake-word selection and sensitivity.** The listener detects only
  “Alexa” at a fixed threshold. The stock settings have no effect.
- **Nearest-device arbitration.** If several Dots hear the same wake
  word, more than one may respond.
- **Clap and smoke alarm detection.** The listener sends no events for
  claps or smoke alarm sounds.

### Build the daemon profile

From the LibreEcho-UI root, run `make tracking ORT_INCLUDE=/path/to/include`
with the ONNX Runtime C headers and SpeexDSP development files.
Set `SPEEX_PREFIX` for a local static SpeexDSP installation or
`ARM_SPEEX_PREFIX` for a target build. On macOS add
`TRACKING_CPPFLAGS=-Dst_mtim=st_mtimespec` for the Linux timestamp field
in the LED adapter. This builds four host binaries under `build/tracking/`.
For the Dot, build the ARM SpeexDSP library and the tracking-micd target
with `CFLAGS="-O3 -ffast-math -fno-finite-math-only"`. Check that the
16 kHz capture clock keeps up with playback under load. The filters lose
alignment if tinycap overruns its 160 ms buffer.
The regular image and install targets continue to use the stock services.
Use `make tracking-micd` or `make tracking-ringd` to build either component
without the ONNX headers. The wake binary loads the runtime at launch.

### Installation layout and rollback

Use a private `/data/libreecho/local/services/hybrid-alexa` directory with
both [service scripts](service/), ARM builds of
`libreecho-micd`, `libreecho-ringd`, `libreecho-waked` and
`libreecho-ledd`, and `runtime/` holding the matching musl loader and ONNX
Runtime libraries. The launcher expects LibreEcho-UI 0.14.7 at
`4f4026689c78df305fc32c9a67ac84bd551c3f40` with the RGB visualizer change
applied to the local LED binary. Build against the installed revision when
preparing an ARM trial. The default UI branch and the installed release
can have different LED settings and status fields. The installed system
binary stays in place.

`models.sha256` lists the three pinned model filenames relative to the
installed model directory. `files.sha256` covers `run`, `restore-stock`, all
four binaries, the model manifest and every runtime library relative to
the service directory. A mismatch
leaves the original listener running. The local supervisor starts enabled
services after LibreEcho's startup checks. Its global `enabled` marker
applies to every local service.

To switch back to stock, run the following on the Dot. The supervisor
observes `down` within five seconds. The launcher stops its children and
runs [restore-stock](service/restore-stock) in a separate session so the
supervisor can finish stopping the listener while the helper restores the
installed LED, microphone and wake services. The stock watchdog remains enabled.

```sh
touch /data/libreecho/local/services/hybrid-alexa/down
sleep 10
/usr/local/sbin/libreecho-local status
/etc/init.d/libreecho-micd.init status
/etc/init.d/libreecho-waked.init status
/etc/init.d/libreecho-ledd.init status
```

Remove only that service's `down` marker to resume hybrid operation.
The local log is `/var/log/libreecho/local/hybrid-alexa.log`. The wake
status reply includes `listener`, `processed_frames`, `capture_active`,
`inference_active`, `conversation`, `event_clients`, `audio_clients` and `detected_count`.
In normal operation, processed frames advance about 62.5 times per second.

## Record and replay signal path

```mermaid
flowchart LR
  T["tinycap or saved raw"] --> A["Map lanes and apply gains"]
  A --> M["Mic average"]
  A --> F["32 ms FFT every 16 ms"]
  F --> D["Phase votes at 5° intervals"]
  D --> R["Track up to three directions"]
  R --> B["Steer beams and attenuate rivals"]
  F --> B
  B --> W["Match keyword per beam"]
  W --> L["Lock one track ID"]
  E["Optional timed wake marker"] --> L
  B --> P["Soft spectral mask per source"]
  L --> S["Select focused audio"]
  P --> S
  T --> U["Private stream with raw lanes and processed sources"]
  P --> U
  R --> U
  M --> V
  P --> V["Recording and offline report"]
  S --> V
  T --> V
```

- **Direction** uses coherent bins between 500 Hz and 4 kHz. Circular
  distance keeps a track continuous across north. Peaks closer than about
  40° are difficult to resolve. Sources that cross can swap identities.
- **Interference** is tracked even before wake. Each beam uses loaded
  minimum-variance weights for the other active directions and limits noise
  amplification. A soft mask compares the measured wavefront against each
  direction per frequency bin. A separate TV is absent from the speaker
  reference, so it can still trigger a wake.
- **Offline template matching** compares 18 spectral bands against an isolated word with dynamic
  time warping. The default similarity threshold is 0.82 with a 0.035 margin
  over the runner-up. Adjust with `--threshold`. This is an acoustic template
  experiment. It provides no identity or authentication guarantee.
- **Lock** follows the chosen track through short pauses. It expires after
  about 2.25 seconds of missed direction updates. A stronger competing peak
  alone cannot take the lock. A new accepted wake can change it. Without a
  keyword or a marker, the individual source outputs still work.

## Record and replay

**Hardware prerequisites.** Use the LibreEcho build of `/sbin/tinycap` with its
raw stdout mode, a configured capture mixer and exclusive access to the
capture PCM. Stock `micd` may already own it. This tool never reconfigures
the mixer or stops other services. Do not run two capture owners. Leave
the privacy latch and playback status service available. The following
examples are for an authorised hardware session with those prerequisites met.

```sh
mkdir -p sessions
./micd record --seconds 8 --out sessions/first
```

Open `sessions/first/index.html`, choose a clean mic or source and select one
isolated wake word of roughly 0.25–2 seconds. Save that selection as
`word.wav`. Keep the next recording independent of the enrolment clip.

```sh
./micd record --seconds 10 --keyword word.wav --out sessions/second
./micd replay --raw sessions/second/capture.raw --array sessions/second/array.txt \
  --keyword word.wav --out sessions/reprocessed
```

To evaluate a detector separately, replace `--keyword word.wav` in replay
with `--wake 1.95` for a known wake end in seconds. This estimates the
direction from recent activity relative to the preceding background.
`--wake 1.95:315` selects a nearby active track using a supplied bearing.
Markers apply at the first output hop at or after the time supplied. Supply
them in increasing order, at least one hop apart, before the last hop starts.

The default profile assumes lanes 0–5 at 150°, 210°, 270°, 330°, 30° and
90° on a 36 mm radius ring, with lane 6 at the centre. The
[porting guide](https://github.com/angusfletcher10/LibreEcho/blob/main/docs/porting/README.md#microphones) describes the
Radar measurement. **The Dot lane order, orientation and radius still need
measurement.** In live mode the default profile reads Q14 gains from
`/proc/idme/miccal.N` when available and otherwise uses unity. Pass
`--array FILE` to override the entire profile. Each of 3–7 distinct rows
contains a zero-based lane (0–8), x in mm right, y in mm forward and a linear
gain. Angles increase clockwise from forward. Replay with the saved array
to reproduce calibration.

| File | Contents |
| --- | --- |
| `capture.raw` | All nine interleaved S24_3LE lanes at 16 kHz. The decoder uses the high 16 bits of each three-byte word. |
| `array.txt` | Effective lane order, coordinates and gains |
| `mix.wav` | Average of the calibrated channels |
| `source-1.wav` … `source-3.wav` | Filtered output for each tracking slot |
| `delay-sum.wav`, `beam.wav`, `target.wav` | Reference, adaptive and post-filtered target, silent without lock |
| `analysis.json` | Per-hop tracks, wake type, zero-based lock slot or −1, base64 direction votes and modelled gain |
| `index.html` | Self-contained viewer with all selected microphone channels and derived audio embedded |

Gain bytes have shape `[3 slots][5 bands][72 bearings]` in row-major order.
Decode as `byte / 2 - 32` dB. Ignore slots with negative bearing. Wake codes
are 0 for none, 1 for a marker and 2 for a template match.

Capture is limited to 1–30 seconds. Keep all session files private, including
the HTML. Budget roughly 1.4 MB of storage per second for the full seven-mic
report. A 30 s capture buffers roughly 23 MB in RAM before export. Use a
fresh directory on storage with enough space. Ctrl-C during acquisition,
short reads ending in EOF, mute or loss of mute status abort the recording
before export. Capture checks the hardware privacy state and the compact
`audio.sock` status reply before launching the child and after each read.

## Serve live audio without recording

```sh
mkdir -p sessions
mkdir -m 700 sessions/private
./micd serve --socket sessions/private/sources.sock
```

Each legacy `stream_sources` consumer receives two outputs. Both use a
zero-based 16 kHz sample counter scoped to the connection.

1. **Source events.** `source_added` arrives before the first audio for a
   confirmed direction. Every published ID, including one from a brief
   sound, stays available for three seconds after the smoothed direction
   estimate last sees the source, unless its slot is needed sooner.
   If all three slots are occupied, a new direction seen for three
   consecutive frames within 10° of the previous peak can replace the
   longest-quiet track after half a second of inactivity. Returning sources
   get matched first. Held and locked tracks are protected from replacement.
   `source_removed` arrives at the first sample without that track. A new
   occupant of the same tracking slot gets a fresh ID. Track IDs identify
   directions over time and make no claim about the identity of a speaker.
   A hold delays expiry, keeps updating the direction and leaves other beams
   alone. The latest request replaces its timer, rounded up to 16 ms hops.
   A hold cannot create an ID or keep capture open. An unknown ID raises
   `LookupError`. Reconnects and mute discard all holds.
2. **Audio.** Every 16 ms block contains the original nine raw lanes and a
   separate post-filtered mono channel for each confirmed source. Raw data
   continues even when the list is empty. There is no automatic switch to a
   selected speaker. The consumer decides which channels to use.
   `growth_deg` lists up to three directions where sound has recently grown.
   Source objects include `held` and `snr_db`. The replay viewer shows the
   same estimated SNR under each tracked source. It compares filtered output
   with residual noise and leakage from competing beams, smoothed over about
   300 ms at 500–4000 Hz and limited to ±40 dB. It can overestimate separation
   for coherent interference. The evaluation uses isolated reference signals
   to measure SNR independently.

[client.py](client.py) is a standard-library reader. Run this example from this
directory on the same machine as the service. Keep up with the stream and move
slow operations out of the read loop.

```python
from client import subscribe

with subscribe("sessions/private/sources.sock") as records:
    for record in records:
        if record["type"] != "audio":
            print(record)
            continue
        raw = record["raw"]
        for source in record["sources"]:
            track_id, pcm = source["id"], source["pcm"]
```

For other clients send the exact compact request below followed by a newline.
This replaces the prototype's `stream_mono` handshake. A stock mono client
cannot decode this stream and its request is rejected before capture.

```json
{"v":1,"id":1,"cmd":"stream_sources","args":{}}
```

Read one newline-terminated JSON header at a time. Examples of the three
headers follow. Only an audio header has a binary payload.

```jsonl
{"type":"source_added","sample":512,"id":1}
{"type":"audio","sample":512,"samples":256,"raw_bytes":6912,"growth_deg":[310],"sources":[{"id":1,"azimuth_deg":315,"snr_db":12.4,"held":false}]}
{"type":"source_removed","sample":32768,"id":1}
```

Read exactly `raw_bytes` bytes of interleaved S24_3LE, then `samples * 2`
bytes of mono PCM16LE per source in header order. The next header starts
immediately. Audio can contain newlines. Use the ID when the list changes.
The service buffers one raw hop for alignment with the processed audio.

The foreground service shares one tinycap process across up to 12 private
connections. It never saves live audio to disk. Slow readers are disconnected
individually. Mute, lost status, capture loss, or the last live disconnect
ends the session and discards history and IDs. Treat EOF as the end of all
tracks and discard any incomplete block. Reconnect the listener after a new
session is permitted. The live service ignores the legacy `--keyword` flag.

## Build and validation

The [paired speech benchmark](eval/README.md) compares both tracking
implementations on identical recordings. See the [results](eval/RESULTS.md)
for voice-to-noise gains, speech distortion and direction accuracy.

`make test` in this directory runs the audio and Dot Monitor suites. It uses a fake tinycap, a temporary Unix status socket and
generated wavefronts. The ring tests use a simulated LED service to check
multiple tracks, priority, calibration and cleanup. `make test-waked`
also checks the trained hybrid Alexa event against the rendered direction.
No microphone access is needed. For a standalone
32-bit ARM Linux build with Zig 0.14.1 on the host, use the following command.

```sh
TARGET="-target arm-linux-musleabihf -mcpu=cortex_a53 -static"
make DIR=build/arm CXX="zig c++ $TARGET"
```

Before a device trial, verify the mixer and lane map. Record isolated taps
and speech from known angles, then a stationary TV plus a moving talker.
Compare independent wake clips, misses, false triggers, circular bearing error,
leakage, speech quality, CPU and dropped periods. Test physical and software
mute during capture and streaming. Measure playback echo separately before
using this path for full-duplex conversations.

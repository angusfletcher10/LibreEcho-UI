# How microphone tracking works

The experimental tracking mode in [libreecho-micd](../../src/adapter/micd.c)
finds up to three sound sources and produces a separate audio stream for
each one. The hybrid `libreecho-waked` listens for “Alexa” and associates
a detection with a source when possible. `libreecho-ringd` displays the
directions through `libreecho-ledd`. Playback remains with
`libreecho-audiod`.

The [microphone lab](../../tools/micd/README.md) contains the build and
run instructions. [Dot Monitor](../../tools/micd/monitor/README.md) lets
you listen to the streams over USB. The [evaluation report](../../tools/micd/eval/PAIRED.md)
records the earlier prototype measurements.

## The three programs

```mermaid
flowchart LR
  MIC["7 microphones<br/>9 lanes, 16 kHz"] --> CAP["tinycap"]
  subgraph AUD["micd"]
    direction TB
    A1["Find directions"] --> A2["Track up to 3 sources"]
    A2 --> A3["One beam per source"]
    A4["Discovery beam<br/>toward newly rising sound"]
    A5["3 s raw and processed history"]
  end
  subgraph WAK["waked"]
    direction TB
    W1["Alexa model on discovery<br/>and up to two isolated sources"] --> W2["Pick one talker"]
  end
  CAP -->|"raw frames on a pipe"| AUD
  MIX["Playback engine"] -->|"speaker reference"| AUD
  AUD -->|"mic.sock"| API["Microphone controls, beam snapshot,<br/>raw or mono stream"]
  AUD -->|"listener packets, every 16 ms<br/>processed audio only"| WAK
  WAK -->|"hold_source"| AUD
  WAK -->|"direction snapshots<br/>no audio"| RNG["ringd"]
  RNG -->|"visualizer frames"| LED["ledd and the 12-pixel ring"]
  WAK -->|"wake event and capture ID"| AGT["agentd"]
  AUD -->|"directional history and live PCM"| AGT
  PRIV["Mute switch and<br/>software mute"] -.->|"checked on every read"| AUD
```

These programs communicate through Unix sockets on the Dot. The optional
USB monitor subscribes to audio and wake scores separately. The source paths in the table
are relative to [src/adapter/tracking](../../src/adapter/tracking/).

| Program | Source | Owns |
|---|---|---|
| `micd` | `tracking.cpp`, `array.cpp`, `capture.cpp`, `stream.cpp`, `echo.cpp`, `beam.cpp`, `spatial.cpp`, `ears.cpp` | tinycap, direction finding, source IDs, every beam, the raw history |
| `waked` | `wake/main.cpp`, `wake/detect.cpp`, `wake/hybrid.cpp`, `wake/priority.cpp`, `wake/model.cpp`, `wake/stock.cpp` | the Alexa model, the wake decision, the socket the agent connects to |
| `ringd` | `ring/main.cpp` | the LED display of directions and the wake |

## Capture and mute

With `--tracking-socket PATH`, `libreecho-micd` keeps the regular
`/run/libreecho/mic.sock` API. Existing clients can request `status`
and `beams`, select a mix or microphone with `set_mix` and `set_lane`,
and use `stream_mono` or `stream_raw`. Mix and lane controls affect the
compatibility mono stream. The hybrid detector subscribes separately to
the discovery beam and tracked sources.

A child process serves the private tracking socket. It starts one tinycap
when a client subscribes to live audio and stops it when the last one
leaves. Both APIs share that capture. The private socket directory must
belong to the same user and be closed to everyone else. The standalone
lab command `micd serve` provides just this private socket.

tinycap delivers nine lanes of packed 24-bit samples at 16 kHz. Six microphones
sit 60° apart on a 36 mm ring. The seventh sits in the centre.
The integrated service reads factory microphone gains from IDME or the
device tree and applies them to each microphone before mixing. Raw
diagnostic streams retain the original samples. The lane-to-position
map is still marked provisional in the code, so absolute angles should be
checked against the real device before they are trusted.

Capture starts only when the hardware privacy latch reads `0` and
LibreEcho's audio service reports
`"muted":false`. Either check failing, timing out or returning something
unexpected counts as muted. The check runs before capture starts and after
every read. On mute, on a capture gap longer than 1.2 seconds, or when the
last subscriber leaves, the service drops pending audio, disconnects
stream clients and rebuilds the tracker from scratch. Source IDs
and history never carry across that boundary.

## What micd does every 16 ms

Tracking micd listens on `/run/libreecho-audio/aec-reference.sock` for the
[final speaker mix](../sleep-audio-behaviour.md#aec-reference), including
assistant replies, media and system sounds. The receiver resamples the mono
48 kHz feed to 16 kHz. Every 16 ms, seven independent SpeexDSP echo filters
use the same 256 speaker samples in two 8 ms updates. The filter's private
reference uses 4× gain to improve convergence on quiet replies. If that
would clip, it falls back to unity for the rest of the playback. This
leaves speaker volume, microphone gain and the monitor reference unchanged.
The centre microphone estimates playback delay by correlating its samples
with up to 250 ms of speaker history. After two consistent matches, micd
delays the shared reference so each 64 ms filter can model the direct echo
and reflections. It checks again every 256 ms. Two consistent out-of-range
measurements trigger realignment even if the render sequence has no gaps.
Calibration and spatial processing follow
cancellation, so discovery, tracking, live turns and their preroll agree.

Microphone capture never waits for playback. An absent, inactive, stale
(over 250 ms old) or incomplete reference leaves the hop unchanged.
A sequence gap or skipped hop resets the filters. Muting or ending capture
also discards the reference queue. Check `pipeline.aec` in the micd status
for the latest published hop. The compatibility listener's `aec_active`
describes only processing inside waked. Standalone lab capture and replay
have no speaker reference.

```mermaid
flowchart TB
  RAW["One hop of raw audio<br/>256 samples, 7 microphones"] --> AEC["Per-mic echo cancellation"]
  MIX["Speaker mix at 16 kHz"] --> AEC
  AEC --> FFT["32 ms window, FFT"]
  RAW --> HIST["Raw history ring<br/>last 3 s"]
  AEC --> CEN["Centre microphone"]

  subgraph TRACKED["Tracked sources (beam.cpp)"]
    direction TB
    FFT --> VOTE["Each frequency votes for<br/>its best-fitting direction<br/>72 sectors of 5°"]
    VOTE --> PEAK["Smooth and pick<br/>up to 3 peaks"]
    PEAK --> TRK["Match peaks to tracks<br/>keep or assign IDs"]
    TRK --> BEAM["Per source: steer at it,<br/>cancel up to 2 rivals"]
    BEAM --> MASK["Soft mask: turn down<br/>frequencies a rival fits better"]
    MASK --> SRC["Source audio and<br/>an SNR estimate"]
  end

  subgraph DISC["Discovery beam (spatial.cpp)"]
    direction TB
    FFT2["32 ms window, FFT"] --> NOISE["Noise model learned from<br/>audio 960 ms ago"]
    NOISE --> LOOK["Score 36 directions of 10°<br/>against that noise"]
    LOOK --> BEST["Beam at the strongest<br/>new direction"]
    LOOK --> GROW["Up to 3 directions where<br/>sound is rising"]
  end
  AEC --> FFT2

  SRC --> PKT["Listener packet"]
  CEN --> PKT
  BEST --> PKT
  GROW --> PKT
```

### Finding directions

For each frequency between 500 Hz and 4 kHz, `beam.cpp` compares the phases at
the seven microphones with what a flat wavefront from each of 72 directions
would produce. A frequency casts a vote for its best direction only if the
fit is good (above 0.65 on a 0 to 1 scale) and it carries enough energy.
Votes are spread over neighbouring sectors and smoothed over time, so a
direction has to persist for a few hops before it stands out.

### Tracking sources and keeping IDs

The tracker picks up to three peaks from the vote map, at least 40° apart.
A peak within 32.5° of an existing track updates that track. Otherwise
it opens a new track with a new ID in a free slot. IDs only count upward
within a capture session and are never reused.

```mermaid
stateDiagram-v2
  [*] --> Tentative: new peak, new ID
  Tentative --> Confirmed: seen in 3 hops
  Confirmed --> Confirmed: peak within 32.5°
  Confirmed --> Coasting: no matching peak
  Coasting --> Confirmed: peak returns
  Coasting --> [*]: missing for about 3 s or replaced under load
  Confirmed --> Held: hold_source
  Held --> Held: kept through silence
  Held --> Confirmed: hold runs out
```

A confirmed track keeps its ID and angle through about three seconds of
silence. If all three slots are occupied, a new direction seen for three
consecutive hops can replace the longest-quiet track after half a second
of inactivity. Returning sources are matched first. Holds protect IDs
from replacement and expiry for up to 30 seconds per request. The listener
uses a five-second hold to bridge the pause between “Alexa” and a command.

Sources closer than about 40° are hard
to separate, and two sources that cross can swap IDs.

### One beam per source

For each confirmed source, `micd` builds a set of microphone weights per
frequency that passes sound from that source's direction unchanged while
placing nulls on up to two other active sources that are at least 30° away.
The weights are limited so they cannot amplify microphone noise, and fall
back toward plain delay-and-sum when they would.

A soft mask then compares, frequency by frequency, how well the measured
wavefront fits this source against how well it fits a rival, and turns the
frequency down when the rival fits better. The mask never goes below about
5.5% and is smoothed across frequency and time to limit artefacts.

Each source has an estimated signal-to-noise ratio (SNR). It compares
the speech level with residual noise over roughly 300 ms.

### The discovery beam

Tracked sources take time to appear, and the wake word is short. So
`spatial.cpp` runs a second, independent beam whose only job is to catch a
voice that has just started.

It keeps a model of the room's noise built from audio that is 960 ms old.
A talker who has just begun is therefore not yet part of the noise, while a
television that has been on for a while is. Each of 36 directions is scored
against that noise model, and the beam points at the direction that
currently stands out most. Its output is one mono stream that suppresses
the long-running sounds and passes the newcomer.

The same scores identify up to three **growth directions** at least 40°
apart. Sound has risen in these directions over the last 350 ms compared
with the delayed background. These travel with every packet and help
`waked` decide which stream to believe.

### The raw history

Two in-memory rings retain the last three seconds on the same sample clock.
Raw requests get the original nine lanes unchanged. Steered requests and
button turns use the seven processed microphones, including any cancellation
applied during capture. Neither ring is written to disk.

## What comes out of micd

Every request is one line of JSON on the private socket. Up to twelve
clients can be connected and they all share one tinycap. A client that
reads too slowly loses its own connection and cannot hold up anyone else.

| Request | Returns |
|---|---|
| `subscribe_listener` | One fixed-size packet per hop for `waked` with the centre microphone, discovery beam, each confirmed source, IDs, angles and growth directions. |
| `subscribe_detector` | A little-endian 64-bit capture ID followed by the same listener packets. |
| `subscribe_monitor` | Passive lab tap on an existing capture. Includes raw lanes, live call mic and the system speaker reference during calls. |
| `subscribe_turn(capture_id, first, azimuth)` | Steered history from the specified sample followed by live mono PCM. A button request replaces `azimuth` with `button:true`. |
| `subscribe_source(id)` | The audio of one source. Ends if that ID goes away, and never switches to another source. |
| `subscribe_direction(azimuth, follow)` | A beam at a fixed angle, or one that follows nearby speech. |
| `subscribe_raw` | The raw nine-lane frames. |
| `subscribe_mono` | The calibrated mono stream used by the integrated microphone adapter. |
| `get_history(samples, azimuth, end)` | Up to 3 s from the history, raw or steered. |
| `hold_source(id, ms)` | Keeps an ID alive for up to 30 s. |
| `stream_sources` | A combined stream with `source_added` and `source_removed` events, raw audio and each source, with angle, SNR and held state. |

The listener packet is 3128 bytes and carries processed audio only. Raw
microphone data crosses the socket only on `subscribe_raw`, `stream_sources`, `subscribe_monitor`
and an unsteered `get_history`.

The 7776-byte lab packet starts with a listener packet. A 40-byte
little-endian header contains the 64-bit capture ID, `LEM1` magic, signed
16-bit reference delay in samples (−1 when unknown), one-byte turn and
render flags, four float SNRs, four held bytes and four reserved bytes.
It carries nine PCM16 blocks of 256 samples each. Seven are the physical
mic lanes. A turn value of 1–36 identifies the directional output for the
preceding hop, 37 gives the Action input for the current hop and zero
marks missing audio. Render flag 1 identifies the mix before applying
the reference delay. Both call blocks are zeroed outside a live call.
This tap cannot start capture or keep it open.

## How waked decides someone said "Alexa"

`waked` uses the stock openWakeWord Alexa model through ONNX Runtime. The hybrid
listener feeds the model discovery and source audio. The model produces one score for every 80 ms of audio, and each
stream keeps its own model memory so streams cannot contaminate each other.

A stream must pass all four checks to report a wake.

1. One of its last three scores is at least 0.55.
2. At least two of those three are 0.20 or higher.
3. The block with the best score contained speech-like energy.
4. It is not within 1.75 seconds of the previous wake.

Once any stream reports, `waked` waits 160 ms for the others, then names
one winner.

### Where the processor goes

Each live stream costs one model run per 80 ms. The experimental Dot
launcher selects [Priority](../../tools/micd/monitor/README.md#reading-priority).
Two workers can score separate IDs outside Discovery, each with its own
history. On the four-core Dot these workers use CPUs 2 and 3 while
Discovery uses CPU 1. A marked assistant conversation pauses all three
until the microphone reports that the stream has closed.

```mermaid
flowchart LR
  D["Discovery beam"] --> M1["Model on CPU 1"]
  S["Uncovered sources"] --> M2["Model on CPU 2"]
  S --> M3["Model on CPU 3"]
  M1 --> P["Pick one talker"]
  M2 --> P
  M3 --> P
```

Without Priority a single extra source is added only when two sources at least 40° apart are
both active and one of them is rising in level, preferring a source that
lines up with a growth direction. Once chosen, the extra listener stays
with that one ID for 1.28 seconds so the model hears an unbroken stretch.
If packets start to queue (eight waiting), the extra listener pauses for
400 ms and discovery keeps going. If the queue of 64 packets ever fills,
`waked` stops rather than fall behind silently.

Two other designs were measured against this one and then removed:

| Design | Listened to | Model runs per second of audio | On the Dot |
|---|---|---:|---|
| Discovery alone | The discovery beam | 12.4 | Kept up, heard fewer wakes |
| **Hybrid** | Discovery, plus one source when needed | 22.8 | Keeps up |
| Full | Every stream, plus replays of the history | 66.2 | Queue overflowed after about 1.8 s |

Model-run and Dot figures are from `eval/PAIRED.md`.

### Naming the talker

```mermaid
sequenceDiagram
  participant A as micd
  participant W as waked
  participant G as LibreEcho agent
  participant R as ringd
  A->>W: packet (discovery, sources, growth)
  Note over W: A stream passes the wake rule
  A->>W: packets for 160 ms more
  Note over W: Choose the winner:<br/>discovery, else the best isolated source
  opt Source ID known
    W->>A: hold_source(id, 5 s)
    A-->>W: held
  end
  W->>G: wake_detected (source, angle, score)
  W->>R: flash the whole ring
  loop next 5 seconds
    A->>W: packet
    W->>G: selected source if available, else centre
    W->>R: directions and selected slot
  end
  Note over W,G: Afterwards, or if the ID is lost:<br/>centre microphone again
```

The listener first checks the discovery beam, then the qualifying isolated peaks. A
discovery detection gets a source ID only when exactly one tracked source
lies within 20° of its bearing. Otherwise the wake is reported with an
angle and no ID.

Growth directions never decide a wake. They steer which source the extra
listener follows, and the event records which growth rank the winner's
bearing matches. Rising sound without a model detection can never cause a
wake.

Here is an example of a wake event on standard output.

```json
{"type":"wake","sample":62720,"emitted_sample":64000,"path":"spatial",
 "source_id":2,"azimuth_deg":310,"confidence":0.991496,"growth_rank":1,"held":true}
```

`path` says which stream won: `spatial` for the discovery beam or `source`
for the extra source. An unknown source ID is `null` on standard output
and `0` in `wake_detected` on the agent socket. Every wake has an angle.

## agentd conversation audio

Build the standard agent with `make build/libreecho-agentd`. The
[C++17 session loop](../../src/adapter/agent_session.cpp) runs in its
capture worker. The hybrid listener's subscription reply supplies the
private tracking socket. This replaces the speech-recognition path for
that connection. The existing control API remains available. There is
no second agent process or feature switch.

1. Hybrid `waked` reads the capture ID from `subscribe_detector`. Each wake
   carries that ID, the trigger and delivery samples, angle and optional
   source ID. Build tracking `micd` and hybrid `waked` together.
2. The agent requests `subscribe_turn` from 160 ms before the trigger.
   A missing source ID is fine. An acoustic wake without a valid angle
   is rejected. An Action press requests the calibrated centre mic from
   the press onward. A second press ends listening.
3. `micd` checks the capture ID and three-second history boundary. It
   queues the steered history, then follows the selected bearing. The
   first spatial output overlaps the history by one 16 ms hop, so it
   is discarded. The stream stays directional beyond the old five-second
   hold. A new bearing needs a sustained peak within 30° of the current
   direction across the full search. A loud speaker elsewhere cannot
   pull the beam around a step at a time by winning a local search.
   Directional tracking cannot guarantee speaker identity.
4. The first complete frame triggers two short cyan flashes through
   `ledd` when no directional ring is configured. With `--ring`, the
   listener sets `call_ring` on the wake event. The agent marks its
   `subscribe_turn` request with `"call":true` and leaves feedback to
   `ringd`. Without a device key the agent consumes PCM locally and
   reports sample counts. Silent frames count as live capture. The session loop does
   no local voice activity detection. A 120-second cap, 1.2 seconds
   without a complete frame, mute or socket loss ends the turn. A new
   capture rejects outstanding requests from the old sample clock.

Run `python3 -B tests/test_tracking_agent.py` from the repository root
for a paced three-daemon test with simulated hardware and classifier.

### GPT-Live WebRTC

The first complete frame starts a single-use C++ media worker when a device
key is present. The listener must advertise `call_ring`. This checks the
configuration only. It cannot confirm that the physical LEDs are lit.
The worker has no microphone device access through the agent protocol.
It receives only the selected PCM stream over a private socket. Mute,
Action, lost capture and shutdown terminate the worker even during DNS,
HTTPS or playback. The agent clears its queue before returning to idle.
Samples already handed to the system playback FIFO may still drain.

The worker exchanges an Opus send/receive offer via
[GPT-Live WebRTC](https://developers.openai.com/api/docs/guides/voice-webrtc)
using `POST /v1/live/sessions`, model `gpt-live-1.2` and `store: false`.
The capture queue holds at most six seconds including history. If setup
exceeds this limit the agent discards the call. After setup it sends
20 ms Opus frames at a target 48 kbit/s, including silence, with 960 RTP
ticks per packet. The parent polls the worker socket alongside microphone
and wake events. Once the HTTPS answer arrives, a worker supporting local
preparation sends `P`. The parent hands off all complete buffered frames
in one nonblocking batch where possible. During ICE and DTLS the worker
can encode up to 128 packets (2.56 s) without transmitting anything.
It leaves excess speech in the bounded PCM path, and the six-second
startup limit still includes the audio being prepared.

Once the encrypted audio track opens the worker signals `R`. The parent
checks Action and capture hangup first. If the call is still active it
releases prepared speech with a `G` datagram containing the number
of complete frames captured so far. This travels in the reverse direction
on the private reporting socket. Without that socket or with an older
worker, PCM handoff waits for `R`. The worker drains the prepared
packets in order and services incoming media and events between outgoing
frames. It preserves the original sample clock and keeps partial frames
for the next capture hop. The event channel may open later.
Steady-state sending follows capture. The parent retries
partial or temporarily blocked sends for up to 500 ms per frame while
continuing to handle mute and Action.

Returned Opus is decoded at 48 kHz and duplicated onto the stereo
`audiod` system bus. In-order packets go straight to the decoder.
A sequence gap of up to three packets allows 25 ms for reordering. The
worker uses [Opus repair or concealment](https://opus-codec.org/docs/opus_api-1.5/group__opus__decoder.html)
for up to 60 ms of missing audio on the [RTP clock](https://www.rfc-editor.org/rfc/rfc7587.html).
A timestamp gap alone does not count as loss.

A separate playback thread primes the cold speaker with up to 140 ms
of silence during negotiation. The Dot can drain multiple 2048-frame
periods (about 43 ms each) in quick succession while starting up.
The writer stays open through handoff. During
priming only, the worker keeps one packet of decoded digital silence
(within one least significant bit of zero) in addition to the FIFO.
During playback the writer watches the pipe when the queue is empty.
When less than one render period remains, a nonempty pipe gets an 8 ms
grace period for the next packet. If needed, the writer adds 10 ms at a
time with a 2 ms fade at the gap boundaries. This keeps the Dot from shutting
down the amplifier during a network delay. Once the pipe has recovered
its 140 ms reserve, the worker can reclaim the added time from decoded
digital silence only. With an extra full block in the FIFO it also removes
digital silence to recover from competing writes such as button cues.
`trimmed_ms` may therefore exceed `padded_ms`. This protection requires a FIFO with
reliable queue depth and room for at least two periods.

If the bus stalls, the worker keeps reading the microphone. The normal
playback queue holds 320 ms. When other writers add bytes to a moving
pipe, it can temporarily retain up to 320 ms more, limited to the
observed displacement. It stops growing beyond the usual bound after
100 ms without progress. A pause allows playback to catch up without
cutting speech or changing pitch. `primed_ms` counts redundant
startup silence. `skipped_ms` counts actual playback queue overflow.
`fifo_ms` reports pipe depth after the last write. `low_ms` and
`fifo_empty` sample the depth before writes. An empty pipe can still
have data in the renderer and amplifier buffers.
The first write timestamp measures handoff to the bus. Physical playback
can occur later.

The `oai-events` channel receives lifecycle and transcript delta events. GPT-Live's
[speech standby](https://developers.openai.com/api/docs/guides/live-conversations#managing-idle-sessions)
handles turn-taking. Allow 20 seconds for the first resume or input or
output transcript delta. An active call can begin without a resume event.
Only the event type drives standby. A separate nonblocking Unix datagram
socket sends transcript fragments and media counters to the parent. A slow
reader cannot backpressure the microphone or lifecycle messages.
After a 20-second server idle timeout, `session.paused` starts a drain
window. A resume or new speech cancels the pending close, even while a
speaker write is blocked. The worker accepts late audio for up to 1.5
seconds, then discards continuing silence while the remaining playback
drains. It keeps processing microphone and control events throughout. There is no
per-turn commit, local speech gate or WebSocket fallback.

#### Delegated questions

GPT-Live can [delegate to the client](https://developers.openai.com/api/docs/guides/live-delegation?delegation-mode=client).
A request contains an ID and a position on the Live clock. The Dot
keeps up to eight turns in the current call. It waits for the question
to settle, includes only whole recent turns through the latest caller
speech and drops clipped questions. An outgoing request never includes
recordings, remote IDs, previous calls or the archive.

A separate thread sends hard questions to `gpt-6.1-terra` through
`POST /v1/responses` with storage off, no tools and a 6.5 second timeout.
The same private curl pipes, verified certificates and service credential
as session setup are used. The key needs Responses write access for
these questions. A short plain-text answer is sent over the existing
WebRTC data channel with the original delegation ID. Only
`session.commentary.append` is allowed from the client.

Each caller delta advances the transcript revision. Agentd drains queued
corrections before returning an answer, cancels the old HTTP request
when superseded, and rejects repeated IDs. The final two contiguous
200 ms transcript blocks can straddle the Live timestamp. A delayed tail
can complete a pending question during the 400 ms settling window.
When a marker arrives first, the Dot waits up to 1.2 seconds for matching
speech. A marker more than 1.2 seconds beyond the last caller block or
more than 400 ms after an intervening reply needs fresh caller text.
A missing fragment invalidates that turn for actions. Fresh speech
after the settling window needs a new delegation. Up to 32 requests can be
handled in one call. The monitor shows a local request number, model
start and completion, cancellation, submission, and acknowledgement.
An acknowledgement confirms receipt by Live. It does not prove playback.

#### Device lookups

The service owner selects voice capabilities in `/data/libreecho/agentd/tools`,
a single private line of comma-separated permissions, owned by the service,
mode 0600. For example, to enable all four read-only lookups, use

```text
timers.read,alarms.read,volume.read,radio.read
```

Missing, unreadable, linked or malformed files leave only conversation and
delegated question answering available. Restart the call after changing
the list. The worker checks access again after classification and before
contacting a service. The Mac monitor cannot grant these permissions.

When capabilities are configured, a delegated request goes to the
[Decisions API](https://developers.openai.com/api/docs/guides/decisions)
using the service key with Decisions write permission. A fixed predicate
per enabled operation runs against the current caller's transcript.
For a borderline read or one strong read with a weaker alternative,
a second Decisions check can confirm just that lookup. Two strong
matches, conflicting actions, missing fields and duplicate names
cannot invoke a service. General questions use the answering model.

The worker connects only to the local sockets selected by agentd. It uses
`timerd.next` with an explicit countdown or alarm kind, `audiod.status`
for speaker volume and `radiod.status` for playback. The worker constructs
a short answer from verified fields. It never forwards timer labels, stream
URLs, credentials or service error text. An unavailable service cannot be
interpreted as zero timers.

#### Changes to device state

Add only the permissions needed for this Dot to the same line. With no
permissions file, all device features are off. During an active call, people
the Dot hears can request the enabled actions. Voice detection does not
authenticate a person.

| Permission | Supported request | Limits |
| --- | --- | --- |
| `timers.write` | Start or cancel a countdown | One whole number from 1 to 120 in seconds, minutes or hours |
| `alarms.write` | Set or cancel a one-time alarm | A clear local time, next occurrence, today or tomorrow |
| `radio.write` | Pause, resume or stop the radio | Controls an existing stream |
| `lights.write` | Turn one configured Home Assistant light on or off | Requires the private configuration below |

Cancellation needs exactly one pending, non-repeating item of the requested
kind. A second item, including one already ringing, makes it ambiguous.
Timers and alarms are separate. The worker uses the same time zone as
`timerd` and rejects a missing clock configuration or a past alarm. It
never calls a bulk cancellation command.

The first Decisions request classifies only recent caller speech. A second
request checks the particular action, whether it was withdrawn and the
allowed arguments. Ambiguous, compound and unsupported instructions do
not reach the device. Service commands are fixed in code. The worker
waits at least 1.1 seconds after the latest transcript fragment before
preparing a change. It checks permissions and drains corrections again
immediately before dispatch. After handoff, an interruption cannot retract
the command. If a write was interrupted or its result
is uncertain, the rest of the call stays read-only. Check the current
state before starting a new call to request another change.

Before dispatch the worker syncs a private 160-byte receipt in
`/data/libreecho/agentd/operations`. It contains hashes of the call and
request identity and the typed proposal, plus time and target fields.
It omits transcript text, secrets and audio. There are at most 512 slots.
Full journals can reuse a slot only after a day. Unreadable or inconsistent
receipts block the write. A duplicate request with matching arguments
can check state again. It cannot resend the action.

A countdown or alarm gets a `Voice` label with a short operation identifier.
The worker checks the service's own state, including this label and the
expected time. It checks radio and light state after a change as well. An
unconfirmed result stays uncertain even if the command was acknowledged.
The conversation event log distinguishes dispatch, verified results,
reconciliation after a missing reply, and unresolved outcomes.

##### Optional Home Assistant lights

Leave this disconnected unless the service should control specific lights.
Keep `home.json` and `home.token` beside `tools`, owned by the service
with mode 0600 inside a mode 0700 directory. Use the device's trusted HTTPS
certificate chain. The example below uses a placeholder host.

```json
{
  "origin": "https://ha.example:8123",
  "lights": [{"alias": "desk lamp", "entity": "light.desk"}]
}
```

Put a dedicated Home Assistant access token alone in `home.token`. Keep
the token and configuration off the public repository. These files are
separate from the OpenAI credential. Use up to eight unique short aliases
and individual `light.*` entities. Aliases are included in the Decisions
choices for a light request. The server address, token and entity IDs stay
local to the integration.

The [Home Assistant REST API](https://developers.home-assistant.io/docs/api/rest/)
provides state checks and the two fixed light services. The worker rechecks
the configured origin, alias and entity before every request. It cannot
accept a URL, service name, credentials or a target ID from model output.

#### Call diagnostics

The private agent socket accepts `conversation` for the latest summary.
The last 20 ended summaries persist in `conversations.jsonl` (mode 0600).
They include the local capture clock, trigger and emission samples, setup
and queue timings, speaker changes, media counters and stop reason.
The file has no words, audio, credentials or remote IDs. Worker telemetry
is sampled every 250 ms and may lag an abrupt stop by one sample interval.

Worker timers start at the media process. `offer_ms` and `exchange_ms` are
durations for local preparation and HTTPS respectively. `ice_ms` marks
the first ICE connection. `track_ms` and `events_ms` mark when the
media track and event channel opened. The parent's `ready_ms` includes
worker launch. `prepared_ms` counts audio already encoded at track open.
`batch_ms` reports the duration of the whole frames buffered when the
parent released the call, including any still queued in the parent.
`batch_send_ms` measures the handoff to the local WebRTC library from
track open, including the wait for the parent. It cannot confirm remote
delivery. The longest observed pause between incoming packets is
`longest_gap_ms`.

`conversation_transcript` reads an in-memory cache of four calls,
each limited to 1536 fragments or 60 KiB of encoded rows. Request
`started_ms`, `capture_id`, `trigger_sample` and a zero-based `cursor` as
integers. Replies use a decimal string for the capture ID to preserve
precision in browsers. Follow `next` up to `count`. Each row is
`[U or A, start_ms, end_ms, received_ms, text]`. The first two times
are positions on the [Live session timeline](https://developers.openai.com/api/reference/resources/live/sideband-websocket)
or −1 if unavailable. Receipt uses the Dot's call clock. Neither is a
measurement of when sound leaves the speaker. Missing, oversized or
undeliverable text increments a drop counter. Restarting the agent clears
the cache. Set `events:true` on the same request for an independent cursor
of [milliseconds, event type, value] rows, with the same bounds. Raw
network event bodies, credentials and remote IDs stay out of diagnostics.

On a completed marked call, agentd writes a separate private JSON file under
`conversations.jsonl.d/`, together with a stereo PCM16 WAV for a connected
call. The WAV begins at the emission sample. The left channel is the call
mic. The right channel comes from the passive `subscribe_render` mixer tap
bound to the same capture ID and start sample. Missing reference periods
stay silent. Mute or capture loss discards the audio. Files are committed
after stream teardown. The private USB monitor verifies the Mac copy before
removing only the corresponding WAV. See the [archive and retention
rules](../../tools/micd/monitor/README.md#conversations-and-usb-transfer).

The private `call_debug` request accepts only `wake` (0 follow nearby, 1
hold, 2 center) and `action` (0 center, 1 discovery) during existing capture.
The default is zero for both. A 12-second monotonic lease covers non-default
choices. Only the marked turn is affected. Every mode uses one hop of
lookahead to prevent gaps on a switch. Byte 3164 in LEM1 distinguishes
legacy timing (0), follow (1), hold (2), center (3) and discovery (4).

Keep a single raw device key in `/data/libreecho/agentd/openai.key`
under a service-private directory. The file must be owned by the service
user, mode 0600, with one link. Replace it atomically to rotate it or
remove it to disable future connections. End any current call first.
The key is read afresh by each worker. Never package it or pass it on
the command line. The worker reuses the provider HTTP helper and the
executable selected by `agentd --curl`. The helper passes the bearer header
through a private config pipe and the offer through stdin. It uses
`LE_AGENT_CA_BUNDLE` for trust and a 4.5-second request deadline.
Cancelling the call stops the worker and any outstanding curl process.

On the Dot, parsing a full PEM bundle for each HTTPS connection can cost
more than 150 ms. For a deployment using curl with OpenSSL, stage an
[indexed certificate directory](https://curl.se/docs/manpage.html#--capath)
from the exact public CA file installed in the assistant payload. Run
this on the build host with OpenSSL and `sha256sum` available.

```sh
sh tools/agent-ca-index stage "$bundle" "$stage/issuer-index"
install -m 0700 tools/agent-ca-index "$stage/agent-ca-index"
```

Keep the index and its checksums under the same ownership, permissions
and integrity checks as the worker. In the deployed launcher, set `dir`
to the absolute service directory and wrap the existing worker command.

```sh
exec /bin/sh "$dir/agent-ca-index" run "$dir/issuer-index" "$dir/worker" "$@"
```

The launcher checks the active `LE_AGENT_CA_BUNDLE` and all indexed files
on every call before selecting `capath`. With a new owner CA, a rotated
bundle, missing tools or a stale index, the original file still supplies
trust. Hostname and certificate verification stay enabled. No connection
is held open between calls.

#### Build and verify

Use CMake, OpenSSL and Opus development files for the build
target. Stage libdatachannel with media enabled. For a native Linux build
with Opus in the system paths, run the following from the UI root.

```sh
prefix="$PWD/build/rtc/install"
git clone --branch v0.24.0 --depth 1 --recurse-submodules --shallow-submodules \
    https://github.com/paullouisageneau/libdatachannel.git build/rtc/libdatachannel
test "$(git -C build/rtc/libdatachannel rev-parse HEAD)" = 8c31097ea78f051e857d0aa1b2f6efb26cd12b7e || exit 1
cmake -S build/rtc/libdatachannel -B build/rtc/obj -DNO_WEBSOCKET=ON \
    -DNO_EXAMPLES=ON -DNO_TESTS=ON -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build build/rtc/obj --target install -j4
export AGENT_RTC_CPPFLAGS="-I$prefix/include"
export LDFLAGS="-L$prefix/lib -Wl,-rpath,$prefix/lib"
make agent-webrtc test-agent-webrtc
sh tests/test_agent_live.sh
```

The loopback test replaces HTTPS with a local peer and uses synthetic
audio. The action checks launch an isolated timer service, drop a reply
and verify a corrected request against its state. All radio and Home
Assistant changes use fixtures. No test needs an API key.
For a target build, use ARM libraries,
set `AGENT_RTC_LIBS` for the target linker and omit the host rpath.
`make install-agent-webrtc DESTDIR=...` stages both binaries inside
the assistant payload. Include their runtime libraries separately.
Hardware acceptance still needs an authenticated call, follow-on speech
without another wake, LED verification, idle close and physical mute.

## Compatibility with the stock listener

`waked` can also serve LibreEcho's existing
`/run/libreecho/wakeword.sock`, so the installed agent connects to it
without changes. It answers `status`, `subscribe`, `listen` and
`stream_audio`, and sends `wake_detected` events carrying the source ID and
angle.

The compatibility `stream_audio` feed for older clients uses the centre microphone until a wake
with a known source, then that source's cleaned-up stream for five seconds,
then the centre again. It never switches to a different speaker who happens
to take over the same slot. On mute the audio clients are disconnected so
no turn can span a privacy break, and on unmute the detector and sample
clock start fresh.

The [hybrid listener limitations](../../tools/micd/README.md#stock-features-missing-from-the-hybrid-listener)
include nearest-device arbitration, clap and smoke alarm detection, and
wake-word selection and sensitivity.

## The LED ring

`waked` sends `ringd` the tracked bearings and the slot selected for
command audio about every 48 ms, plus updates on focus changes, changes in
track count and wake events. These messages contain no audio.

- While idle, empty directions are pale blue at 70%. Tracked sources are
  red at 100%. A wake flashes green for up to 200 ms. The legacy stream
  highlights its selected source for up to five seconds.
- During a conversation the background is yellow. Green follows the live
  microphone beam, including when the wake has no source ID. Other sources
  are red. An Action start uses the centre microphone and has no green target.
  The call display takes precedence over wake flashes and legacy focus.
- `micd` includes the call bearing in each listener packet while the marked
  stream is open. Closing it restores the idle display. Muting releases the ring.

`ringd` submits RGB frames to `ledd` through `/run/libreecho/led.sock`.
Brightness is relative to the lower of the global and listening limits.
The display yields to system patterns, the volume meter, sleep lights and
music. Updates expire after 250 ms.

## Running on the Dot

The optional [service launcher](../../tools/micd/service/run) runs under
LibreEcho's local supervisor on a second-generation Dot. It checks the
target, software revision, services, binaries and model checksums before
switching to the experimental profile. The supervisor runs the microphone
service with a private tracking socket, the hybrid wake listener and the
directional display alongside the RGB-capable LED service.

The [rollback instructions](../../tools/micd/README.md#installation-layout-and-rollback)
explain how to stop the profile and restore the installed services.
The launcher leaves the installed binaries in place.

## Record and replay

The same DSP runs offline so a change can be judged on identical input.
The lab command `micd record` captures up to 30 seconds. `micd replay`
reprocesses a saved capture. Both write a new folder with the raw capture, the array map,
an analysis file, WAVs of the microphone mix, delay-and-sum, each source
and the selected target, and a self-contained `index.html` viewer with gain
patterns at 500 Hz to 4 kHz.

Offline, a wake can be marked by time (`--wake seconds[:degrees]`) or found
with a simple template matcher (`--keyword word.wav`). Both exist only in
record and replay. Live serving ignores them and leaves detection to
`waked`.

## Numbers worth remembering

| Quantity | Value |
|---|---|
| Sample rate, hop, window | 16 kHz, 16 ms, 32 ms |
| Microphones | 6 on a 36 mm ring plus 1 centre |
| Direction grid, tracked sources | 5° steps, 500 Hz to 4 kHz |
| Direction grid, discovery beam | 10° steps, 125 Hz to 6 kHz |
| Tracked sources at once | 3 |
| Track confirmed after | 3 hops (48 ms) |
| Confirmed track lifetime after silence | about 3 s, unless held or replaced |
| Longest hold per request | 30 s |
| Discovery noise model lag | 960 ms |
| Raw history | 3 s, in memory only |
| Model block | 80 ms |
| Wake rule | peak ≥ 0.55, two of three ≥ 0.20, speech present |
| Wait before deciding | 160 ms |
| Gap between wakes | 1.75 s |
| Hold and command audio after a wake | 5 s |

## What has been measured

The prototype results from [`eval/PAIRED.md`](../../tools/micd/eval/PAIRED.md)
cover 232 simulated recordings (128 with the wake word, 104 without)
replayed on a Mac. The integrated services have separate validation
requirements.

| Listener | Heard of 128 | Aimed right | Command routed | Controls triggered of 104 |
|---|---:|---:|---:|---:|
| Stock LibreEcho 0.14.7 | 12 | n/a | n/a | 1 |
| Discovery alone (removed) | 51 | 51 | 45 | 2 |
| Hybrid | 64 | 58 | 52 | 2 |
| Full (removed) | 61 | 55 | 49 | 5 |

- **Simulated rooms on a Mac.** The table above. Voices are synthetic and
  several scenes reuse voices and phrases. Half the wake attempts still go
  unheard by the hybrid listener. These are development results and do not
  estimate accuracy in a home.
- **Timing on a real Dot.** `eval/PAIRED.md` reports hybrid and discovery
  alone keeping up with paced input and the full listener overflowing its
  queue. Those runs replayed test audio without triggering the agent or
  playback.
- **Not yet shown.** Live speech in a real room, behaviour during playback,
  and the microphone lane map on the Dot.

## Limits

- Residual echo can trigger a wake, especially while the filters adapt
  or when the speaker reference drops out.
- Nothing decides whether a voice is a person or a television. A TV that
  says the word can win.
- Sources closer than about 40° blur together, and crossing sources can
  swap IDs. A hold keeps an ID alive, including a wrong one.
- Array geometry for the Dot is provisional.
- Array processing changes the audio reaching the wake model. That model
  still misses many wake attempts in the simulated rooms.

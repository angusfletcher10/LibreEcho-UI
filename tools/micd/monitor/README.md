# Dot Monitor

A Mac browser console for the [hybrid Dot listener](../README.md#run-as-the-dot-listener).
It attaches over USB to the existing audio session and leaves wake detection running.
The monitor connects to the private `ears.sock` from tracking-enabled
`libreecho-micd` for sources and raw audio, and to `wakeword.sock` for
events and the agent feed. It does not open another capture device or
change the mix on `mic.sock`.

## Start

Connect a single second-generation Dot with its USB data cable. The hybrid
listener must be running, the microphone unmuted and USB debugging available.
The Mac needs Python 3.10 or newer, Android platform tools (`adb`) and a recent
Chrome or Safari. Local detector scores use the optional host build below.

Double-click **Start Dot Monitor.command** or, from `tools/micd`, run

```sh
python3 -B monitor --open
```

The default address is [127.0.0.1:8765](http://127.0.0.1:8765/). The launcher
uses a free port. The server exits after two hours. Use `--minutes 30` to change
that limit or Ctrl+C in Terminal to stop it early. For synthetic tones and
moving test sources without a device, run

```sh
python3 -B monitor --demo --port 0 --open
```

## Inspect the hybrid Alexa detector

The **waked** panel in Timeline runs the current C detector on your Mac.
It uses the same listener packets as the Dot, including source IDs, bearings,
growth ranks and the one-hop delay on Discovery. The helper has no connection
to the agent or LEDs and cannot request a source hold.

For live scores, use the [host runtime and three ONNX models](../eval/ALEXA.md#reproduce-on-an-apple-silicon-mac)
under `tools/micd/build/ort` and `tools/micd/build/oww`. From `tools/micd` run

```sh
make wake-trace
python3 -B monitor --open
```

Rebuild after changing the detector. The launcher also picks up the built
helper. Override `ORT_INCLUDE` at build time or set `ORT_LIB` and `MODELS`
in the monitor environment for other host installations. If the helper is
missing or stops responding, audio and Dot events continue. Demo mode uses
simulated scores and events, including a near miss before the first wake.

1. Click the score plot to pause, then step by **−80 ms** or **+80 ms**.
   Each step spans five microphone frames. Zoom, replay and loops use the
   same time axis as the waveform. Select a score to monitor that stream.
2. Mint follows Discovery. The second line uses the color of the isolated
   source that the selected policy scored.
   A gap means no score for that stream. The first five scores after a
   fresh classifier start are zero during warm-up.
3. Check each stream separately. The last three scores must include two
   at or above 0.20 and a peak of at least 0.55 with speech at that peak.
   Scores are uncalibrated. Purple shading shows the 160 ms comparison
   window. Discovery takes priority when both streams qualify.
4. **Last local wake** jumps to the scoring block that resolved the decision.
   The purple line marks emission one 16 ms hop after that block boundary.
   Cooldown runs for 1.75 s from the winning peak.
5. **Last wake** and amber diamonds on the waveform use the Dot's events.
   The marker shows the reported peak time, assignment and score when
   available. A button press has no Alexa score.

The Mac starts with fresh history when it attaches and cannot see the
device's inference queue. Under load the Dot can pause the isolated
classifier. A local result can differ from the Dot's actual decision and
never changes a wake badge or the agent feed.

## Compare the two listening policies

**Priority** is the default Mac experiment. **Current** replays the
[installed hybrid algorithm](../README.md#live-signal-path). Switch at any
playhead position to compare scores and local decisions on identical audio.
Both always listen to Discovery. The Dot continues using its own policy.

Each **continuous score** comes from an independent Alexa model history
for one ID. Click to hear that stream. Each row shows the angle from
Discovery, the direction penalty and the source's status under Priority.
The reference model scores never affect selection or trigger a wake.

- **Covered** means within 20° of the reported Discovery bearing, including
  across 0°. A single active source outside this window is eligible.
- **Quiet** means the source has yet to reach −80 dBFS (3.2768 RMS on the
  PCM16 scale) or has fallen below it for five consecutive 80 ms blocks.
  Each block at or above the threshold adds 80 ms to the direction's history
  within ±10°.
  Quiet time subtracts at the same rate. A direction keeps its history
  across ID changes, up to 30 seconds. The weight is
  `1 / (1 + 0.3 × active seconds)`. This gives a 75% penalty at 10 seconds
  and 90% at 30 seconds. It does not identify a TV or a person.
- **Waiting** earns priority each eligible turn. A rise in power over the
  moving background boosts the weight up to 2×. The highest weighted wait
  wins. A score of at least 0.20 reserves the next two blocks on that
  source, provided it remains eligible. Further qualifying scores renew it.
- **Selected** processes up to five buffered blocks and the current block
  in order. Each ID has separate audio, speech and classifier history.
  Covered and quiet blocks can supply context during catch-up but cannot
  vote. After overflow the display reports expired blocks and the model
  restarts on the remaining contiguous audio. Lost IDs discard their audio.

The block count shows isolated model calls on that turn. Two alternating
active sources can require two calls every 80 ms, even though only one
source is selected per turn. This experiment measures selection and missed
audio on the Mac. It does not establish real-time capacity on the Dot.

## Listen and compare

1. Choose headphones under **Control Center → Sound** on the Mac. Begin at
   low volume. No audio plays until you select **Listen**. The gain slider
   adjusts the local monitor only.
2. Click a point on the map or a row in **Streams**. Discovery is the
   background-suppressed beam. Center mic is the calibrated reference.
   Agent feed is the indexed mono audio offered to LibreEcho. Numbered
   sources are isolated tracks, not identified people. RMS is the current
   level in dBFS. SNR is the Dot's estimate.
3. Choose **Raw mics** for the six outer microphones and the center mic
   before calibration. UI mic 1 corresponds to lane 0. Bearings increase
   clockwise from the configured array zero. Radius doesn't measure distance.
4. Drag or click the timeline, then switch sources at that instant. The
   waveform shows the selected stream over a gray center reference. Thin
   colored bars mark when each source was tracked. Click a bar to revisit
   a source that has disappeared. Amber diamonds mark wake or button events.
   Click one to start about a second before the event.
5. Press Space to play or pause, M to mute and L to return to live.
   An absent track stays silent even if the array has reassigned its slot.

## Inspect a moment

**Pause view** holds the map, meters and playhead and pauses headphone
audio. Capture continues. The last minute rolls forward, so an older
moment will eventually leave the buffer. **Go live** returns to the feed.

**Stop capture** closes this tab’s subscription and holds up to 60 seconds
of synchronized audio, directions and wake events in memory. It also pauses
playback wherever you were looking. Other tabs and the Dot keep running.
Switch streams, turn on beam patterns or click a wake marker to inspect
the same recording. **Replay** plays from the beginning when at the end.

| Control | Effect |
| --- | --- |
| ← or → | Pause and step back or forward 100 ms |
| Shift + ← or → | Skip five seconds |
| Home / End | Jump to the oldest or newest sample |
| Space | Play or pause headphone audio |

The clock shows elapsed time since the capture began. Each step moves
1,600 samples at 16 kHz, clamped to the available audio. Map and level
readings come from the 16 ms frame containing the playhead.

**New capture** asks before replacing the held recording. The power button,
refreshing or closing the tab clears it. Nothing is saved to disk.

## Compare a loop across streams

1. Press **Stop capture** to keep a passage for as long as this tab stays
   open. During live capture the footer counts down to the oldest selected
   sample rolling out of the buffer. At that point the loop clears and
   playback pauses.
2. Use **+** and **−** to zoom around the playhead, down to a 100 ms view.
   Drag the narrow overview strip below the waveform to navigate. **Fit**
   or the 0 key restores the full timeline. At high zoom the waveform shows
   levels calculated from samples inside each bar.
3. Click **Select loop** and drag in either direction across the waveform.
   Shift-drag is a shortcut. Drag either mint edge to refine the range and
   choose **Zoom to loop** to see it up close. The minimum loop is 50 ms.
4. Press **Play**, then choose other streams or raw microphones. The same
   interval repeats and the playhead keeps its position when you switch.
   Use Home to hear the beginning again. **Clear loop** or Esc releases it.
5. Set **Speed** to 0.75×, 0.5× or 0.25× to slow the audio, directions and
   meters together. Pitch drops with playback speed. Selecting a slower
   speed while live rewinds up to five seconds. **Go live** clears the
   loop and returns to 1×. Capture always runs at the original rate.

## Which stream reached the assistant?

**Agent feed** is the mic audio the Dot offers to the assistant. It does
not contain the assistant's generated replies. Changing the monitor selection
affects only your headphones.

- **→ Agent** follows the stream whose 256 samples match the agent feed
  exactly at the same time. Each 16 ms comparison checks the center and
  every current source. No badge appears for a missing, unmatched, silent
  or ambiguous feed. The normal input is the center mic.
- **Wake** and an amber diamond identify the track reported with “Alexa”
  for five seconds after detection. A hit on an isolated stream can provide
  its ID directly. Discovery assigns an ID only when exactly one track is
  within 20° of the detected bearing. The listener can still wake without
  an ID. A TV can trigger it too.
- The agent can use that track for up to five seconds after the decision.
  A missing ID means the center mic takes over. A hold helps keep the ID
  alive through pauses but cannot prove which audio the agent receives.

The labels follow the timeline through replay. Hover an amber timeline marker
for the wake assignment. Track IDs are local to a capture session and don't
identify people.

## Beam patterns

The mint arrow and **Discovery** readout always follow the bearing reported
for the displayed audio, including during replay and while monitoring other
channels. Click the readout to listen to Discovery. The wedges are direction
cues. Enable **Beam patterns** for frequency-dependent gain contours instead.

Choose 500 Hz, 1, 2, 3 or 4 kHz. Discovery is dashed mint and numbered beams
use their track colors. Point anywhere on the plot for each beam's estimated
response at that bearing. D means Discovery. Zero dB is the gain toward a
beam's assigned direction. The radial scale spans −24 to +6 dB. The numeric
readout continues down to −60 dB. Individual physical mics have no steered
pattern.

These are models of the linear stage. The Dot doesn't send its actual weights.
Source curves use the published directions and suppress other visible sources
at least 30° away. The device can also exclude stale rivals. Discovery uses
the reported smoothed bearing and reconstructs the delayed background from
the raw, uncalibrated mics. Its actual steering can move faster. The browser
stores the five background estimates with their original audio times. During
the first second or when raw audio is missing, **D ref** shows the nominal
delay-and-sum response. Neither the post-filter nor room reflections are
directly measured by these curves.

## Data and timing

The Mac binds only to 127.0.0.1. The server opens the audio subscriptions on
demand and uses the standard local ADB server on port 5037. No TCP forward,
device uploads, cloud calls or recording files are used. Other users or
programs on the Mac with access to the local server are trusted. Close all
tabs, disconnect using the power icon, or stop the server when finished.
Disconnecting clears that tab's history. A gap, hardware mute or USB loss
ends the current stream. The page retries briefly with playback off.

The 16 kHz PCM16 streams share a 256-sample clock. The monitor accounts for
one extra hop of lookahead in discovery and aligns the raw subscription
using matching PCM. A missing feed stays unavailable. Raw taps may take
a moment to align on a quiet device. USB and browser buffering add roughly
a quarter second of monitoring delay, plus output-device latency.

Run `make test` in `tools/micd` to check framing, alignment, channel isolation,
playback timing, beam estimates and local access restrictions with synthetic
input. The browser tests use Node.js in addition to the native test dependencies.

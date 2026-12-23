# Dot Monitor

A Mac browser console for the [hybrid Dot listener](../README.md#run-as-the-dot-listener).
It attaches over USB to the existing audio session and leaves wake detection running.
The monitor connects to the private `ears.sock` from tracking-enabled
`libreecho-micd` for sources and raw audio, and to `wakeword.sock` for
events, detector scores and the wake feed. It does not open another capture device or
change the mix on `mic.sock`.

## Start

Connect a single second-generation Dot with its USB data cable. The hybrid
listener must be running, the microphone unmuted and USB debugging available.
The Mac needs Python 3.10 or newer, Android platform tools (`adb`) and a recent
Chrome or Safari.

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

## Conversations and USB transfer

Open **Conversations** to review completed calls without a live microphone.
Select a call on the left. Blue marks your mic and amber marks the speaker
mix. Choose either track or both. Only pressing Play starts audio. Select
a time on the waveform to seek silently. A call without a recording shows
transcript intervals in place of the waveform. **Show events** includes
individual text fragments, stream changes, turn and session events, plus
any delegation and tool activity. Filter to one category or hide the list.
Choose **Delegation & tools** to follow one request by its number. A
proposed action is still being checked. **Sent the command** means the
service was contacted. Look for a confirmation or an uncertain result
before repeating a request. The timeline shows the same number for a
request and its outcome. The event times use the Dot clock. Transcript intervals use the Live clock,
so a playback cue may include a little of the preceding or following speech.

The monitor server automatically copies completed calls over USB to
`~/Library/Application Support/LibreEcho/Conversations/` on macOS.
On Linux it uses `$XDG_DATA_HOME/LibreEcho/Conversations/`, defaulting to
`~/.local/share/LibreEcho/Conversations/`. Each private call folder contains
`conversation.json`, SHA-256 checksums and, when available, `audio.wav`.
The 16 kHz stereo file puts the selected call mic on the left and the Dot's
speaker mix on the right. The recording starts at wake emission, so setup
audio is retained and pre-wake history is excluded. A missing speaker
reference is silent. Mute or capture loss discards the recording.

The Dot holds at most 20 pending recordings or 64 MiB, leaving at least
128 MiB free at admission. When space is low it skips new audio. It retains
the newest 20 call records plus records with audio awaiting transfer.
The Mac validates filenames, permissions, checksums, clocks and WAV format.
It syncs both files, atomically publishes the folder, reopens the results
and checks both device digests again before removing the Dot's WAV. A
failed check leaves the Dot copy in place. A completed import can be
verified again after a cable disconnect. Mac copies stay until you remove
them. Keep this folder private. Stop the server to stop transfers.
`--demo` only uses generated examples and never opens this folder.

## Debug the call microphone

Open **Debug** during a USB connection. The blue line and **Call mic** label
show the input the call actually uses. By default an Alexa wake starts at
the detected bearing and follows nearby speech. **Hold current angle**
freezes steering. **Center mic** uses a single calibrated input. Action
starts with the center mic by default because it has no wake angle.
**Discovery beam** can move across the whole array. An override selected
before a call also applies to the buffered beginning. Live changes use
a shared sample clock and expire within 12 seconds of the last renewal.
**Restore defaults** resets both immediately. A background tab cannot
renew a setting another tab has changed or reset.

Opening a link directly to **Conversations** leaves live capture disconnected.
Switch to **Live** or **Debug** to start the live feed. An existing live
session keeps running when you switch to saved calls and stops playback.

## Inspect a conversation

The gold band above the waveform shows when the assistant owned the microphone
stream. The **Conversation** panel follows the playhead, including the selected
beam at each 16 ms hop. WebRTC setup, microphone audio sent to the worker,
and current and peak queue depth come from a read-only agent socket snapshot
every 350 ms during a call. Queue depth excludes the kernel socket buffer.
An older agent may provide only the microphone indicator.

**Follow timeline** reveals words as the Dot received them. Pause or step
back to inspect a partial sentence. Select a saved call for the full text
still available. Each row has a speaker, a timestamp and the spoken
text. The display trims outer whitespace and removes stray spaces before
punctuation. **Overlap** marks overlapping transcript intervals of at least
400 ms. The two roles can speak at once. A marker alone cannot establish
that one speaker cut the other off.

Press **Play** beside **You** to hear the call mic or beside **GPT-Live**
to hear the system speaker mix. For a completed call, **Play both** replays
the exchange on the original sample clock, including interruptions and
pauses. This requires a complete text page sequence and available audio
for each message in this tab. Select a timestamp to pause on the original
track without playing sound.

The clock shows when the first text arrived. A cue includes up to 2.5 s
of lead-in for transcription or 150 ms for the speaker, and stops within
that call. Short replies may include nearby words. Audio outside this
tab’s rolling history has a disabled time. **Stop capture** holds the
current minute of audio for longer inspection. Use headphones to avoid
playing a wake word back to the Dot.

**Level voices** balances quiet microphone speech against louder replies
in conversation replay. The browser computes one gain per track from
the loudest 100 ms and the sample peak. The boost is limited to 40×
and each voice stays within 45% of full scale before the volume control.
The meter shows the browser signal after volume and limiting. System
volume, tab mute and the chosen output device still affect what you hear.
The Dot, stored samples, original stream playback and meters are unchanged.

**Audio & connection details** separates local offer preparation, HTTPS,
ICE, track open and data channel open. **Encoded before open** counts
audio the worker prepared while connecting. **Initial audio** gives
the duration of the first batch. **Batch handoff** is how long it took
to pass that audio to WebRTC after the track opened. Only the remote
peer can confirm delivery. Compare incoming loss, jitter
and packet gaps with the playback queue, speaker pipe and write retries.
**Gap fill** measures silence added to prevent the amplifier closing
when the speaker runs short. **Silence removed** shows time recovered
from digital silence, including excess caused by other audio on the
same pipe. This number can exceed the gap fill.
An empty pipe before a write is a warning. The speaker can still have
audio in its own buffers. Full-scale samples are counted before encoding.
The stop reason and write error distinguish a full worker socket from a
closed socket.

The call picker shows what started each call (Alexa or Action), its duration
and how it ended. Refresh reloads saved summaries over USB, even when
capture is off. Choose **Follow timeline** to return to
the playhead. On a provisioned Dot the agent atomically replaces the private
file `/data/libreecho/agentd/conversations.jsonl` after each call. It retains
the newest 20 summaries and up to 16 speaker changes per call. The summaries
contain timing, trigger, direction, counters and status only. They persist
across restarts and contain no audio, words, credentials or server IDs.

The live panel pages the last four calls from memory over the private agent
socket. Each request names the exact call and capture clock. Older calls can
load from the Mac archive. Browser requests for saved entries, events and
recordings use the same loopback and origin checks as the audio feed and
disable HTTP caching. The live tab retains four transcripts. Stopping capture
holds received words for replay. Disconnecting clears its rolling buffer.
Older firmware may provide only speaker changes or the microphone band.

### How the transcript works

The browser's `Conversation` object keeps its summary, immutable fragment
rows and a message view at the current playhead. The call ID combines
wall-clock start, capture ID and trigger sample. The capture ID remains
a decimal string so a 64-bit ID never loses precision. A final read
reconciles each observed call with the saved summary even when a shorter
call ends between polls. Only the matching call can extend its cursor.

[GPT-Live events](https://developers.openai.com/api/reference/resources/live/sideband-websocket)
carry input and output deltas. The viewer joins each side in delivery
order, preserving punctuation, whitespace, repeated words and Unicode.
A pause over 1.5 s or an intervening complete reply starts another
message. Briefly interleaved chunks can continue their own speaker's
sentence. These boundaries are estimates. The grouping is reversible
because the original fragments stay separate.

[LiveKit's chat context](https://docs.livekit.io/agents/logic/chat-context/)
and [session reports](https://docs.livekit.io/testing/observability/data/)
informed the separation of messages from transport metrics.
[Pipecat's handling of spoken text](https://docs.pipecat.ai/pipecat/learn/text-to-speech)
also informed the distinction between transcript time and playout.
The viewer runs locally without either framework.

## Inspect the Dot’s wake detector

The **waked** panel in Timeline displays the policy running on the Dot.
It subscribes to `subscribe_trace` on `wakeword.sock`. The Mac runs no
detectors and needs no ONNX runtime or model files. Older listeners still
provide audio and wake events without scores. Demo mode uses scripted data.

Wake scoring pauses during an assistant conversation when `agentd`
requests a conversation stream and `micd` marks its listener packets
with the active `call` value. Older microphone services leave that byte
zero and scoring continues. Audio and direction updates continue during
a pause. Closing the conversation starts fresh detection on the next
80 ms boundary. Opening the monitor alone never pauses scoring.

Click the plot to pause, then step by **−80 ms** or **+80 ms**. Mint follows
Discovery. Up to two additional lines follow isolated sources in their
track colors. Select any score readout to hear its audio. Scores arrive
asynchronously and are aligned to their original audio by sample index.
**Score age** shows how far the latest available result is from the live
playhead, including time between updates and transport delays. A gap
means there was no score for that stream. A fresh model reports zero for
five blocks.

A wake needs two scores at or above 0.20 in the same stream’s last three
blocks, with a peak of at least 0.55 and speech at that peak. Scores are
uncalibrated. Purple shading shows the 160 ms comparison window. Discovery
wins a tie. **Last decision** jumps to the block where the Dot resolved the
wake. **Last wake** and amber diamonds show the reported peak time and
source assignment. A button press has no Alexa score.

### Reading Priority

With `waked --priority`, two workers can score isolated sources alongside
Discovery. On Linux, when cores 1, 2 and 3 are available, the listener
automatically pins Discovery and the two workers to those respective
cores. The monitor only displays the results.

The Dot reports each tracked ID’s angle from Discovery and direction
penalty. A direction accrues 80 ms of activity for each block at or above
−80 dBFS within ±10°. Quiet time subtracts at the same rate. The weight is
`1 / (1 + 0.3 × active seconds)`, giving a 75% penalty at 10 seconds and
90% at 30 seconds. This history survives ID changes. It cannot identify a TV.

- **Covered** means within 20° of Discovery, including across 0°.
- **Quiet** means below −80 dBFS (3.2768 RMS on the PCM16 scale) at
  startup or for five consecutive blocks. A lone active source outside
  Discovery’s coverage qualifies.
- **Waiting** earns priority with time. Rising energy boosts the weight
  up to 2×. A strong onset can interrupt a steady source.
- **Selected** means the Dot scored that ID. When more than two eligible
  sources compete, a typical turn lasts 12 blocks (960 ms). A score of
  0.20 or more reserves that source’s next two eligible blocks. Each
  isolated readout shows its own remaining hold time.
- **Paused** means the Dot reserved processing time for Discovery.

Each ID keeps separate audio and model history. The Dot can catch up one
previous block before scoring the current block. Under pressure it only
scores the current block. The panel totals the isolated blocks scored and
expired across both workers. Hover over an isolated score to see the
worker’s counts. Gaps restart its classifier. A missed block can cost a wake.

## Listen and compare

1. Choose headphones under **Control Center → Sound** on the Mac. Begin at
   low volume. Start audio with **Listen** or a conversation playback button.
   The gain slider adjusts the local monitor only.
2. Click a point on the map or a row in **Streams**. Discovery is the
   background-suppressed beam. Center mic is the calibrated reference.
   Wake feed is the indexed mono audio from the wake service. Numbered
   sources are isolated tracks, not identified people. RMS is the current
   level in dBFS. SNR is the Dot's estimate.
   During calls, **Call mic** follows the actual pre-Opus microphone feed.
   **Dot speaker** is the 16 kHz reference from the system playback mix,
   which can also include other audio on the Dot.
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
refreshing or closing the tab clears the audio buffer. The Dot keeps its
separate call summaries.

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

## Wake feed and assistant audio

**Wake feed** comes from `stream_audio` on `wakeword.sock`. A
conversation-aware `agentd` gets a separate beam through `subscribe_turn`
on the microphone service. It may differ from the wake feed. Changing
the monitor selection affects only your headphones.

- **Call mic** lets you hear the live signal supplied to the agent before
  encoding. Acoustic wakes use a following beam. Action uses the calibrated
  center. The tap excludes any preroll sent during setup.
- **Dot speaker** plays the system mixer reference during a call. It may
  include other sounds and can lead physical playback by the output queue
  delay. Missing reference blocks are silent. Both taps require a Dot
  with `subscribe_monitor` support.
- **→ Wake** outside a call follows the stream whose 256 samples match the wake feed
  exactly at the same time. Each 16 ms comparison checks the center and
  every current source. No badge appears for a missing, unmatched, silent
  or ambiguous feed. The normal input is the center mic.
- **Wake** and an amber diamond identify the track reported with “Alexa”
  for five seconds after detection. A hit on an isolated stream can provide
  its ID directly. Discovery assigns an ID only when exactly one track is
  within 20° of the detected bearing. The listener can still wake without
  an ID. A TV can trigger it too.
- The wake feed can follow the track for five seconds after the decision.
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
device uploads or cloud calls are required by the monitor. Other users or
programs on the Mac with access to the local server are trusted. The power
icon disconnects this tab's live feed. The server continues private imports
until it stops. A gap, hardware mute or USB loss
ends the current stream. The page retries briefly with playback off.

The 16 kHz PCM16 streams share a 256-sample clock. The monitor accounts for
one extra hop of lookahead in discovery and marked calls. Current
firmware sends raw lanes and call audio together on that same clock.
On older firmware the monitor aligns the raw subscription using matching
PCM. A missing feed stays unavailable. Older raw taps may take
a moment to align on a quiet device. USB and browser buffering add roughly
a quarter second of monitoring delay, plus output-device latency.

Run `make test` in `tools/micd` to check framing, alignment, channel isolation,
playback timing, beam estimates and local access restrictions with synthetic
input. The browser tests use Node.js in addition to the native test dependencies.

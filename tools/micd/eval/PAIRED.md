# Alexa on a second-generation Echo Dot

**Use hybrid for the next spoken trial.** The new listener routed seven
more commands than discovery alone and three more than the full listener.
It made two more false triggers than discovery and seven fewer than full.
Half the synthetic wake attempts still went undetected. Keep stock running
until the room and playback tests support a change.

Hybrid is now the only listener in the tree. The full and discovery-only
listeners (`--mode combined` and `--mode spatial`) were removed after this
comparison. Their rows below are frozen in the
[saved results](paired-results.csv) and were last reproducible at commit
`b1d72ee`. `waked` no longer takes `--mode`.

## Same recordings, original LibreEcho included

The Mac replay used 128 synthetic Alexa attempts and 104 controls. Each
listener saw the same packed microphone bytes. Full (`--mode combined`),
discovery (`--mode spatial`) and hybrid (`--mode hybrid`) were replayed.
The original, previous, filtered and Claude results are frozen references.

| Listener | Heard / 128 | Change vs stock | Aimed | Routed | Extra events | Controls triggered / 104 | Median delay |
|---|---:|---:|---:|---:|---:|---:|---:|
| Original LibreEcho 0.14.7 | 12 | — | — | — | 3 | 1 | 148 ms |
| Claude’s arrayd and waked.py | 58 | +46 | 55 | 47 | 10 | 4 | 316 ms |
| Previous micd and waked | 61 | +49 | 55 | 49 | 12 | 5 | 301 ms |
| Full, combined | 61 | +49 | 55 | 49 | 12 | 5 | 301 ms |
| Discovery alone | 51 | +39 | 51 | 45 | 3 | 2 | 309 ms |
| **Hybrid** | **64** | **+52** | **58** | **52** | **5** | **2** | **310 ms** |
| Experimental extra filter | 72 | +60 | 67 | 61 | 14 | 6 | 295 ms |

A wake must peak at or after onset and arrive by one second after the word ends.
Aimed means within 20° at detection. Routed also requires staying within
20° for at least 80% of the command. Stock emits no direction or ID, so
these columns are unavailable. Delay measures the audio timeline from word
end through lookahead and arbitration. It excludes processor time.

Extra events include early triggers and duplicates on positive recordings.
Stock produced two on positives and one on controls. Discovery produced one
on positives and two on controls. The controls are too short to estimate
false triggers per hour. Several scenes reuse voices and phrases. These
are development results, with no estimate of household accuracy.

### What the extra listener contributed

Hybrid kept every discovery hit and added 13. Seven additions had the
correct bearing. Of the 51 shared wakes, changes in decision timing gave
one extra routed command and lost one. Both modes fired on the same two
negative clips. The two additional false triggers came on clips with an
expected wake. Against full, hybrid gained seven detections and lost four.

| Listener | Alexa blocks per second | Median SNR gain on the same 11 hits | Median SI-SDR gain |
|---|---:|---:|---:|
| Stock | — | +1.71 dB | −1.71 dB |
| Discovery | 12.41 | +10.03 dB | +9.88 dB |
| Full | 66.19 | +10.53 dB | +10.37 dB |
| Hybrid | 22.77 | +12.45 dB | +11.53 dB |

The 11 common wakes are a small, easier subset. All three prototypes use
the same conversation beam. A changed wake time or bearing affects the
noise model and how the beam follows the speaker. Across all 64 hybrid
hits, median gains were +5.53 dB SNR and +0.62 dB SI-SDR.

Hybrid scored 27,246 extra source blocks alongside 32,648 discovery blocks.
That is roughly 83% extra work over discovery and 66% less model work than
full. Every scene activated the second listener at least once. Counts
include replay work and exclude model initialization. They measure model
calls, which can run concurrently. The host replay does not simulate a
slow device. The live queue can suppress additional scoring under load.

### Earlier changes to the full listener

- **Rank rising directions.** `micd` compares about 350 ms of acoustic
  evidence with a delayed background. It reports up to three separated
  peaks. In combined mode `waked` can favor a higher-ranked direction only
  if that source independently detected Alexa within 0.10 of the winning
  score. The first rank agreed with 48 of 61 wakes. No wake time, bearing
  or ID changed on this set. A separate two-stream test demonstrates a
  changed winner and rejects growth without model evidence.
- **Hold the selected ID.** Of 61 hits, 41 retained an ID for up to five
  seconds and 20 had no ID to hold. Four of the 41 held directions were
  outside the 20° tolerance. A held ID can preserve a mistake. The hold
  delays track expiry through pauses. The private conversation beam still
  follows the emitted bearing independently, so its score does not measure
  whether an ID subscription gets better. Release the hold at conversation
  end or renew it if needed.
- **Estimate SNR per tracked source.** The live stream and offline viewer
  show an estimate based on residual noise. The physical Dot running the
  controlled signal test reported 32.11 and 18.15 dB against expected values
  of 32.18 and 18.20 dB. Those are plane waves with independent mic noise.
  Echo, co-located speakers and incorrect calibration can bias the estimate.

### How clean was the actual command?

On the **12 attempts that both stock and combined heard**, the following
beam gave higher median target-to-noise improvement and lower distortion.
For stock, the reference followed the internal selected beam. For our
listener, the reference followed the same filters as the mixture, with
center audio until the wake decision. Each column is a separate median.

| Same 12 commands | Output SNR | SNR gain over center | SI-SDR gain over center |
|---|---:|---:|---:|
| Stock | 4.71 dB | +1.77 dB | −1.79 dB |
| Updated, combined | 8.89 dB | +8.39 dB | +5.72 dB |

These numbers use known clean speech and noise, independent of the live
estimate. The shared hits favor easier rooms. Across all 61 combined hits,
median SNR gain fell to +4.92 dB and SI-SDR gain to −0.12 dB. Suppressing
noise can also distort speech. Discovery and stock shared 11 hits, with
median SNR gains of +10.03 and +1.71 dB respectively. That smaller subset
cannot be used to rank discovery above combined.

## Device trials

The tests used private temporary files, ARMv7 binaries, ONNX Runtime
1.30.0 and the Dot's three installed Alexa model files verified against
the host hashes. Wake events stayed local. No agent or playback was
triggered by the prototype.

### Real-time hybrid trial

**Hybrid kept up with the paced input on the Dot.** In the final continuous
run, 100.8 seconds of test audio plus 912 ms of silence took about
101.76 seconds through shutdown. All 6,356 published packets were processed.
The listener emitted the same five wake events as the Mac on this continuous
stream, including two contributed by the extra source. Observed delays
after word end were about 293, 475, 386, 373 and 489 ms. This timing test
reuses eight positive clips and one control. The 232-clip table above
scores each clip in isolation, with clean initial state.

| Native listener and input | Peak queue / 64 | Worst packet time | Packets over 80 ms | Outcome |
|---|---:|---:|---:|---|
| Full on A00 | 64 | 1,054 ms | 41 | Queue overflow after about 1.8 s |
| Discovery on A00 | 4 | 67 ms | 0 | Detected at 310° |
| Hybrid on A00, first build | 5 | 92 ms | 5 | Detected at 310° |
| Hybrid on 100.8 s, first build | 38 | 570 ms | 406 | Five wakes. Disconnected with 25 silent packets pending |
| Hybrid on 100.8 s, final build | 6 | 105 ms | 6 | Five wakes. No backlog at shutdown |
| Hybrid with one speaker at 145° | 4 | 69 ms | 0 | Heard both calls at 150°. Zero extra model blocks |
| Hybrid with a moving speaker, 4703-19 | 5 | 92 ms | 11 | Detected 90° without an ID |
| Hybrid with matching control, 4703-43 | 5 | 83 ms | 1 | No wake |
| Hybrid on A00, listener restricted to one core | 10 | 171 ms | 185 | Detected at 310° while limiting extra work |

Packet time runs from reading a 16 ms packet off the socket to finishing
its processing, including queuing. It differs from wake delay. One Alexa
inference spans 80 ms of audio. The queue absorbed brief timing spikes.
For the final long run, sampled resident memory was about 4 MiB for capture
and 24 MiB for the listener. Stock services stayed active throughout.

The first long run motivated a guard that reserves upcoming blocks for
discovery when eight or more packets are waiting. **The guard never
activated on the second long run**, so the lower peak cannot be attributed
to it. In a separate stress run only the experimental listener and its
threads were limited to one core. The guard covered 51 model blocks,
all 131 discovery calls ran and the extra listener ran 18 calls instead
of 80. A protected block can include a period when no extra work was
needed. An in-flight inference must still finish. This is evidence for
real-time throughput on these inputs, with variable latency and no
guarantee under sustained overload.

The [paced input helper](pace.cpp) substituted for tinycap in a private
test directory. Both native processes used their real socket protocol.
No room audio was captured by the prototype during these hybrid tests.
The original wake service and PCM capture owner were verified after
removing the temporary files. This tests on-device computation and leaves
live speaker accuracy, echo during playback and long-term thermal behavior
open.

To repeat the long run, concatenate the packed fixtures A00, B00, B05,
B14, B16, B19, N00, A04 and 1903-0 in that order with no gaps. The
43,545,600 bytes have SHA-256
`07989cba84722d1b328acfbc3934c3224b1913755fb3c0ec3a8a2dfefe537b72`.
Compile `eval/pace.cpp` for the device with `-I../../src/adapter/tracking` and set `FIXTURE` to the file.
Use that executable with `micd serve --tinycap` and give `waked`
`--stats` on the same private socket. The local timing logs
and reproduction scripts are in `build/hybrid-trial.zip`.

### Earlier discovery and capture checks

| Test | Observation |
|---|---|
| Unpaced combined replay, A00 | Correct 310° and ID 2, confidence 0.991492. Processing 9.6 seconds took 34.83 seconds with stock services running. |
| Paced combined replay, A00 | The 64-hop inference queue overflowed about 1.79 seconds into the replay. The listener closed the stream without emitting a late wake. |
| Paced discovery, A00 | Detected 310° and held ID 2 for 313 hops. The event arrived about 380 ms after the word ended. |
| Paced discovery, moving speaker 4703-19 | Detected 90° about 311 ms after word end. No unique ID was available. |
| Paced discovery, matched control 4703-43 | No wake. All three paced discovery runs completed without a reported overflow. |
| Physical tinycap, discovery listener | Verified exclusive ownership and 440 microphone hops, 7.04 seconds of room audio. The listener ran for six seconds. No confirmed source or wake. No audio was saved. |

The paced tests fed the native processes one 256-sample hop every 16 ms
over the capture pipe. The event times above use the device uptime clock
and include compute and delivery. Sampled resident memory was about 4 MiB
for capture and 23 MiB for discovery. These short observations do not
establish sustained operation under playback or networking load.

The stock listener exited when the stock microphone worker released tinycap for the
microphone trial. Starting it through its original init script restored
the stock capture chain. The service was running and its tinycap owned
the PCM after cleanup. No firmware, boot settings or installed service
configuration changed. The physical microphone geometry remains provisional.
A spoken Alexa test at known angles and a longer TV and playback test are
still needed.

## Repeat and audit

From `tools/micd` run the following checks.

```sh
make scorecard
make test test-waked
make evaluate
```

`scorecard` uses the [saved candidate rows](paired-results.csv),
[stock reference](stock.csv) and [earlier results](audio-replay.csv).
It needs Python and NumPy. `evaluate` rebuilds the host replay binary,
replays hybrid on every clip and writes `build/comparison.csv`. Both
commands refuse missing, duplicate, relabeled or mismatched raw inputs.
Stock, prior, full and discovery scores always come from the reference
files. A different
corpus needs a new paired stock run before comparing scores.

Full replay uses Python 3.14, NumPy, C and C++20 compilers and the existing local
evaluation cache. That cache contains `build/paired-voice/replay.zip`
(the pinned fixture generator), `frozen/arrayd`, `alexa-voices`,
`hello-voices`, `wake-check`, `stock-comparison/results.json`,
`miss-analysis/results.json`, `oww` and `ort` under `build/`.
The Mac used ONNX Runtime 1.20.1. Set `ORT_LIB` and `ORT_INCLUDE`
for other locations. Input labels and clean stems are used only to grade
the resulting events and audio.

Stock was replayed serially with LibreEcho-UI
`4f4026689c78df305fc32c9a67ac84bd551c3f40`, lanes 0, 1, 3 and 4, identity
calibration, 12 beams, 80 Hz high-pass, 4× digital gain and the original
0.55 Alexa decoder. All 232 input hashes, the 88 earlier stock decisions
and five archived shared audio scores matched. This exercises the stock
signal path without a playback reference or the daemon scheduler. The
local rebuild kit is `build/stock-comparison/replay-232.zip`. The timed
synthetic device probes and host diagnostics are in `build/dot-trial.zip`.
These local artifacts and generated voices are excluded from Git.

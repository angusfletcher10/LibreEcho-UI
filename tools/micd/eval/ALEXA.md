# Alexa detection and command isolation

For the latest results, see the [stock comparison and Dot trial](PAIRED.md).
This page describes the earlier, smaller benchmark.

**These results are frozen.** They compare listener designs that have
since been removed in favor of hybrid: published sources only, sources
with directional history, the center mic with a retrospective search and
the combined default. The scripts that ran them (`eval/wakes.py` as a
program, `eval/isolation.py` as a program, `eval/listen.py` and
`eval/wake_check.py`) went with them. To reproduce this page, check out
commit `b1d72ee`. `waked` now runs the hybrid listener only and takes no
`--mode`.

For the cleanest command audio on these recordings, start with the bearing
from `waked` and call `subscribe_direction(path, azimuth, follow=True)`.
Keep the ID if one is available. When two speakers cross, the moving beam
can follow the wrong one. An ID identifies a direction over time and cannot
authenticate the speaker.

The [live API](../README.md#live-signal-path) also supports a simple ID
subscription. A separate downstream consumer would own the conversation.
No assistant, network or device was involved in these measurements.

## What changed the result

Each of 32 synthetic rooms contains one “Alexa” plus a command. Another
32 use “Hello” plus the command as negative controls. Each group includes
four voices and eight acoustic conditions. All wake decisions use the same
stock classifier. No wake timing or target data reaches either tracker or
the model. The [earlier marker experiment](RESULTS.md) measures a different
task.

| Input to the same Alexa model | Wakes / 32 | Bearing within 20° | False wakes / 32 | Median delay |
| --- | ---: | ---: | ---: | ---: |
| Published sources only | 11 | 9 | 1 | 221 ms |
| Sources with directional history | 13 | 10 | 0 | 274 ms |
| Add center mic and retrospective search | 13 | 10 | 1 | 274 ms |
| Add continuous discovery stream, default | **21** | **19** | **1** | **293 ms** |
| Discovery alone, no tracks | 19 | 19 | 0 | 293 ms |
| Combined fallback, no tracks | 20 | 19 | 1 | 285 ms |
| Claude arrayd sources with the same default listener | 22 | 21 | 3 | 285 ms |

The new listener kept all 11 original hits. History recovered two more.
The center mic added a false trigger and no extra detections on the normal
micd streams. It remains an independently measurable fallback. There is
too little negative audio to establish a real-world false activation rate.
Neither frontend detected a wake in the four loud-TV rooms.

### When there is no track yet

On 29 recordings micd had no track within 20° at the audible onset.
The default listener detected 20, reported the right direction on 18 and
had a non-null ID with a correct direction on 13. Among those 29, a nearby
track first appeared during the word on 11 recordings and the listener
detected all 11. It detected 9 of the other 18 where no nearby track
appeared by the end of the word. A nearby track can be a reflection or a
different person. The speaker was silent before the word.

A second stress test withheld **all** source IDs and processed streams
for the first four seconds, past the last audible phoneme. The isolated
streams alone detected 0/32. Adding their historical prefixes detected
4/32. The full listener including discovery detected 21/32 with 19
correct bearings. Even with no tracks at any time, discovery could give
the downstream consumer a direction. It never fabricates an ID.

### Command audio

SNR compares the target-only contribution to all remaining energy.
The scorer applies the mixture's actual weights and masks to a separate
clean reference. It checks that passing the full mixture as that reference
reconstructs the output. SI-SDR also penalizes changes in the target voice.
Both gains are relative to the center microphone. All means average dB per
recording. A miss scores zero gain. A wrong selection stays in the results.
The listening page plays center audio on a miss for comparison.

| 32 rooms, identical default wake events per frontend | SNR gain | SI-SDR gain | On target for ≥80% of command |
| --- | ---: | ---: | ---: |
| micd source ID with nearby reacquisition | +3.22 dB | +2.06 dB | 13/32 |
| micd following the wake bearing | **+4.91 dB** | +1.95 dB | **16/32** |
| arrayd source ID with nearby reacquisition | +3.28 dB | +1.77 dB | 15/32 |
| arrayd detection inputs, micd following beam | +5.19 dB | +2.07 dB | 17/32 |
| No IDs, discovery only, micd following beam | +4.75 dB | +2.42 dB | 14/32 |

On the 21 wakes the micd listener actually detected, mean SNR went from
+0.42 dB on the center mic to +5.32 dB on the ID path and +7.89 dB on
the following beam. SI-SDR gain was +3.14 and +2.97 dB respectively.
On the 16 commands with sustained bearing coverage, the following beam
averaged +10.06 dB output SNR. This is a selected subset. Following reduced
SNR in all four crossing scenes and in one moving scene.

### Independent room generator

The separate arrayd generator produced 24 scenes using seed 1001. Only
the first 12 seconds of each are used, including one wake per scene. The
generator was a local snapshot with SHA-256
`b11d54824ea8a6ab833dcc0616c1b5cc4ef81c63e0d7b41f074768e7fb5506dc`.
It uses different utterances and an image-source room model. This checks
generalization across simulations. Real recordings remain untested.

| Same listener, different source streams | Hits | Correct bearing | Extra triggers | ID SNR gain | Following SNR gain |
| --- | ---: | ---: | ---: | ---: | ---: |
| micd without discovery | 9/24 | 6/24 | 3 | +1.53 dB | +2.03 dB |
| micd with discovery | 10/24 | 8/24 | 3 | +1.62 dB | +2.31 dB |
| arrayd without discovery | 7/24 | 4/24 | 2 | +0.48 dB | +2.31 dB |
| arrayd with discovery | 9/24 | 8/24 | 2 | +1.14 dB | +1.96 dB |

The order of the two frontends reversed across sets. The more consistent
finding was the benefit of following the wake bearing. The comparison
uses the pinned arrayd tracking core and our listener and following beam.
It does not compare a separate Claude wake engine.

## Implementation and scoring

- `micd` estimates background covariance with a 960 ms delay, so speech
  that just began has little influence on the estimated background. It
  compares 36 look directions after whitening. Its discovery stream uses
  loaded minimum-variance weights. A following subscription freezes the
  background and restricts movement to nearby directions. A fixed
  subscription stays at the requested bearing.
- For each newly confirmed ID, `waked` requests roughly 2.4 seconds of
  time-aligned mono history from the three-second ring. `micd` renders
  this prefix with causal delay-and-sum. Only peaks from the last 400 ms
  remain eligible. A center hit without directional confirmation can ask
  for 12 historical directions at 30° intervals.
- The model uses the repository's [streaming contract](https://github.com/angusfletcher10/LibreEcho/blob/main/tools/wakeword/wakeword_model.py).
  ONNX sessions are shared, while each stream has its own mel, embedding,
  speech gate and score histories. Peak acceptance needs speech, a score
  of 0.55 and two scores of at least 0.20 in three 80 ms blocks.
  A 160 ms merge window and 1.75 s cooldown combine duplicate detections.
  A new ID never inherits another ID's classifier state.
- Positive hits require a peak at or after onset and delivery by one second
  after word end. The latency column uses the emitted sample plus frontend
  lookahead, measured from the last audible word sample. It excludes wall
  time spent computing, scheduling and transferring audio. Timing labels
  come from the clean word's 1% amplitude crossings and target arrival.
  The availability check uses only directions computed before onset.
- The primary command window is 4.160–8.192 s. The second generator uses
  160 ms after its first word until 4.032 s later or command end. The ID
  scorer keeps a one-second pre-roll, follows IDs, and accepts a unique
  replacement within 20° after a loss. The directional scorer freezes
  the background when the event is emitted and starts routing from that
  packet. Offline tests call the same native processing routines on the
  sample clock. Live socket and model behavior are tested separately.
- All test voices were synthesized on macOS. Microphone geometry, measured
  target CPU cost, playback echo, ID continuity in real rooms and privacy
  controls on actual hardware still need validation.

## Reproduce on an Apple Silicon Mac

Run from `tools/micd` at commit `b1d72ee`. The host needs NumPy, Python 3, a C11 compiler and
macOS voices. Keep the model and runtime binaries in ignored build storage.
Use the [Microsoft runtime SDK](https://github.com/microsoft/onnxruntime/releases/tag/v1.20.1)
and [openWakeWord model release](https://github.com/dscripka/openWakeWord/releases/tag/v0.5.1).
The scorer verifies all three model hashes.

```sh
mkdir -p build/ort build/oww
curl -fLsS --max-time 60 https://github.com/microsoft/onnxruntime/releases/download/v1.20.1/onnxruntime-osx-arm64-1.20.1.tgz -o build/ort.tgz
tar -xzf build/ort.tgz --strip-components=1 -C build/ort
for file in melspectrogram.onnx embedding_model.onnx alexa_v0.1.onnx
do
  curl -fLsS --max-time 45 "https://github.com/dscripka/openWakeWord/releases/download/v0.5.1/$file" -o "build/oww/$file"
done
make all waked wake-replay
```

Point `ARRAYD_REPO` at the separate checkout. The frozen tree avoids changes
to concurrent work. Use fresh output directories. The first run synthesizes
the voices if missing. Existing caches preserve the same audio on reruns.

```sh
mkdir -p build/frozen
git -C "$ARRAYD_REPO" archive e1215aaa3b199d343bed51981611ba5affb9bd19 arrayd/src | tar -xf - -C build/frozen
python3 -B eval/wakes.py --arrayd build/frozen/arrayd --out build/listener.json
python3 -B eval/isolation.py --arrayd build/frozen/arrayd --results build/listener.json --out build/listener-audio
python3 -B eval/listen.py build/listener-audio
make test test-waked
```

Open `build/listener-audio/index.html` next to its numbered folders. For
the optional second check, supply the Alexa version of the generator and
its local voice cache under `build/wake-check`.

```sh
python3 -B eval/wake_check.py --arrayd build/frozen/arrayd --generator build/wake-check/evalset.py --cache build/wake-check/voices --out build/wake-check/listener.json
```

On a system with an authorized, already running lab capture service,
the separate listener takes a private socket and a compatible ONNX Runtime
shared library. It prints JSON wake events on stdout. On an ARM target use
the target SDK headers and runtime. A static musl binary cannot load the
inference library dynamically.

```sh
build/waked --socket sessions/private/sources.sock --models build/oww --runtime "$ORT_LIB"
```

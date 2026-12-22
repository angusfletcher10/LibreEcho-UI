# Compare micd and arrayd

Historical runs used the name `audiod` for the tracking prototype.
The current tools call it `micd`. The saved measurements predate its
integration into the microphone daemon.

For continuous detection without a supplied wake time, see the
[Alexa evaluation and listening player](ALEXA.md). It tests source history,
untracked speakers and the SNR of the command selected by the trained model.

## Earlier marker experiment

[The recorded results](RESULTS.md) favour Claude's `arrayd` for picking the
wake speaker and its optional MVDR beam for separating that voice from noise.
For an application that receives every source, the results are closer. Claude
kept the wanted direction available more often, and Codex published fewer
unmatched directions. Tests use synthetic audio on the host.

## Reproduce the run

The engine revisions for the recorded run are listed below. The evaluation
code lives on the Codex branch. It reads a separate checkout of the Claude
branch, copies its C sources to a temporary directory and builds both
cores with the same toolchain and `-O3`. Neither daemon starts.

| Engine | Revision |
| --- | --- |
| Codex micd | `267a44c3e18ad5bfc87fc2379488afdc0f2ec823` |
| Claude arrayd | `4125a357e943ed18eebff083080b462fbfd95181` |

From `tools/micd`, set `ARRAYD` to Claude's `arrayd` directory. Check that
`$ARRAYD/src/ar_pipeline.c` exists.
Use a new output directory for each run.

```sh
mkdir -p build
python3 -B eval/compare.py --arrayd "$ARRAYD" --voices build/eval-voices --out build/comparison
python3 -B eval/report.py build/comparison
make test
```

Open `build/comparison/index.html` locally. It embeds all 256 WAVs. The
`results.json` beside it contains individual scores, CPU times and SHA-256
hashes for inputs and code. Reusing the same voices avoids changes due to
voice updates. If the voices folder is missing, the generator uses macOS
`say`. The remaining tools require Python 3, NumPy, C11 and C++20 compilers and a
little-endian host. To reuse the voices elsewhere, supply the generated
16 kHz mono PCM16 files named `VOICE-wake.wav`, `VOICE-text.wav` and
`VOICE-tv.wav` for each name in [rooms.py](rooms.py).

### Optional cross-check with other rooms

Claude's separate, uncommitted `arrayd/eval/evalset.py` appeared during the
run. The tested generator has SHA-256
`26320d2bb41d66e3de473b36e716519659ae1a5f7f7d07c81df349982009ca29`.
If available, use that file to generate an additional 24 rooms. It uses
its own image-source simulator and speech scripts. The scorer uses the
first wake in each room, including the two multi-wake recordings. It passes
the supplied word end rounded up to 16 ms and scores 160 ms later for
4.032 s or until the command ends, whichever comes first. This check tests
the target audio only. All scores use this harness, independently of
Claude's own evaluation. Results are separate because the timing, speech,
room models and recording lengths differ.

The generator could not fit a second source in close-angle room 16.
When a layout is impossible, the harness retries that condition with the
next seed index one full plan length later, before running either engine.
The replacement for room 16 used index 40 for both engines. Original and
actual indices are retained in `holdout.json`.

```sh
python3 -B eval/crosscheck.py --arrayd "$ARRAYD" --generator "$ARRAYD/eval/evalset.py" \
  --cache build/holdout-voices --out build/comparison/holdout.json
python3 -B eval/report.py build/comparison
```

## What was scored

- Each of eight scenes uses four combinations of voice, command, bearing and
  seed. The 32 pairs share identical nine-lane PCM, seven microphones, unity
  gains and the same nominal 36 mm ring. The six stationary conditions use
  Claude's `arraysim` shoebox simulator, including microphone mismatch. The
  two moving conditions use independent cubic fractional delays and two
  reflected paths. They include travel across 0° and two crossing sources.
- The virtual TV starts first. The wanted voice starts at 3.2 s. Both cores
  receive the same end marker at 4.0 s without an angle or keyword template.
  This tests **which direction said the word**. It cannot measure keyword
  detection accuracy. The sensitivity checks substitute the last word sample
  above 1.5% of peak, rounded up to a hop, with immediate or 304 ms delayed
  delivery. No engine settings are tuned between runs.
- All comparisons use 4.160–8.192 s in each recording. The native bridge
  compensates for 256 samples of Codex processing delay and 128 for Claude.
  Both are scored every 16 ms. A missing selection falls back to the centre
  mic for both engines. Wrong selections keep their actual audio. All cases
  contribute equally, including misses. The initial lock check is at 4.160 s.
- In a separate pass neither core receives a wake event. Match confirmed
  tracks to the known positions one-to-one within 20°, maximising match count
  then minimising circular error. The scorer uses this assignment to listen
  to the wanted source output at each hop. It can switch channels, so this
  evaluates the available beams independently of a real selector. Directions
  count throughout the scoring window, including speech pauses. Extra tracks
  lower precision. Missing directions lower recall.
- CPU is median host process time per second of input for the no-wake pass
  without reference processing. It includes native pipeline initialisation,
  tracking, synthesis and copying, and excludes capture, sockets and HTML.

## Metrics and controls

**SNR gain** uses Claude's approach of applying the filters learned on the
mixture to an isolated, reverberant target. Claude supplies a shadow input.
The [test bridge](driver.cpp) reuses Codex's weight function, track state and
per-bin post-filter gains. The residual is the actual PCM output minus this
filtered target, including rounding. Take 10 times the base-10 logarithm of
target energy divided by residual energy. Subtract the same measurement for
the centre mic. Uniform attenuation scores zero gain. The scoring controls
replay the whole mixture through the frozen filters and require sample-exact
reconstruction for both target and source taps.

**SI-SDR gain** also penalises distortion. It measures how much of the output
matches a scaled copy of the wanted centre-mic waveform, relative to all
remaining energy, then subtracts the input score. Wanted reflections are
part of the reference. Removing them can lower this score. Neither number
directly measures intelligibility or transcription accuracy.

These scenes reuse four synthetic voices and the same news script. The small
differences between individual source outputs need confirmation with fresh
recordings. Real Dot geometry, microphone phase, far-field speech, speaker
echo, wake detector latency, CPU and thermal behaviour remain unverified.

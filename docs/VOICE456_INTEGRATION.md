# Voice #456 UI integration candidate (0.14.8)

## Scope and provenance

Base: `release/0.14.8`, `f001032d0a24c65dace08621b77451068a9efa8c`.
This is the UI half of a combined candidate; Platform supplies D0 separately.
No microphone DSP or Platform changes are bundled here.

Ported from #659:

- `31916f96`: byte-exact synthetic wake handoff regression (no capture change).
- `ed454e8d`: bounded local PCM preparation before FIFO playback.
- `b7625629`: monotonic local preparation-plus-playback timeout, with cancellation.
- `a40e45e8`: three synthesis threads on Radar in local mode only; explicit
  `LE_TTS_THREADS` overrides and the four-thread unknown-target/custom fallback
  are retained.

**Excluded:** `938a1e38` (STT leading-zero priming), its Zipformer tests, all
other STT runtime/decoder/model changes, DSP changes, incremental split-graph
synthesis, rewritten inference runtimes, voice/weight changes and external TTS.
The stock STT daemon and Sherpa adapter remain byte-identical to the base.
Existing optional Wyoming support remains compatible; it is not selected or
introduced as an alternative to on-device synthesis.

## Piper computation and first audio

The ARM32 Sherpa TTS link wraps two MLAS SGEMM entry points and the pinned
ORT float Col2im symbol. The fast paths target compatible matrix and 1D
reconstruction layouts; other paths use the linked original implementations.
For a matched reference set `LE_KREF=1 LE_COL_REFERENCE=1` before daemon
startup. Host parity tests check dispatch and reference arithmetic; verify ARM
call sites again if the pinned runtime changes. Models and prosody are unchanged.

Keep response speed a separate acceptance check from gap-free PCM. With both
shipped voices measure request to first nonquiet PCM and question end to audible
answer (goal 1–2 seconds), cold and repeated, with the same text, local synthesis
and concurrent recognition services. Count correct answers within budget and all
stalls over 100 ms. Check mid-sentence cancellation and compare naturalness with
the same voice on the unmodified runtime. No end-to-end speed claim is made.

## Continuity and startup tradeoff

Local streaming prepares every existing phrase before opening the announcement
FIFO. It retains at most 120 seconds of 48 kHz stereo PCM across all phrases;
this bound does not cover inference-owned/model memory. A failed preparation
emits no partial announcement. Wyoming remains incremental. Separate agent
requests are not joined by this change.

The agent allows local preparation and paced playback up to 180 seconds using
monotonic elapsed time; the remote limit remains 30 seconds. Fork-mode stop
interrupts synthesis and playback. The packaged default remains in-process:
synchronous inference can block status/stop until it returns. This limitation
is not presented as an interruptible inference deadline.

Startup improvement is deliberately limited to the previously measured worker
setting. The source commit reports matched 3/4/3 Radar trials with both unchanged
voices, reducing mean first PCM from 5.33 to 3.80 seconds. This is historical
component evidence, not a new measurement of this combined candidate and not
an end-of-question-to-audible-answer result. Full prebuffering still increases
first-audio latency on multi-phrase requests; no fixed startup sleep, shortened
text, new phrase policy or unvalidated incremental neural runtime is added.
The regression now checks single-phrase and split-phrase startup separately,
with completion timing as well as inter-read gaps so displaced waiting is
visible.

Prior frozen synthesis trials were inspected: the optimized kernel comparison
still reported synthesis/audio ratios above 1 for both voices, with at least
one predicted missed join on every candidate render. Those experiments used
private runtime/configuration changes and are not promoted here. A faster
microkernel is not proof of sustainable playback or naturalness. Preserve the
selected `northern-male` or `southern-female`, installed model weights and stock
runtime. Do not infer acoustic approval from byte-exact mock PCM.

## Host verification

The added tests are wired into `tests/run_tests.sh`. Focused commands:

```sh
make -j4 build/libreecho-ttsd build/libreecho-ttsd-wyoming \
  build/libreecho-sttd-wyoming build/test-agentd build/test-voice-playback build/test-voice-reply \
  build/test-voice-pipeline
sh tests/test_tts_threads.sh
python3 tests/test_voice_handoff.py
python3 tests/test_tts_continuity.py
python3 tests/test_wyoming_engines.py
./build/test-agentd
./build/test-voice-playback
./build/test-voice-reply
./build/test-voice-pipeline
```

The C buffer and virtual-clock budget checks use the exact compile commands
adjacent to their invocations in `tests/run_tests.sh`. Run the buffer check
under ASan/UBSan as well. `TTSD_BINARY` can select a separately built original
daemon for the continuity test's negative control; this test intentionally
fails against the base when slow synthesis starves playback. It uses synthetic
text and temporary private FIFOs, never a sound device or user recording.

## Observed host results

- Focused thread selector, four synthetic wake handoffs, agent budget,
  local buffer, adapter/queue/pipeline and Wyoming streaming checks passed.
- Delayed split-phrase fork/in-process renders each delivered 510716 bytes,
  byte-identical to instantaneous synthesis: first PCM 2.823 seconds,
  completion about 5.552 seconds, maximum FIFO-read gap about 5 ms. The
  single-phrase delayed control delivered 276480 bytes, first PCM 1.442
  seconds and completion 3.014 seconds. These are mock-engine timings.
- Fork cancellation passed during preparation and playback. Buffer bounds
  and failure cleanup passed ASan/UBSan with leak detection.
- Independently compiled base controls failed the new checks as expected:
  slow synthesis delivered 887548 rather than 510716 bytes due to inserted
  silence, and the agent prematurely failed the 36-second completion case.
- `make test` stopped during the clean adapter build: missing
  `mbedtls/ssl.h` while compiling ESPHome. A base-source compile reproduced
  the same missing-header error; the aggregate suite is **not passed**.
- Public-source safety, shell syntax, frontend JS syntax, OpenAPI JSON and
  `git diff --check` passed. STT daemon/adapter and local neural TTS adapter
  were compared byte-for-byte with the base and are unchanged.

## Remaining gates

No build/image deployment, target execution, live combined D0 interaction,
full-chain latency, memory/thermal validation or matched listening approval
is established by host tests. Compare cold/repeated turns with both selected
voices on the exact combined image before promotion. Report first PCM, first
nonquiet/audible onset, completion and internal/join stalls separately. Retain
the base as rollback. This is a non-publishing integration candidate.

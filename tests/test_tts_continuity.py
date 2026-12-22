#!/usr/bin/env python3
"""Exercise production ttsd against a paced FIFO, with genuinely slow synthesis."""
import os
from pathlib import Path
import select
import subprocess
import tempfile
import time

from test_wyoming_engines import adapter_call, stop_process, wait_for_socket


def call(path, command, args=None):
    connection, response = adapter_call(path, command, args or {})
    connection.close()
    assert response['ok'], response
    return response


def run(directory, name, delay, in_process=False, cancel=False,
        cancel_playback=False, single_phrase=False):
    fifo_path = str(Path(directory) / (name + '.pcm'))
    socket_path = str(Path(directory) / (name + '.sock'))
    marker = Path(directory) / (name + '.first')
    os.mkfifo(fifo_path, 0o600)
    fifo = os.open(fifo_path, os.O_RDWR | os.O_NONBLOCK)
    env = dict(os.environ, LE_TTS_STREAMING='1',
               LE_TTS_IN_PROCESS='1' if in_process else '0',
               LE_TTS_MOCK_SYNTHESIS_MS_PER_CHAR=str(delay),
               LE_TTS_ANNOUNCEMENT_BUS=fifo_path,
               LE_TTS_FIRST_PCM_FILE=str(marker))
    process = subprocess.Popen([os.environ.get('TTSD_BINARY', './build/libreecho-ttsd'), '--foreground',
                                '--socket', socket_path], env=env,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # 11-char first phrase: 0.66 s PCM; 35-char second: 2 s PCM.
    text = 'Now playing this second phrase takes much longer'
    if single_phrase:
        text = 'The answer is forty two.'
    try:
        wait_for_socket(socket_path)
        start = time.monotonic()
        call(socket_path, 'speak', {'text': text, 'request_id': name})
        if cancel:
            time.sleep(0.9)  # first synthesis done, second still preparing
            stopped = time.monotonic()
            call(socket_path, 'stop_speech')
            elapsed = time.monotonic() - stopped
            assert elapsed < 0.5, 'stop did not interrupt synthesis'
            print(f'tts continuity stop during synthesis: {elapsed:.3f}s')
            assert not select.select([fifo], [], [], 0)[0], 'cancelled preparation emitted PCM'
            assert not marker.exists(), 'cancelled preparation published first PCM'
            return b''
        output = bytearray()
        first = last = None
        max_gap = 0.0
        deadline = start + 15
        while time.monotonic() < deadline:
            if select.select([fifo], [], [], 0.02)[0]:
                data = os.read(fifo, 1024)
                now = time.monotonic()
                if first is None:
                    first = now
                if last is not None:
                    max_gap = max(max_gap, now - last)
                last = now
                output.extend(data)
                if cancel_playback:
                    stopped = time.monotonic()
                    response = call(socket_path, 'stop_speech')
                    elapsed = time.monotonic() - stopped
                    assert elapsed < 0.5
                    print(f'tts continuity stop during playback: {elapsed:.3f}s')
                    assert not response['data']['speaking']
                    return bytes(output)
                # Drain slightly faster than 48 kHz stereo playback, so the
                # FIFO cannot hide seconds of synthesis behind a fast reader.
                time.sleep(0.005)
            elif output and last is not None and time.monotonic() - last > 0.2:
                # In-process mode cannot answer status until playback finishes.
                if not call(socket_path, 'status')['data']['speaking']:
                    break
        else:
            raise AssertionError('utterance did not finish within test deadline')
        assert first is not None
        print(f'tts continuity {name}: {len(output)} bytes, first={first-start:.3f}s, '
              f'completion={time.monotonic()-start:.3f}s, max read gap={max_gap:.3f}s')
        assert max_gap < 0.25, f'playback starved for {max_gap:.3f} s'
        expected_bytes = (int(0.06 * 11 * 48000) + 96000) * 4
        if single_phrase:
            expected_bytes = int(min(2.0, max(0.3, 0.06 * len(text))) * 48000) * 4
        assert len(output) == expected_bytes, 'missing PCM or synthesis-induced silence padding'
        if delay:
            expected_delay = (len(text) - (0 if single_phrase else 1)) * delay / 1000
            assert first - start >= expected_delay - 0.1, 'PCM started before preparation completed'
            # Catch a fixed prefill/startup sleep after synthesis; this is a
            # mock scheduling budget, not a neural-inference speed claim.
            assert first - start < expected_delay + 0.75, 'unnecessary post-synthesis startup delay'
        assert marker.read_text().split()[0] == name
        return bytes(output)
    finally:
        stop_process(process)
        os.close(fifo)


with tempfile.TemporaryDirectory(prefix='tts-continuity-') as directory:
    reference = run(directory, 'instant', 0)
    assert len(reference) == (int(0.06 * 11 * 48000) + 96000) * 4
    assert run(directory, 'delayed', 60) == reference, 'lost/reordered phrase PCM'
    assert run(directory, 'inprocess', 60, in_process=True) == reference
    short_reference = run(directory, 'single-instant', 0, single_phrase=True)
    assert run(directory, 'single-delayed', 60, single_phrase=True) == short_reference
    run(directory, 'cancelled', 60, cancel=True)
    run(directory, 'cancel-playback', 0, cancel_playback=True)
print('tts continuity: delayed fork/in-process byte-exact playback and fork stop in synthesis/playback: ok')

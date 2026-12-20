#!/usr/bin/env python3
"""#456: byte-exact wake -> production C pipeline -> STT socket replay.

This tests transport, NOT wake detection or recognition/model accuracy. The
1400 ms boundary is scripted, not inferred from the fixture by a wake model;
frames are accelerated. Public checked-in fixture PCM stays in memory; no
recordings, transcripts or audio dumps are written. Only listening feedback is
stubbed, so this cannot touch host LEDs/playback. The STT sink checks the exact
suffix, also proving no pre-button audio leaks into action-button recognition.
"""
import ctypes
import json
import os
from pathlib import Path
import queue
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave

ROOT = Path(__file__).resolve().parents[1]
RATE = 16000
DETECTION = 1400 * RATE // 1000
FRAME = 160


def line(peer):
    result = bytearray()
    while len(result) < 8192:
        value = peer.recv(1)
        if not value:
            raise AssertionError("unexpected socket EOF")
        result.extend(value)
        if value == b"\n":
            return json.loads(result)
    raise AssertionError("oversized protocol line")


def listener(path):
    peer = socket.socket(socket.AF_UNIX)
    peer.settimeout(8)
    peer.bind(str(path))
    peer.listen(2)
    return peer


def accept(server, command):
    peer, _ = server.accept()
    peer.settimeout(8)
    assert line(peer)["cmd"] == command
    peer.sendall(b'{"ok":true}\n')
    return peer


def replay(lib, directory, pcm, gap_ms, model, event_lag_ms=0):
    # Delay the STT handshake too: audio queued during setup must be retained.
    expected = bytes(gap_ms * RATE // 1000 * 2) + pcm[DETECTION * 2:]
    audio = pcm[:DETECTION * 2] + expected
    wake_path = directory / "wake.sock"
    stt_path = directory / "stt.sock"
    errors = queue.Queue()
    delivered = threading.Event()
    callback_done = threading.Event()
    peers = []

    def run_source(server):
        wake = accept(server, "subscribe")
        stream = accept(server, "stream_audio")
        peers.extend([wake, stream])
        for offset in range(0, len(audio), FRAME * 2):
            if offset == (DETECTION + event_lag_ms * RATE // 1000) * 2:
                wake.sendall((json.dumps({"event": "wake_detected", "data": {
                    "detection_sample": DETECTION, "model": model}} ,
                    separators=(",", ":")) + "\n").encode())
            chunk = audio[offset:offset + FRAME * 2]
            stream.sendall(struct.pack("<IHHQII", 0x3153564c, 1, 0,
                                      offset // 2, len(chunk) // 2, 0) + chunk)
            time.sleep(0.001)
        assert delivered.wait(8), "STT sink did not receive the complete suffix"

    def run_stt(server):
        peer, _ = server.accept()
        peers.append(peer)
        peer.settimeout(8)
        assert line(peer)["cmd"] == "recognize_stream"
        time.sleep(0.15)
        peer.sendall(b'{"ok":true}\n')
        received = bytearray()
        while len(received) < len(expected):
            chunk = peer.recv(min(4096, len(expected) - len(received)))
            assert chunk, "early EOF at STT sink"
            received.extend(chunk)
        assert received == expected, "handoff omitted, duplicated or reordered samples"
        peer.settimeout(0.05)
        try:
            extra = peer.recv(1)
        except socket.timeout:
            extra = b""
        assert not extra, "unexpected extra audio after the fixture suffix"
        peer.settimeout(8)
        delivered.set()
        peer.sendall(b'{"event":"transcript","data":{"text":"fixture accepted","endpoint":true}}\n')
        assert callback_done.wait(8), "final transcript not dispatched"

    def guarded(function, server):
        try:
            function(server)
        except BaseException as error:
            errors.put(error)

    @ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_void_p)
    def transcript(context, text, turn):
        if text == b"fixture accepted":
            callback_done.set()

    with listener(wake_path) as wake, listener(stt_path) as stt:
        threads = [threading.Thread(target=guarded, args=(run_source, wake)),
                   threading.Thread(target=guarded, args=(run_stt, stt))]
        pipeline = None
        try:
            for thread in threads:
                thread.start()
            pipeline = lib.le_voice_pipeline_start(os.fsencode(wake_path),
                                                  os.fsencode(stt_path), transcript, None)
            assert pipeline, "pipeline failed to start"
            for thread in threads:
                thread.join(10)
            assert all(not thread.is_alive() for thread in threads), "replay exceeded deadline"
            if not errors.empty():
                raise errors.get()
            assert callback_done.is_set()
            print(f"handoff {model} gap={gap_ms}ms event_lag={event_lag_ms}ms: "
                  f"exact {len(expected) // 2} samples; no PCM stored")
        finally:
            # Keep subscriptions alive until stop: closing them first could
            # make the worker reconnect to the now-unserviced listener.
            if pipeline:
                lib.le_voice_pipeline_stop(pipeline)
            for peer in peers:
                peer.close()
            for thread in threads:
                thread.join(9)
    wake_path.unlink()
    stt_path.unlink()


def run_cases(library):
    with wave.open(str(ROOT / "tests/voice-e2e/fixtures/pause-0000.wav"), "rb") as fixture:
        assert (fixture.getframerate(), fixture.getnchannels(), fixture.getsampwidth()) == (RATE, 1, 2)
        pcm = fixture.readframes(fixture.getnframes())
    lib = ctypes.CDLL(str(library))
    lib.le_voice_pipeline_start.restype = ctypes.c_void_p
    lib.le_voice_pipeline_start.argtypes = [ctypes.c_char_p, ctypes.c_char_p,
                                           ctypes.c_void_p, ctypes.c_void_p]
    lib.le_voice_pipeline_stop.argtypes = [ctypes.c_void_p]
    for gap, model, lag in [(0, "alexa_v0.1", 0), (5000, "alexa_v0.1", 0),
                            (0, "alexa_v0.1", 160), (0, "action-button", 0)]:
        replay(lib, library.parent, pcm, gap, model, lag)


def main():
    with tempfile.TemporaryDirectory(prefix="le456-") as temporary:
        directory = Path(temporary)
        stub = directory / "feedback.c"
        stub.write_text("void le_voice_listening_feedback_set(int active) {(void)active;}\n"
                        "void le_voice_listening_end_sound(void) {}\n")
        library = directory / "pipeline.so"
        sources = ["src/adapter/voice_pipeline.c", "src/adapter/voice_stream.c",
                   "src/adapter/voice_ns.c", "src/adapter/voice_whisper.c", "src/json.c"]
        subprocess.run([os.environ.get("CC", "cc"), "-shared", "-fPIC", "-O2",
                        "-std=c99", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-Isrc",
                        *sources, str(stub), "-lpthread", "-lm", "-o", str(library)],
                       cwd=ROOT, check=True, timeout=30)
        # A C worker blocked in a handshake cannot strand the test runner.
        subprocess.run([sys.executable, __file__, "--replay", str(library)],
                       check=True, timeout=30)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--replay":
        run_cases(Path(sys.argv[2]))
    else:
        main()

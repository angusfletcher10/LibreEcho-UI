"""Exercise the two micd sockets with a paced, single-owner fake capture."""
import contextlib
import json
import math
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time


@contextlib.contextmanager
def request(path, cmd, **args):
    with socket.socket(socket.AF_UNIX) as conn:
        conn.settimeout(3)
        conn.connect(str(path))
        msg = dict(v=1, id=1, cmd=cmd, args=args)
        conn.sendall(json.dumps(msg, separators=(',', ':')).encode() + b'\n')
        with conn.makefile('rb') as stream:
            yield stream


def call(path, cmd, **args):
    with request(path, cmd, **args) as stream:
        response = json.loads(stream.readline())
        assert response['ok'], response
        return response['data']


def wait_for(condition):
    deadline = time.monotonic() + 4
    while not condition():
        assert time.monotonic() < deadline, 'micd state change timed out'
        time.sleep(.02)


@contextlib.contextmanager
def audio_status(root, muted):
    path = root / 'run/libreecho/audio.sock'
    path.parent.mkdir(parents=True)
    done = threading.Event()

    def serve():
        while not done.is_set():
            try:
                conn, _ = server.accept()
            except socket.timeout:
                continue
            with conn:
                conn.settimeout(1)
                conn.recv(4096)
                state = b'true' if muted.is_set() else b'false'
                conn.sendall(b'{"ok":true,"data":{"muted":' + state + b'}}\n')

    with socket.socket(socket.AF_UNIX) as server:
        server.bind(str(path))
        server.settimeout(.1)
        server.listen(8)
        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        try:
            yield
        finally:
            done.set()
            thread.join(2)


def check_echo(root, mic, tracker, muted):
    """Drive the real render socket and tinycap pipe on the same sample clock."""
    import numpy as np

    reference = root / 'run/libreecho-audio/aec-reference.sock'
    reference.parent.mkdir()
    # Simulate a previous listener stopping without unlinking its socket.
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as stale:
        stale.bind(str(reference))
    # Drive one hop at a time. The receiver publishes the preceding hop,
    # so no timing assumptions about the host scheduler are necessary.
    with socket.socket(socket.AF_UNIX) as feed, socket.socket(
            socket.AF_UNIX, socket.SOCK_DGRAM) as render:
        feed.settimeout(3)
        feed.bind(str(root / 'feed'))
        feed.listen(1)
        render.settimeout(1)
        with contextlib.ExitStack() as stack:
            stream = stack.enter_context(request(tracker, 'subscribe_detector'))
            pipe = stack.enter_context(feed.accept()[0])
            pipe.settimeout(2)
            capture, = struct.unpack('<Q', stream.read(8))
            rng = np.random.default_rng(42)
            hops, n = 440, 256
            speaker = rng.integers(-12000, 12000, size=(hops, n), dtype='<i2')
            # A playback clock restart moves the direct path from 32 to
            # 176 ms, outside the adaptive tail. Include a later reflection.
            raw = np.zeros((hops, n, 9, 3), dtype=np.uint8)
            lanes = raw[:, :, :7, 1:].view('<i2').reshape(hops*n, 7)
            for lane in range(7):
                for first, end, lag in ((0, 180, 2), (180, hops, 11)):
                    source = speaker[first:end].ravel()
                    for delay, scale in ((lag*n+lane, 2), ((lag+3)*n+lane, 4)):
                        lanes[first*n+delay:end*n, lane] = source[:-delay] // scale
            # Independent near-end voice harmonics during playback.
            t = np.arange(32*n) * (2*np.pi*185/16000)
            near = (4000*np.sin(t) + 1800*np.sin(2*t)).astype('<i2')
            lanes[400*n:432*n] += near[:, None]
            center = []
            # 10 ms render periods and 16 ms capture hops have different
            # boundaries. Deliver a complete period whenever one is due.
            playback = speaker.ravel().repeat(3)
            sent = sequence = 0
            live = []
            for i, block in enumerate(raw):
                now = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
                # After the double-talk window, exercise idle, stale, missing
                # and malformed packets before resuming with a sequence gap.
                if i == 180:
                    sequence += 1
                if i == 437:
                    render.sendto(b'bad', str(reference))
                if i == 438:
                    sequence += 2
                    sent = i*n*3
                while sent < (i+1)*n*3 and (i < 436 or i == 438):
                    frames = 480 if i < 430 else n*3
                    payload = playback[sent:sent+frames].tobytes()
                    stamp = now - (500_000_000 if i == 435 else 0)
                    header = struct.pack('<IHHIIHHIQQ', 0x5241454c, 1, 40, sequence,
                                         48000, 1, frames, int(i != 433), sent, stamp)
                    render.sendto(header + payload, str(reference))
                    sent += frames
                    sequence += 1
                pipe.sendall(block.tobytes())
                if not i:
                    continue
                packet = stream.read(3128)
                assert struct.unpack_from('<Q', packet)[0] == (i-1)*n
                center.append(np.frombuffer(packet, '<i2', n, 56))
                if i == 438:
                    assert not call(mic, 'status')['pipeline']['aec']
                if i == 350:
                    # Verify the agent's steered connection across the handoff
                    # from eight preroll hops to the live following beam.
                    turn = stack.enter_context(request(tracker, 'subscribe_turn',
                                               capture_id=capture, first=(i-8)*n, azimuth=90))
                    steered = np.frombuffer(turn.read(8*2*n), '<i2').astype(float)
                    assert np.mean(steered**2) < 300**2
                if i >= 352:
                    live.append(np.frombuffer(turn.read(2*n), '<i2'))
                if i == 399:
                    assert call(mic, 'status')['pipeline']['aec']
                    first = 390*n
                    with request(tracker, 'get_history', samples=n, end=first+n) as history:
                        assert history.read() == raw[390].tobytes()
                    with request(tracker, 'subscribe_turn', capture_id=capture,
                                 first=first, button=True) as button:
                        assert button.read(2*n) == center[390].tobytes()
                    assert np.mean(np.concatenate(live).astype(float)**2) < 300**2
            clean = np.concatenate(center).astype(float)
            echo = lanes[:, 6].astype(float) / 2  # Factory calibration.
            early = slice(115*n, 178*n)
            assert np.mean(clean[early]**2) < .12*np.mean(echo[early]**2)
            window = slice(320*n, 399*n)
            db = 10*math.log10(np.sum(echo[window]**2) / max(1, np.sum(clean[window]**2)))
            assert db > 12, db
            # Suppressing the entire mic during playback would fail this check.
            assert np.corrcoef(clean[400*n:432*n], near)[0, 1] > .7
            assert np.mean(np.concatenate(live[55:75]).astype(float)**2) > 300**2
            for i in (433, 435, 437):
                assert np.max(np.abs(center[i]-echo[i*n:i*n+n])) <= .5
            assert call(mic, 'status')['pipeline']['aec']  # Hop 438 recovered.
            muted.set()
            pipe.sendall(raw[0].tobytes())
            assert stream.read(1) == b''
        wait_for(lambda: not reference.exists())
        muted.clear()
    print(f'tracking speaker echo suppressed by {db:.1f} dB, near-end signal preserved')


def exercise(root):
    mic = root / 'mic.sock'
    tracker = root / 'ears.sock'
    latch = root / 'sys/devices/platform/amz_privacy/privacy_state'
    latch.parent.mkdir(parents=True)
    latch.write_text('0\n')
    # Only lane six has energy. Its factory gain halves the amplitude.
    (root / 'miccal.6').write_text('8192\n')
    frame = bytes(19) + struct.pack('<h', 1000) + bytes(6)
    other = bytes(19) + struct.pack('<h', -1000) + bytes(6)
    block = (frame + other) * 128
    (root / 'block').write_bytes(block)
    fake = root / 'tinycap'
    fake.write_text("""#!/usr/bin/env python3
from pathlib import Path
import os, socket, time
base = Path(__file__).parent
if (base / 'feed').is_socket() and not (base / 'echo-done').exists():
    (base / 'echo-done').touch()
    with socket.socket(socket.AF_UNIX) as feed:
        feed.connect(str(base / 'feed'))
        while data := feed.recv(6912):
            os.write(1, data)
    raise SystemExit
with (base / 'opens').open('a') as f:
    f.write('x')
block = (base / 'block').read_bytes()
for _ in range(500):
    os.write(1, block)
    time.sleep(.016)
""")
    fake.chmod(0o700)
    muted = threading.Event()
    cmd = [root / 'tracking/libreecho-micd', '--socket', mic,
           '--tracking-socket', tracker, '--idme-dir', root,
           '--dt-idme-dir', root, '--pcm-path', '/dev/null',
           '--capture-bin', fake, '--mixer-bin', '/usr/bin/true']
    env = dict(os.environ, LE_MIC_DIGITAL_GAIN='100')
    with audio_status(root, muted), subprocess.Popen(
            cmd, env=env, start_new_session=True) as process:
        try:
            wait_for(lambda: mic.is_socket() and tracker.is_socket())
            assert not call(mic, 'status')['capture']['active']
            assert not (root / 'opens').exists()
            call(mic, 'set_mix', mode='single')
            call(mic, 'set_lane', lane=6)
            with request(tracker, 'subscribe_listener') as listener:
                packet = listener.read(3128)
                assert len(packet) == 3128
                # The hybrid listener and standard mono stream must both
                # receive the factory gain, while raw PCM stays untouched.
                assert struct.unpack_from('<256h', packet, 56) == (500, -500) * 128
                status = call(mic, 'status')
                assert status['capture']['active']
                assert status['calibration']['q14'][6] == 8192
                assert status['pipeline']['microphone_lane'] == 6
                assert len(call(mic, 'beams')['beams']) == 12
                with request(mic, 'stream_mono') as mono:
                    assert json.loads(mono.readline())['data']['calibration_applied']
                    samples = struct.unpack('<256h', mono.read(512))
                    assert 450 <= max(samples) <= 550, max(samples)
                    call(mic, 'set_lane', lane=0)
                    wait_for(lambda: mono.read(512) == bytes(512))
                    assert (root / 'opens').read_text() == 'x'
                    muted.set()
                    assert len(mono.read(65536)) < 65536
                    assert len(listener.read(262144)) < 262144
            wait_for(lambda: not call(mic, 'beams')['running'])
            assert not call(mic, 'status')['capture']['active']
            muted.clear()
            check_echo(root, mic, tracker, muted)
            reference = root / 'run/libreecho-audio/aec-reference.sock'
            with contextlib.ExitStack() as stack:
                owner = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
                owner.bind(str(reference))
                raw = stack.enter_context(request(mic, 'stream_raw', channel=6))
                assert json.loads(raw.readline())['data']['channels'] == 9
                assert raw.read(len(block)) == block
                assert (root / 'opens').read_text() == 'xx'
                latch.write_text('1\n')
                assert len(raw.read(524288)) < 524288
            wait_for(lambda: not call(mic, 'beams')['running'])
            # A coexisting listener retains its reference socket through mute.
            assert reference.is_socket()
            with request(tracker, 'subscribe_raw') as blocked:
                assert blocked.read(1) == b''
            assert (root / 'opens').read_text() == 'xx'
            process.terminate()
            assert process.wait(timeout=5) == 0
            assert not mic.exists() and not tracker.exists()
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir='/tmp') as tmp:
        root = Path(tmp)
        subprocess.run(['make', f'BUILD={root}', f'TRACKING_CPPFLAGS=-DPATH_ROOT=\\"{root}\\"',
                        'tracking-micd'], check=True, timeout=60)
        exercise(root)
    print('micd tracking shared capture, calibration, live controls and mute: ok')

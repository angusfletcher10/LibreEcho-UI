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
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))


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


def check_steering(tracker, stream, pipe, capture, end):
    """A nearby talker crosses north. A distant one then speaks alone."""
    import numpy as np
    from tools.micd import scene

    n = 256
    rng = np.random.default_rng(11)
    with request(tracker, 'subscribe_turn', capture_id=capture, first=end-n,
                 azimuth=350, call=True) as turn:
        assert len(turn.read(2*n)) == 2*n
        angles = []
        for bearing in (10, 85, 150, 0):
            voice = rng.normal(0, .003 if bearing in (0, 10) else .05, 70*n)
            raw = scene.pack(scene.project([(voice, bearing)], noise=.0001))
            for i in range(70):
                pipe.sendall(raw[i*n*27:(i+1)*n*27])
                packet = stream.read(3128)
                if angles:
                    assert len(turn.read(2*n)) == 2*n
                assert 1 <= packet[55] <= 36
                angles.append((packet[55]-1)*10)
        assert 10 in angles[:70], angles[:70]
        assert all(min(a, 360-a) <= 40 for a in angles), angles[70:210]
        assert 0 in angles[-20:], angles[-20:]


def check_call_controls(tracker, stream, pipe, capture, end):
    """Output time stays continuous while switching to and from the centre."""
    import numpy as np
    from tools.micd import scene

    n = 256
    rng = np.random.default_rng(15)
    voice = rng.normal(0, .005, 48*n)
    blocks = scene.pack(scene.project([(voice, 0)], noise=.0001))
    for params in (dict(wake=3, action=1), dict(wake=1, action=2),
                   dict(wake=True, action=0), dict(wake=2, action=1, extra=1)):
        with request(tracker, 'call_debug', **params) as reply:
            assert reply.read(1) == b''
    changed = False
    for button in (False, True):
        trigger = dict(button=True) if button else dict(azimuth=350)
        # Set the override before the wake. Compare the buffered samples
        # against the matching live lanes, including Discovery's lookahead.
        with request(tracker, 'call_debug', wake=2, action=1) as reply:
            assert reply.read() == bytes([1])
        recent = []
        for j in range(4):
            pipe.sendall(blocks[j*n*27:(j+1)*n*27])
            recent.append(stream.read(3128))
            end += n
        start = end-3*n
        buffered = (b''.join(row[568:1080] for row in recent[2:]) if button else
                    b''.join(row[56:568] for row in recent[1:]))
        assert any(buffered)
        with request(tracker, 'subscribe_turn', capture_id=capture, first=start,
                     **trigger, call=True) as prior:
            assert prior.read(len(buffered)) == buffered
            for j in range(2):
                pipe.sendall(blocks[j*n*27:(j+1)*n*27])
                packet = stream.read(3128)
                if button or j:
                    assert prior.read(2*n) == (packet[568:1080] if button else recent[-1][56:568])
                recent.append(packet)
                end += n
        with request(tracker, 'call_debug', wake=0, action=0) as reply:
            assert reply.read() == bytes([1])
        with request(tracker, 'subscribe_turn', capture_id=capture, first=end-n,
                     **trigger, call=True) as turn:
            assert len(turn.read(2*n)) == 2*n
            with request(tracker, 'subscribe_render', capture_id=capture, first=end-n) as render:
                for i in range(48):
                    if i in (0, 8, 40):
                        wake, action = {0:(1, 0), 8:(2, 1), 40:(0, 0)}[i]
                        with request(tracker, 'call_debug', wake=wake, action=action) as reply:
                            assert reply.read() == bytes([1])
                        with request(tracker, 'call_settings') as reply:
                            assert reply.read() == bytes([wake, action])
                    if button and i==12:
                        blocks = scene.pack(scene.project([(voice*8, 170)], noise=.0001))
                    pipe.sendall(blocks[i*n*27:(i+1)*n*27])
                    packet = stream.read(3128)
                    sample, cid, magic, beam, mode, ref = struct.unpack_from('<QQIBBB', render.read(536))
                    assert (sample, cid, magic, beam) == (end, capture, 0x3152454c, packet[55])
                    assert mode == ((4 if action else 3) if button else (1, 2, 3)[wake])
                    if mode == 2:
                        assert beam == 36
                    if i:
                        audio = turn.read(2*n)
                        if mode == 3:
                            assert beam == 37 and audio == previous
                        if mode == 4:
                            assert beam != 37 and audio == packet[568:1080]
                            stable = struct.unpack_from('<i', packet, 48)[0]
                            if 150 <= 10*(beam-1) <= 190 and abs(stable-170)>40:
                                changed = True
                    previous = packet[56:568]
                    end += n
    assert changed, 'Discovery call did not show the fast beam change'


def check_render_shift(stream, pipe, render, reference):
    """Playback latency can change without losing a reference packet."""
    import numpy as np

    n = 256
    rng = np.random.default_rng(53)
    speaker = rng.integers(-1500, 1500, size=(360, n), dtype='<i2')
    clean = []
    samples = speaker.ravel()
    raw = np.zeros((n, 9, 3), dtype=np.uint8)
    for i, hop in enumerate(speaker):
        # Exercise a non-hop and non-vector-aligned lag after the switch.
        delay = 11*n if i < 180 else 2*n+3
        first = i*n-delay
        if first >= 0:
            raw[:, :7, 1:] = (samples[first:first+n]//8).view('u1').reshape(n, 1, 2)
        header = struct.pack('<IHHIIHHIQQ', 0x5241454c, 1, 40, 2000+i, 48000,
                             1, n*3, 1, i*n*3, time.clock_gettime_ns(time.CLOCK_MONOTONIC))
        render.sendto(header + hop.repeat(3).tobytes(), str(reference))
        pipe.sendall(raw.tobytes())
        packet = stream.read(3128)
        clean.append(np.frombuffer(packet, '<i2', n, 56))
    # One hop of overlap, 1/8 acoustic gain and 1/2 factory gain.
    for start, lag, minimum in ((37, 11*n, 5), (130, 11*n, 10), (310, 2*n+3, 10)):
        first = start*n-lag
        mic = samples[first:first+48*n].reshape(48,n).astype(float)/16
        remaining = np.array(clean[start+1:start+49], dtype=float)
        db = 10*math.log10(np.sum(mic**2)/max(1, np.sum(remaining**2)))
        assert db > minimum, (start, lag, db)
    print(f'tracking recovered from continuous render delay change, {db:.1f} dB')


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
                        lanes[first*n+delay:end*n, lane] += source[:-delay] // scale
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
                if i == 348:
                    monitor = stack.enter_context(request(tracker, 'subscribe_monitor'))
                    # Barrier before feeding another hop.
                    with request(tracker, 'get_history', samples=n, end=i*n) as history:
                        assert history.read() == raw[i-1].tobytes()
                if i == 350:
                    # Verify the agent's steered connection across the handoff
                    # from eight preroll hops to the live following beam.
                    turn = stack.enter_context(request(tracker, 'subscribe_turn',
                                               capture_id=capture, first=(i-8)*n,
                                               azimuth=90, call=True))
                    steered = np.frombuffer(turn.read(8*2*n), '<i2').astype(float)
                    archive = stack.enter_context(request(tracker, 'subscribe_render',
                                                  capture_id=capture, first=(i-8)*n))
                    with request(tracker, 'get_history', samples=n) as history:
                        assert len(history.read()) == n*27
                    assert np.mean(steered**2) < 300**2
                if i >= 352:
                    live.append(np.frombuffer(turn.read(2*n), '<i2'))
                if i >= 349:
                    block = monitor.read(7776)
                    assert block[:3128] == packet
                    cid, magic, delay, beam, ref = struct.unpack_from('<QIhBB', block, 3128)
                    assert (cid, magic) == (capture, 0x314d454c)
                    assert block[3168:6752] == lanes[(i-1)*n:i*n].T.tobytes()
                    if i <= 350:
                        assert not beam and not ref and not any(block[6752:])
                    if i >= 352:
                        assert 1 <= beam <= 36
                        assert block[6752:7264] == live[-1].tobytes()
                    if i >= 351:
                        copy = archive.read(536)
                        assert struct.unpack_from('<QQIBBB', copy) == (
                            (i-1)*n, capture, 0x3152454c, packet[55], 1, ref)
                        assert copy[24:] == block[7264:]
                        assert block[3164] == 1
                    if i == 399:
                        assert ref and 9*n < delay < 11*n, (ref, delay)
                        assert any(block[7264:])
                    if i == 438:
                        assert not ref and delay == -1 and not any(block[7264:])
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
            turn.close()
            monitor.close()
            check_steering(tracker, stream, pipe, capture, (hops-1)*n)
            assert archive.read(1) == b''
            check_call_controls(tracker, stream, pipe, capture, (hops-1+280)*n)
            check_render_shift(stream, pipe, render, reference)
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
            with request(tracker, 'subscribe_monitor') as idle:
                assert not idle.read(1)
            with request(tracker, 'subscribe_render', capture_id=1, first=0) as idle:
                assert not idle.read(1)
            with request(tracker, 'call_debug', wake=1, action=0) as idle:
                assert not idle.read(1)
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
        src = Path('src/adapter/tracking')
        subprocess.run(['c++', '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-I', src, 'tests/test_tracking_render.cpp', src/'array.cpp',
                        src/'beam.cpp', src/'spatial.cpp', src/'ears.cpp', '-o', root/'render'],
                       check=True, timeout=45)
        subprocess.run([root/'render'], check=True, timeout=12)
        subprocess.run(['make', f'BUILD={root}', f'TRACKING_CPPFLAGS=-DPATH_ROOT=\\"{root}\\"',
                        'tracking-micd'], check=True, timeout=60)
        exercise(root)
    print('micd tracking shared capture, calibration, live controls and mute: ok')

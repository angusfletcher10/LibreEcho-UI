"""Exercise the two micd sockets with a paced, single-owner fake capture."""
import contextlib
import json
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
import os, time
base = Path(__file__).parent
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
            with request(mic, 'stream_raw', channel=6) as raw:
                assert json.loads(raw.readline())['data']['channels'] == 9
                assert raw.read(len(block)) == block
                assert (root / 'opens').read_text() == 'xx'
                latch.write_text('1\n')
                assert len(raw.read(524288)) < 524288
            wait_for(lambda: not call(mic, 'beams')['running'])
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

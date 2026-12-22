"""Read the Dot's private streams through the Mac's USB ADB server."""
from collections import deque
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import select
import socket
import struct
import subprocess
import time

HOP = 256
MONO = HOP * 2
LISTENER = 3128
AGENT = 24 + MONO
RAW = HOP * 27
WAKE = '/run/libreecho/wakeword.sock'


def device_path():
    # Only attach to an existing, running biscuit capture. No daemon starts,
    # port forwarding, files or controls on the Dot.
    check = ('grep -qx target_id=biscuit /etc/libreecho/target && '
             'grep -q RUNNING /proc/asound/card0/pcm24c/sub0/status && '
             'for s in /run/libreecho/hybrid.*/ears.sock; do '
             'if test -S "$s"; then printf "%s\\n" "$s"; fi; done')
    path = subprocess.check_output(['adb', '-d', 'shell', check], timeout=4,
                                   text=True, stderr=subprocess.DEVNULL).strip()
    if not re.fullmatch(r'/run/libreecho/hybrid\.[A-Za-z0-9]+/ears\.sock', path):
        raise ConnectionError('No active Dot listener')
    return path


def adb_command(sock, command):
    payload = command.encode('ascii')
    sock.sendall(f'{len(payload):04x}'.encode('ascii') + payload)
    result = bytearray()
    while len(result) < 4:
        part = sock.recv(4-len(result))
        if not part:
            raise ConnectionError('ADB disconnected')
        result.extend(part)
    if result != b'OKAY':
        raise ConnectionError('USB service unavailable')


def open_stream(stack, path, command):
    sock = stack.enter_context(socket.create_connection(('127.0.0.1', 5037), timeout=2))
    adb_command(sock, 'host:transport-usb')
    adb_command(sock, 'localfilesystem:'+path)
    sock.sendall(('{"v":1,"id":1,"cmd":"'+command+'","args":{}}\n').encode('ascii'))
    return sock


def unpack_listener(block):
    # listener.h. The discovery beam is delayed by one hop.
    sample, version, count, *values = struct.unpack_from('<Q11i', block)
    if version != 1 or not 0 <= count <= 4 or sample % HOP:
        raise ValueError('Unsupported listener packet')
    sources = [{'id': values[i], 'angle': values[4+i]} for i in range(count)]
    if (any(s['id'] <= 0 or not 0 <= s['angle'] < 360 for s in sources)
            or len({s['id'] for s in sources}) != count):
        raise ValueError('Bad source list')
    pcm = [block[j:j+MONO] for j in range(56, 56+(count+2)*MONO, MONO)]
    return sample, sources, values[-1], pcm


def raw_blocks(buf):
    """Parse stream_sources without scanning binary PCM for newlines."""
    while buf:
        end = buf.find(b'\n', 0, 512)
        if end < 0:
            if len(buf) >= 512:
                raise ValueError('Invalid raw header')
            return
        header = json.loads(buf[:end])
        if header['type'] in ('source_added', 'source_removed'):
            del buf[:end+1]
            continue
        sources = header['sources']
        if (header['type'] != 'audio' or header['raw_bytes'] != RAW or
                header['samples'] != HOP or len(sources) > 3):
            raise ValueError('Invalid raw block')
        size = end+1+RAW+len(sources)*MONO
        if len(buf) < size:
            return
        raw = bytes(buf[end+1:end+1+RAW])
        tracks = bytes(buf[end+1+RAW:size])
        del buf[:size]
        yield header['sample'], sources, raw, tracks


def microphone(raw, lane):
    pcm = bytearray(MONO)
    pcm[::2] = raw[lane*3+1::27]
    pcm[1::2] = raw[lane*3+2::27]
    return bytes(pcm)


def packet(meta, channels):
    # JSON length, payload length, JSON, then 256 PCM16LE samples per channel.
    header = json.dumps(meta, separators=(',', ':'), allow_nan=False).encode()
    return struct.pack('<II', len(header), MONO*len(channels)) + header + b''.join(channels)


class WakeTrace:
    """One optional host detector per capture. Keep USB usable if it fails."""

    def __init__(self, stack, build=Path(__file__).resolve().parents[1]/'build'):
        self.sock = None
        binary = build/'wake-trace'
        if not binary.is_file():
            return
        runtime = os.environ.get('ORT_LIB', build/'ort/lib/libonnxruntime.dylib')
        models = os.environ.get('MODELS', build/'oww')
        helper = stack.enter_context(ExitStack())
        try:
            host, child = socket.socketpair()
            helper.enter_context(host)
            with child:
                proc = subprocess.Popen([binary, runtime, models], stdin=child, stdout=child)
            helper.callback(self.stop, proc)
            host.settimeout(3)
            self.reader = helper.enter_context(host.makefile('rb'))
            if self.reader.readline(32) == b'ready\n':
                host.settimeout(.15)
                self.sock = host
                self.helper = helper
                return
        except OSError:
            pass
        helper.close()

    @staticmethod
    def stop(proc):
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=.5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=1)

    def push(self, block, sample):
        if self.sock is None:
            return None
        try:
            self.sock.sendall(block)
            if sample and sample % (5*HOP) == 0:
                result = json.loads(self.reader.readline(1024))
                if isinstance(result, dict) and result.get('sample') == sample:
                    return result
                raise ValueError('Unaligned detector')
        except (ValueError, OSError):
            self.helper.close()
            self.sock = None
        return None


class Align:
    """Join peers on the capture clock. Never substitute a different speaker."""

    def __init__(self, trace=None):
        self.trace = trace
        self.listeners = deque()
        self.raw = deque(maxlen=16)
        self.agent = {}
        self.wakes = []
        self.offset = None
        self.last = None

    def accept(self, name, buf):
        if name == 'raw':
            self.raw.extend(raw_blocks(buf))
        elif name == 'wake':
            while b'\n' in buf:
                line, _, rest = buf.partition(b'\n')
                buf[:] = rest
                message = json.loads(line)
                if message.get('event') == 'wake_detected':
                    data = message['data']
                    wake = [int(data['detection_sample']), int(data['source_id']),
                            int(data['azimuth_deg']), data['model'] == 'button']
                    score = data.get('score')
                    if not wake[3] and isinstance(score, (float, int)) and 0 <= score <= 1:
                        wake.append(score)
                    self.wakes.append(wake)
        elif name == 'agent':
            while len(buf) >= AGENT:
                magic, version, _, start, count = struct.unpack_from('<IHHQI', buf)
                if (magic, version, count) != (0x3153564c, 1, HOP):
                    raise ValueError('Invalid agent packet')
                self.agent[start] = bytes(buf[24:AGENT])
                del buf[:AGENT]
                if len(self.agent) > 24:
                    self.agent.pop(next(iter(self.agent)))
        else:
            while len(buf) >= LISTENER:
                block = bytes(buf[:LISTENER])
                frame = unpack_listener(block)
                if self.last is not None and frame[0] != self.last + HOP:
                    raise ValueError('Capture interrupted')
                self.last = frame[0]
                trace = self.trace.push(block, self.last) if self.trace else None
                self.listeners.append((frame, trace))
                del buf[:LISTENER]
        if len(buf) > 16384:
            raise ValueError('Unexpected packet length')

    def render(self):
        # Leave 48 ms for different USB connection schedules and discovery.
        while len(self.listeners) > 3:
            (sample, sources, _, pcm), trace = self.listeners.popleft()
            _, _, angle, following = self.listeners[0][0]
            channels = [pcm[0], following[1], *pcm[2:]]
            meta = dict(sample=sample, sources=sources, bearing=angle, wakes=self.wakes)
            self.wakes = []
            if trace:
                meta['trace'] = trace
            if sample in self.agent:
                channels.append(self.agent.pop(sample))
                meta['agent'] = True
            # stream_sources numbers hops relative to subscription. Establish
            # its offset via identical source PCM or the uncalibrated center.
            for local, items, raw, tracks in self.raw:
                if self.offset is not None and sample-local != self.offset:
                    continue
                if [s['id'] for s in sources] != [s['id'] for s in items]:
                    continue
                if items and tracks != b''.join(pcm[2:]):
                    continue
                if self.offset is None:
                    if not (items and any(tracks)) and not (any(pcm[0]) and microphone(raw, 6) == pcm[0]):
                        continue
                    self.offset = sample-local
                for src, item in zip(sources, items):
                    src.update(snr=item.get('snr_db'), held=bool(item.get('held')))
                channels.extend(microphone(raw, lane) for lane in range(7))
                meta['raw'] = True
                break
            yield packet(meta, channels)


def live(cancelled):
    path = device_path()
    with ExitStack() as stack:
        sync = Align(WakeTrace(stack))
        sockets = {}
        for key, target, cmd in [('wake', WAKE, 'subscribe'), ('agent', WAKE, 'stream_audio'),
                                 ('raw', path, 'stream_sources'), ('ears', path, 'subscribe_listener')]:
            try:
                sockets[open_stream(stack, target, cmd)] = key
            except OSError:
                if key == 'ears':
                    raise
        buffers = {key: bytearray() for key in sockets.values()}
        awaiting_ack = {'agent', 'wake'}
        deadline = time.monotonic()+2
        while not cancelled():
            ready, _, _ = select.select(list(sockets), [], [], .2)
            for sock in ready:
                key = sockets[sock]
                data = sock.recv(65536)
                if not data:
                    if key == 'ears':
                        raise ConnectionError('Capture stopped')
                    del sockets[sock]
                    sock.close()
                    continue
                buf = buffers[key]
                buf.extend(data)
                if key in awaiting_ack:
                    if b'\n' not in buf and len(buf) < 1024:
                        continue
                    line, _, rest = buf.partition(b'\n')
                    if not json.loads(line).get('ok'):
                        raise ValueError('Subscription rejected')
                    awaiting_ack.remove(key)
                    buf[:] = rest
                sync.accept(key, buf)
            for block in sync.render():
                deadline = time.monotonic()+1.2
                yield block
            if time.monotonic() > deadline:
                raise TimeoutError('Dot stopped sending audio')

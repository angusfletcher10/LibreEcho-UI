"""Read private micd streams and recent audio with the standard library."""
from contextlib import contextmanager
import json
import socket

RATE, HOP, RAW_STRIDE = 16000, 256, 9*3


def _read(stream, size):
    data = stream.read(size)
    if len(data) != size:
        raise EOFError('truncated micd audio block')
    return data


def _messages(stream):
    while line := stream.readline(512):
        if not line.endswith(b'\n'):
            raise EOFError('incomplete micd header')
        message = json.loads(line)
        if message['type'] == 'audio':
            if (message['samples'] != HOP or message['raw_bytes'] != HOP*RAW_STRIDE
                    or len(message['sources']) > 3):
                raise ValueError('unexpected micd block size')
            message['raw'] = _read(stream, message['raw_bytes'])
            for source in message['sources']:
                source['pcm'] = _read(stream, message['samples']*2)
        elif message['type'] not in ('source_added', 'source_removed'):
            raise ValueError('unknown micd message')
        yield message


@contextmanager
def _request(path, command, args, timeout):
    request = {'v': 1, 'id': 1, 'cmd': command, 'args': args}
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(timeout)
        client.connect(str(path))
        client.sendall((json.dumps(request, separators=(',', ':'))+'\n').encode('ascii'))
        with client.makefile('rb') as stream:
            yield stream


@contextmanager
def subscribe(path, timeout=3):
    """Yield an iterator over events and complete, time-aligned audio blocks."""
    with _request(path, 'stream_sources', {}, timeout) as stream:
        yield _messages(stream)


def _blocks(stream, size):
    while block := stream.read(size):
        if len(block) != size:
            raise EOFError('truncated micd audio block')
        yield block


@contextmanager
def _subscribe(path, command, args, stride, timeout):
    with _request(path, command, args, timeout) as stream:
        yield _blocks(stream, HOP*stride)


def _integer(name, value, low, high):
    if type(value) is not int or not low <= value <= high:
        raise ValueError(f'{name} must be an integer in {low}..{high}')
    return value


def subscribe_source(path, id, timeout=3):
    """Read 256-sample PCM16LE blocks until this live track ID disappears."""
    args = {'id': _integer('id', id, 1, 2**31-1)}
    return _subscribe(path, 'subscribe_source', args, 2, timeout)


def hold_source(path, id, duration=5, timeout=3):
    """Retain an active ID for up to 30 seconds. Zero releases it immediately.

    The latest request sets the duration. A lease never starts capture.
    """
    if type(duration) not in (float, int) or not 0 <= duration <= 30:
        raise ValueError('duration must be in [0, 30] seconds')
    args = {'id': _integer('id', id, 1, 2**31-1),
            'ms': max(1, round(duration*1000)) if duration else 0}
    with _request(path, 'hold_source', args, timeout) as stream:
        if stream.read(1) != b'\x01':
            raise LookupError('source is no longer active')


def subscribe_direction(path, azimuth, follow=False, timeout=3):
    """Read PCM16LE at a fixed bearing, or follow a track near that bearing."""
    args = {'azimuth': _integer('azimuth', azimuth, 0, 359)}
    if follow:
        args['follow'] = True
    return _subscribe(path, 'subscribe_direction', args, 2, timeout)


def subscribe_raw(path, timeout=3):
    """Read 256-frame blocks of nine interleaved, unmodified S24_3LE lanes."""
    return _subscribe(path, 'subscribe_raw', {}, RAW_STRIDE, timeout)


def get_history(path, duration=3, azimuth=None, end=None, timeout=3):
    """Fetch up to three seconds of raw or fixed-bearing audio without opening capture.

    Duration is in seconds. The optional end is an exclusive session sample
    index. An unavailable interval or idle capture returns empty bytes.
    """
    if type(duration) not in (int, float) or not 0 < duration <= 3:
        raise ValueError('duration must be in (0, 3] seconds')
    samples = _integer('samples', round(duration*RATE), 1, 3*RATE)
    args = {'samples': samples}
    if azimuth is not None:
        args['azimuth'] = _integer('azimuth', azimuth, 0, 359)
    if end is not None:
        args['end'] = _integer('end', end, samples, 2**64-1)
    stride = RAW_STRIDE if azimuth is None else 2
    with _request(path, 'get_history', args, timeout) as stream:
        data = stream.read(samples*stride+1)
    if len(data) > samples*stride or len(data) % stride:
        raise ValueError('invalid micd history size')
    if end is not None and data and len(data) != samples*stride:
        raise EOFError('truncated micd history')
    return data

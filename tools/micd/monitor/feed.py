"""Read the Dot's private streams through the Mac's USB ADB server."""
from collections import deque
from contextlib import ExitStack
import json
import re
import select
import socket
import struct
import subprocess
import time

HOP = 256
MONO = HOP * 2
LISTENER = 3128
MONITOR = 7776
AGENT = 24 + MONO
RAW = HOP * 27
WAKE = '/run/libreecho/wakeword.sock'
AGENT_SOCKET = '/run/libreecho/agent.sock'
MEDIA = ('sent', 'received', 'lost', 'late', 'reordered', 'concealed_ms',
         'jitter_ms', 'queued_ms', 'peak_ms', 'skipped_ms', 'stalls', 'mic_peak',
         'mic_rms', 'limited', 'first_packet_ms', 'first_play_ms')


def capture_id(value):
    # The monotonically increasing nanosecond ID can exceed JS Number precision.
    if (not isinstance(value, str) or not re.fullmatch(r'[1-9][0-9]{0,18}', value)
            or int(value) >= 2**63):
        raise ValueError('Invalid capture clock')
    return value


def conversation(row):
    """Only pass known diagnostics across the browser boundary."""
    if not isinstance(row, dict) or row.get('state') not in ('connecting', 'connected', 'local', 'ended'):
        raise ValueError('Invalid state')
    keys = ('started_ms', 'trigger_sample', 'source_id', 'azimuth_deg', 'elapsed_ms',
            'ready_ms', 'queue_ms', 'peak_ms', 'sent_ms', 'write_errno', 'changes')
    if any(type(row.get(k)) is not int or not -1 <= row[k] < 2**53 for k in keys):
        raise ValueError('Invalid counter')
    reason = row.get('reason')
    if reason not in ('', 'wake-disconnected', 'button', 'standby', 'transport-ended',
                      'transport-error', 'connect-timeout', 'transport-stalled', 'transport-unavailable',
                      'startup-overflow', 'capture-ended', 'gap', 'timeout', 'stop'):
        raise ValueError('Invalid stop reason')
    speakers = row.get('speakers')
    if (not isinstance(speakers, list) or len(speakers) > 16 or
            any(not isinstance(s, list) or len(s) != 2 or type(s[0]) is not int or
                not 0 <= s[0] <= row['elapsed_ms'] or s[1] not in ('U', 'A') for s in speakers)):
        raise ValueError('Invalid speaker events')
    result = dict({k: row[k] for k in keys}, state=row['state'], reason=reason, speakers=speakers)
    if 'capture_id' in row:
        result['capture_id'] = capture_id(row['capture_id'])
        for key, limit in (('fragments', 1536), ('dropped', 2**32-1), ('emitted_sample', 2**53-1)):
            if type(row.get(key)) is not int or not 0 <= row[key] <= limit:
                raise ValueError('Invalid conversation counter')
            result[key] = row[key]
    for key, limit in (('events', 1536), ('events_dropped', 2**32-1)):
        if key in row:
            if type(row[key]) is not int or not 0 <= row[key] <= limit:
                raise ValueError('Invalid event count')
            result[key] = row[key]
    media = row.get('media')
    if media is not None:
        if not isinstance(media, dict) or any(type(media.get(k)) is not int or
                not (-1 if k.startswith('first_') else 0) <= media[k] < 2**32 for k in MEDIA):
            raise ValueError('Invalid media counters')
        result['media'] = {k: media[k] for k in MEDIA}
        for key in ('primed_ms', 'fifo_ms', 'low_ms', 'fifo_empty', 'longest_gap_ms',
                    'offer_ms', 'exchange_ms', 'ice_ms', 'track_ms', 'events_ms',
                    'prepared_ms', 'batch_ms', 'batch_send_ms', 'padded_ms', 'trimmed_ms'):
            if key in media and type(media[key]) is int and -1 <= media[key] < 2**32:
                result['media'][key] = media[key]
    return result


def transcript_key(body):
    if not isinstance(body, dict) or set(body) != {'started_ms', 'trigger_sample', 'capture_id', 'cursor'}:
        raise ValueError('Invalid transcript request')
    for name in ('started_ms', 'trigger_sample', 'cursor'):
        if type(body[name]) is not int or not 0 <= body[name] < 2**53:
            raise ValueError('Invalid transcript cursor')
    if not body['started_ms'] or body['cursor'] > 1536:
        raise ValueError('Invalid transcript position')
    return dict(body, capture_id=int(capture_id(body['capture_id'])))


def transcript_page(key, events=False):
    # Calls have independent timelines. An expired ID must never read the
    # current call, even when the client is still paging an earlier call.
    with ExitStack() as stack:
        args = dict(key, events=True) if events else key
        sock = open_stream(stack, AGENT_SOCKET, 'conversation_transcript', args)
        sock.settimeout(.6)
        reply = json.loads(stack.enter_context(sock.makefile('rb')).readline(4096))
    if not reply['ok']:
        return None
    page = reply['data']
    identity = dict(key, capture_id=str(key['capture_id']))
    if any(page.get(k) != v for k, v in identity.items()):
        raise ValueError('Transcript clock mismatch')
    field = 'events' if events else 'deltas'
    count, end, rows = page.get('count'), page.get('next'), page.get(field)
    if (type(count) is not int or type(end) is not int or
            not key['cursor'] <= end <= count <= 1536 or
            not isinstance(rows, list) or len(rows) != end-key['cursor'] or
            len(rows)>48 or (not rows and end<count)):
        raise ValueError('Invalid transcript page')
    validate_rows(rows, events)
    return dict(identity, next=end, count=count, **{field: rows})


def validate_rows(rows, events=False):
    if not isinstance(rows, list) or len(rows)>1536:
        raise ValueError('Bad timeline')
    for row in rows:
        if events:
            if (not isinstance(row, list) or len(row) != 3 or
                    type(row[0]) is not int or not 0 <= row[0] <= 125000 or
                    not isinstance(row[1], str) or not re.fullmatch('[a-z][a-z0-9_.]{0,55}', row[1]) or
                    type(row[2]) is not int or not -1 <= row[2] < 2**31):
                raise ValueError('Bad event')
            continue
        if (not isinstance(row, list) or len(row) != 5 or row[0] not in ('U', 'A') or
                any(type(t) is not int for t in row[1:4]) or
                not (0 <= row[1] <= row[2] < 2**31 or row[1] == row[2] == -1) or
                not 0 <= row[3] <= 125000 or not isinstance(row[4], str) or
                not 0 < len(row[4].encode('utf-8')) <= 1007):
            raise ValueError('Invalid transcript fragment')


def current_conversation():
    with ExitStack() as stack:
        sock = open_stream(stack, AGENT_SOCKET, 'conversation')
        sock.settimeout(.6)
        stream = stack.enter_context(sock.makefile('rb'))
        reply = json.loads(stream.readline(4096))
        if not reply['ok']:
            raise ValueError('Diagnostics unavailable')
        row = reply['data']
        return None if row.get('state') == 'idle' else conversation(row)


def saved_conversations():
    # Independent of microphone state. Only read the fixed private file.
    cmd = ('grep -qx target_id=biscuit /etc/libreecho/target && '
           'f=/data/libreecho/agentd/conversations.jsonl && '
           'if test -f "$f" && ! test -L "$f"; then head -c 40960 "$f"; fi')
    data = subprocess.check_output(['adb', '-d', 'shell', cmd], timeout=3,
                                   stderr=subprocess.DEVNULL)
    result = []
    for line in data.splitlines()[:20]:
        try:
            item = conversation(json.loads(line))
            if item['state'] == 'ended':
                result.append(item)
        except (ValueError, TypeError, RecursionError):
            continue
    return result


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


def open_stream(stack, path, command, args=None):
    sock = stack.enter_context(socket.create_connection(('127.0.0.1', 5037), timeout=2))
    adb_command(sock, 'host:transport-usb')
    adb_command(sock, 'localfilesystem:'+path)
    request = dict(v=1, id=1, cmd=command, args=args or {})
    sock.sendall(json.dumps(request, separators=(',', ':')).encode('ascii')+b'\n')
    return sock


def debug_settings(body):
    if (not isinstance(body, dict) or set(body) != {'wake', 'action'} or
            type(body['wake']) is not int or body['wake'] not in (0, 1, 2) or
            type(body['action']) is not int or body['action'] not in (0, 1)):
        raise ValueError('Invalid call controls')
    return dict(wake=body['wake'], action=body['action'])


def read_debug():
    with ExitStack() as stack:
        sock = open_stream(stack, device_path(), 'call_settings')
        sock.settimeout(.6)
        result = stack.enter_context(sock.makefile('rb')).read(2)
        if len(result) != 2:
            raise ValueError('Call controls unavailable')
        return debug_settings(dict(wake=result[0], action=result[1]))


def set_debug(settings, *, renew=False):
    settings = debug_settings(settings)
    if renew:
        # The server holds the same lock for changes, restores and renewals.
        # Never replay an expired override or undo another tab's choice.
        current = read_debug()
        if current != settings or not any(current.values()):
            return current
    with ExitStack() as stack:
        sock = open_stream(stack, device_path(), 'call_debug', settings)
        sock.settimeout(.6)
        if sock.recv(1) != bytes([1]):
            raise ValueError('Call controls unavailable')
    return settings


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
    if block[55] > 37:
        raise ValueError('Bad call direction')
    return sample, sources, values[-1], pcm, block[55]


def unpack_monitor(block, sources, call):
    # tracking/stream.cpp Monitor. SNR follows the compact Listener ID list.
    capture, magic, delay, turn, render, *data = struct.unpack_from('<QIhBB4f4B', block, LISTENER)
    mode = block[3164]
    if (magic != 0x314d454c or not capture or not -1 <= delay <= 4000 or
            turn > 37 or render > 1 or (turn or render) and not call or
            mode > 4 or mode and (not call or turn not in (0, call) or
                                  (mode == 3) != (call == 37)) or
            not mode and (turn == 37) != (call == 37)):
        raise ValueError('Invalid call audio header')
    for i, source in enumerate(sources):
        if not -40 <= data[i] <= 40 or data[4+i] > 1:
            raise ValueError('Invalid source data')
        source.update(snr=round(data[i], 1), held=bool(data[4+i]))
    return dict(capture_id=str(capture), delay=delay, mode=mode, turn=turn,
                raw=[block[j:j+MONO] for j in range(3168, 6752, MONO)],
                mic=block[6752:7264] if turn else None,
                speaker=block[7264:] if render else None)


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


class Align:
    """Join peers on the capture clock. Never substitute a different speaker."""

    def __init__(self):
        self.traces = deque(maxlen=32)
        self.listeners = deque()
        self.raw = deque(maxlen=16)
        self.agent = {}
        self.wakes = []
        self.offset = None
        self.last = None

    def accept(self, name, buf):
        if name == 'raw':
            self.raw.extend(raw_blocks(buf))
        elif name == 'trace':
            while b'\n' in buf:
                line, _, rest = buf.partition(b'\n')
                buf[:] = rest
                self.traces.append(json.loads(line))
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
            size = MONITOR if name == 'monitor' else LISTENER
            while len(buf) >= size:
                block = bytes(buf[:size])
                frame = unpack_listener(block)
                monitor = unpack_monitor(block, frame[1], frame[4]) if name == 'monitor' else None
                if self.last is not None and frame[0] != self.last + HOP:
                    raise ValueError('Capture interrupted')
                self.last = frame[0]
                self.listeners.append((*frame, monitor))
                del buf[:size]
        if len(buf) > 16384:
            raise ValueError('Unexpected packet length')

    def render(self):
        # Leave 48 ms for different USB connection schedules and discovery.
        while len(self.listeners) > 3:
            sample, sources, _, pcm, call, monitor = self.listeners.popleft()
            _, _, angle, following, next_call, after = self.listeners[0]
            channels = [pcm[0], following[1], *pcm[2:]]
            meta = dict(sample=sample, sources=sources, bearing=angle, wakes=self.wakes)
            if call:
                meta['call'] = call
            self.wakes = []
            # Inference can finish after its audio has been sent. The browser
            # places each row by its own sample index, never by USB arrival.
            if self.traces:
                meta['traces'] = [self.traces.popleft() for _ in range(min(8, len(self.traces)))]
            if sample in self.agent:
                channels.append(self.agent.pop(sample))
                meta['agent'] = True
            if monitor:
                meta.update(raw=True, capture_id=monitor['capture_id'])
                channels.extend(monitor['raw'])
                # Controls-capable micd aligns every mode to one hop of
                # lookahead. A new call starts with an empty priming frame.
                # Older builds delay only the directional stream.
                mic = None
                if monitor['mode']:
                    meta['call_mode'] = monitor['mode']
                    if after and after['turn'] and after['mode']:
                        meta.update(call=after['turn'], call_mode=after['mode'])
                        mic = after['mic']
                elif call == 37:
                    mic = monitor['mic']
                elif 0 < call < 37 and 0 < next_call < 37 and after:
                    mic = after['mic']
                if mic:
                    meta['uplink'] = True
                    channels.append(mic)
                if monitor['speaker']:
                    meta.update(speaker=True, aec_delay=monitor['delay'])
                    channels.append(monitor['speaker'])
                yield packet(meta, channels)
                continue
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
        sync = Align()
        sockets = {}
        streams = [('wake', WAKE, 'subscribe'), ('agent', WAKE, 'stream_audio'),
                   ('trace', WAKE, 'subscribe_trace')]
        monitor = open_stream(stack, path, 'subscribe_monitor')
        if monitor.recv(1, socket.MSG_PEEK):
            sockets[monitor] = 'monitor'
        else:
            # Older micd closes an unknown subscription without sending data.
            monitor.close()
            streams += [('raw', path, 'stream_sources'), ('ears', path, 'subscribe_listener')]
        for key, target, cmd in streams:
            try:
                sockets[open_stream(stack, target, cmd)] = key
            except OSError:
                if key == 'ears':
                    raise
        buffers = {key: bytearray() for key in sockets.values()}
        awaiting_ack = {'agent', 'wake', 'trace'}
        deadline = time.monotonic()+2
        while not cancelled():
            ready, _, _ = select.select(list(sockets), [], [], .2)
            for sock in ready:
                key = sockets[sock]
                data = sock.recv(65536)
                if not data:
                    if key in ('ears', 'monitor'):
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
                        if key == 'trace':  # Older listeners have no score feed.
                            del sockets[sock]
                            sock.close()
                            continue
                        raise ValueError('Subscription rejected')
                    awaiting_ack.remove(key)
                    buf[:] = rest
                sync.accept(key, buf)
            for block in sync.render():
                deadline = time.monotonic()+1.2
                yield block
            if time.monotonic() > deadline:
                raise TimeoutError('Dot stopped sending audio')

"""Exercise actual tracking micd, waked and agentd with a synthetic wake score."""
from contextlib import contextmanager, ExitStack
import os
from pathlib import Path
import json
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

from test_mic_tracking import audio_status, call, request, wait_for


@contextmanager
def child(argv):
    proc = subprocess.Popen(argv, stdout=subprocess.PIPE, bufsize=0, start_new_session=True)
    try:
        yield proc
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, signal.SIGTERM)
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait(timeout=2)
        proc.stdout.close()


def expect(proc, prefix):
    assert select.select([proc.stdout], [], [], 4)[0], f'timed out waiting for {prefix}'
    line = proc.stdout.readline().decode().strip()
    assert line.startswith(prefix), (prefix, line, proc.poll())
    return dict(field.split('=') for field in line.split()[1:])


def feedback(server, name):
    with server.accept()[0] as conn:
        conn.settimeout(1)
        with conn.makefile('rb') as stream:
            msg = json.loads(stream.readline())
        assert msg['cmd'] == 'pattern'
        assert msg['args']['owner'] == 'agent-session'
        assert msg['args']['name'] == name


def build(root):
    flags = ['CFLAGS=-O2 -D_DARWIN_C_SOURCE -Dst_mtim=st_mtimespec'] if sys.platform == 'darwin' else []
    # Force a short first microphone write, then two retryable errors.
    # Verify that the rest of that same frame follows byte for byte.
    (root/'short_send.h').write_text("""
#include <sys/socket.h>
#include <errno.h>
#include <assert.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
static inline ssize_t test_send(int fd, const void *p, size_t n, int flags) {
    static int step;
    static int granted;
    static char frame[640];
    if (n==8 && !memcmp(p,"G",1)) granted = 1;
    if (n>=5*sizeof(frame)) {
        int done = open(granted ? LE_AGENT_RTC ".drained" : LE_AGENT_RTC ".batched",
                        O_CREAT | O_WRONLY, 0600);
        assert(done>=0);
        close(done);
    }
    if (!step && n == sizeof(frame)) {
        memcpy(frame,p,n);
        ++step;
        return send(fd,p,13,flags);
    }
    if (step >= 1 && step <= 3 && n >= sizeof(frame)-13) {
        assert(n == sizeof(frame)-13 && !memcmp(p,frame+13,n));
        if (step++ < 3) {
            errno = step == 2 ? EAGAIN : EINTR;
            return -1;
        }
        int done = open(LE_AGENT_RTC ".retried", O_CREAT | O_WRONLY, 0600);
        assert(done>=0);
        close(done);
    }
    return send(fd,p,n,flags);
}
#define send test_send
""")
    subprocess.run(['make', '-j4', f'BUILD={root}', f'TRACKING_CPPFLAGS=-DPATH_ROOT=\\"{root}\\"',
                    f'CXXFLAGS=-DLE_AGENT_KEY=\\"{root}/key\\" -DLE_AGENT_RTC=\\"{root}/rtc\\" '
                    f'-DLE_AGENT_CONVERSATIONS=\\"{root}/conversations.jsonl\\" -include {root}/short_send.h',
                    *flags, 'tracking-micd', f'{root}/libreecho-agentd'], check=True, timeout=90)
    # Replace only the ONNX classifier. Real detector still requires sustained
    # audio, multiple supporting scores and the normal arbitration interval.
    model = root/'model.cpp'
    model.write_text("""
#include "model.h"
struct TestModel final : Model {
    void reset(History &h) const override { h = {}; }
    float score(History &h, const int16_t *) override {
        ++h.frames;
        return h.frames == 7 || h.frames == 8 ? .95f : 0.f;
    }
};
std::unique_ptr<Model> model_open(const char *, const char *) {
    return std::make_unique<TestModel>();
}
""")
    wake = Path('src/adapter/tracking/wake')
    sources = [src for src in sorted(wake.glob('*.cpp')) if src.name != 'model.cpp']
    subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-D_DARWIN_C_SOURCE',
                    '-D_POSIX_C_SOURCE=200809L', f'-DPATH_ROOT="{root}"', '-I', wake,
                    *sources, wake.parent/'capture.cpp', model, '-pthread', '-lm', '-o', root/'waked'],
                   check=True, timeout=45)


def check_call_display(agent, wake, led, display, muted):
    root = wake.parent.parent

    def worker():
        marker = root/'streaming'
        wait_for(marker.exists)
        pid = int(marker.read_text())
        marker.unlink()
        return pid

    def stopped(pid):
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        raise AssertionError('WebRTC worker survived capture shutdown')

    # Observe the real micd -> waked -> ringd datagrams. Keep the LED
    # fallback socket open to catch patterns that would hide the call.
    def snapshot(predicate):
        deadline = time.monotonic()+3
        while time.monotonic() < deadline:
            _, version, count, *fields = struct.unpack('<q10i', display.recv(64))
            assert version == 0x52494e03
            if predicate(count, fields[-2]):
                return
        raise AssertionError('missing ring update')

    snapshot(lambda count, call: 1 <= call <= 36)
    first = worker()
    def snapshot_call():
        return call(wake.parent/'agent', 'conversation')
    wait_for(lambda: snapshot_call()['changes'] == 2)
    current = snapshot_call()
    assert current['state'] == 'connected' and current['ready_ms'] >= 2000
    assert current['sent_ms'] >= 3000 and current['peak_ms'] >= 440
    assert (root/'rtc.batched').exists() and (root/'rtc.drained').exists()
    assert current['peak_ms'] > 0 and current['sent_ms'] >= 20
    assert [s for _, s in current['speakers']] == ['U', 'A']
    assert current['azimuth_deg'] >= 0
    assert current['emitted_sample'] >= current['trigger_sample']
    assert current['fragments'] == 7 and current['dropped'] == 1
    key = dict(started_ms=current['started_ms'], capture_id=int(current['capture_id']),
               trigger_sample=current['trigger_sample'])
    def page(cursor):
        return call(wake.parent/'agent', 'conversation_transcript', **key, cursor=cursor)
    rows = []
    while len(rows) < current['fragments']:
        p = page(len(rows))
        assert p['cursor'] == len(rows) and p['next'] > len(rows)
        assert p['count'] == current['fragments']
        rows.extend(p['deltas'])
        assert len(rows) == p['next']
    assert page(0)['next'] < len(rows)  # No silent truncation at the socket limit.
    assert page(len(rows))['deltas'] == []
    assert rows[0][:3] == ['U', 0, 25] and rows[0][4] == ' private text\n💬'
    assert ''.join(r[4] for r in rows[1:3]) == ' red red'
    assert rows[-1][0] == 'A' and rows[-1][4] == '"'*900
    for change in (dict(capture_id=key['capture_id']+1), dict(started_ms=1),
                   dict(trigger_sample=-1), dict(cursor=999)):
        with request(wake.parent/'agent', 'conversation_transcript',
                     **(key | dict(cursor=0) | change)) as reply:
            assert not json.loads(reply.readline())['ok']
    assert not select.select([led], [], [], 0)[0], 'cyan pattern obscures the call'
    # Don't carry the injected retry across a cancelled session. Prove
    # that this worker actually observed the short-write branch.
    wait_for((root/'rtc.retried').exists)
    assert call(wake, 'listen')['listening']
    expect(agent, 'idle reason=button')
    stopped(first)
    assert snapshot_call()['reason'] == 'button'
    history = root/'conversations.jsonl'
    wait_for(history.exists)
    first_record = history.read_text()
    assert 'private text' not in first_record and 'deltas' not in first_record
    assert page(0)['deltas'][0] == rows[0]
    assert json.loads(first_record) == snapshot_call()
    folder = root/'conversations.jsonl.d'
    assert folder.stat().st_mode & 0o777 == 0o700
    stem = '{started_ms}-{capture_id}-{trigger_sample}'.format(**current)
    archived = folder/(stem+'.json')
    audio = folder/(stem+'.wav')
    assert archived.stat().st_mode & 0o777 == audio.stat().st_mode & 0o777 == 0o600
    entry = json.loads(archived.read_text())
    assert entry['summary'] == snapshot_call() and entry['deltas'] == rows
    events = entry['events']
    assert events[0][1]=='call.started' and events[-1][1]=='call.ended'
    markers = {name for _,name,_ in events}
    assert {'mic.follow', 'session.started', 'webrtc.connected', 'speaker.user', 'speaker.dot'} <= markers
    assert [name for _,name,number in events if number==42] == [
        'delegation.created', 'decision.started', 'decision.check_lookup', 'decision.completed', 'timer.read',
        'tool.verified', 'delegation.submitted', 'delegation.acknowledged']
    assert [name for _,name,number in events if number==43] == [
        'delegation.created', 'decision.started', 'decision.completed', 'timer.start',
        'action.proposed', 'action.waiting', 'action.recorded', 'action.dispatched',
        'action.reconciled', 'delegation.submitted', 'delegation.acknowledged']
    assert len(events)==entry['summary']['events']
    assert entry['events_dropped']==1
    saved = call(wake.parent/'agent', 'conversation_transcript', **key, events=True, cursor=0)
    assert saved['events']==events[:saved['next']] and saved['count']==len(events)
    assert entry['audio_status']=='mic' and not entry['rendered_frames']
    import wave
    with wave.open(str(audio)) as wav:
        assert wav.getparams()[:4]==(2, 2, 16000, entry['audio_frames'])
        stereo=wav.readframes(wav.getnframes())
        assert any(stereo[::4]) and not any(stereo[2::4]) and not any(stereo[3::4])
    # Queue an Action stop and R in the same poll cycle. The worker has
    # encoded pre-roll locally but must not get permission to transmit.
    race = root/'race'
    race.touch()
    assert call(wake, 'listen')['listening']
    expect(agent, 'connecting')
    expect(agent, 'active')
    preparing = worker()
    in_setup = snapshot_call()
    assert in_setup['ready_ms'] == -1 and in_setup['sent_ms'] >= 100
    assert in_setup['state'] == 'connecting'
    os.kill(agent.pid, signal.SIGSTOP)
    try:
        wait_for(lambda: os.waitpid(agent.pid, os.WNOHANG | os.WUNTRACED)[0] == agent.pid)
        # Both bytes will be pending when the parent is scheduled again.
        assert call(wake, 'listen')['listening']
        race.unlink()
        wait_for((root/'ready').exists)
    finally:
        os.kill(agent.pid, signal.SIGCONT)
    expect(agent, 'idle reason=button')
    stopped(preparing)
    assert snapshot_call()['ready_ms'] == -1
    wait_for(lambda: json.loads(history.read_text().splitlines()[0])['started_ms']
             == in_setup['started_ms'])
    skipped = json.loads((folder/('{started_ms}-{capture_id}-{trigger_sample}.json'.format(**in_setup))).read_text())
    assert skipped['audio_status']=='unconnected' and not skipped['audio_frames']
    # Seed older rows to exercise the on-device bound on the next close.
    history.write_text(first_record*20)
    snapshot(lambda count, call: count >= 0 and call == 0)
    assert call(wake, 'listen')['listening']
    expect(agent, 'connecting')
    expect(agent, 'active')
    snapshot(lambda count, call: call == 37)
    second = worker()
    assert snapshot_call()['azimuth_deg'] == -1
    assert page(0)['deltas'][0] == rows[0]  # Read the preceding call by its own clock.
    # Mute and the button stop reach the parent together. A privacy close
    # must still discard the recording when Action wins the poll cycle.
    os.kill(agent.pid, signal.SIGSTOP)
    try:
        wait_for(lambda: os.waitpid(agent.pid, os.WNOHANG | os.WUNTRACED)[0] == agent.pid)
        assert call(wake, 'listen')['listening']
        muted.set()
        wait_for(lambda: not call(wake, 'status')['capture_active'])
    finally:
        os.kill(agent.pid, signal.SIGCONT)
    expect(agent, 'idle reason=capture-ended')
    stopped(second)
    wait_for(lambda: json.loads(history.read_text().splitlines()[0])['reason'] == 'capture-ended')
    records = [json.loads(line) for line in history.read_text().splitlines()]
    assert len(records) == 20 and all(r['reason'] == 'button' for r in records[1:])
    assert records[0] == snapshot_call() and records[1]['started_ms'] == current['started_ms']
    assert history.stat().st_mode & 0o777 == 0o600
    muted_entry = json.loads((folder/('{started_ms}-{capture_id}-{trigger_sample}.json'.format(**records[0]))).read_text())
    assert muted_entry['audio_status']=='interrupted' and not muted_entry['audio_frames']
    assert list(folder.glob('*.wav')) == [audio]
    snapshot(lambda count, call: count == -1 and call == 0)
    assert not select.select([led], [], [], 0)[0]


def exercise(binaries, muted, directional=False):
    root = binaries/('ring' if directional else 'fallback')
    root.mkdir(mode=0o700)
    fake = root/'tinycap'
    fake.write_text("""#!/usr/bin/env python3
import math, os, struct, time
from pathlib import Path
quiet = Path(__file__).with_name('quiet')
# A single broadside tone on all lanes, with a different level each hop.
for hop in range(2400):
    if quiet.exists():
        os.write(1, bytes(256*9*3))
        time.sleep(.016)
        continue
    level = 2000 + (hop % 70)*120
    block = b''.join((b'\\0'+struct.pack('<h', round(level*math.sin(i*math.pi/8))))*9
                     for i in range(256))
    os.write(1, block)
    time.sleep(.016)
""")
    fake.chmod(0o700)
    mic, tracking, wake, led = (root/name for name in ('mic', 'tracking.sock', 'wake', 'led'))
    with ExitStack() as stack:
        options = []
        if directional:
            display = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
            display.bind(str(root/'ring'))
            display.settimeout(3)
            options = ['--ring', root/'ring', '--priority']
        ring = stack.enter_context(socket.socket(socket.AF_UNIX))
        ring.bind(str(led))
        ring.settimeout(3)
        ring.listen()
        stack.enter_context(child([binaries/'tracking/libreecho-micd', '--socket', mic,
            '--tracking-socket', tracking, '--idme-dir', root, '--dt-idme-dir', root,
            '--pcm-path', '/dev/null', '--capture-bin', fake, '--mixer-bin', '/usr/bin/true']))
        wait_for(tracking.is_socket)
        agent = stack.enter_context(child([binaries/'libreecho-agentd', '--wake-socket', wake,
            '--curl', binaries/'test-curl',
            '--socket', root/'agent', '--config', root/'cfg', '--credentials', root/'creds',
            '--web-config', root/'web', '--timer-socket', root/'timer', '--led-socket', led]))
        detector = stack.enter_context(child([binaries/'waked', '--socket', tracking,
            '--runtime', 'mock', '--models', 'mock',
            '--libreecho', wake, *options]))
        expect(agent, 'idle')
        events = stack.enter_context(request(wake, 'subscribe'))
        subscription = json.loads(events.readline())
        assert subscription['ok'] and subscription['data']['tracking_socket'] == str(tracking)
        data = json.loads(events.readline())['data']
        assert data['emitted_sample'] > data['detection_sample']
        first = data['detection_sample'] - 2560
        start = expect(agent, 'connecting')
        assert int(start['first']) == first and int(start['angle']) == data['azimuth_deg']
        expect(agent, 'active')
        if directional:
            check_call_display(agent, wake, ring, display, muted)
            return
        feedback(ring, 'flash')
        status = call(root/'agent', 'status')
        assert status['wake_connected'] and status['audio_connected']
        assert status['wake_events'] == 1 and not status['recognizing']
        assert call(wake, 'status')['audio_clients'] == 0
        # Inspect the same turn directly. History is steered at the selected
        # angle, then the stream continues beyond the buffered interval.
        args = dict(capture_id=data['capture_id'], first=first, azimuth=data['azimuth_deg'])
        with request(tracking, 'get_history', samples=2560, azimuth=data['azimuth_deg'],
                     end=data['detection_sample']) as history:
            prefix = history.read()
            assert len(prefix) == 5120 and any(prefix)
        with request(tracking, 'subscribe_turn', **args) as turn:
            assert turn.read(len(prefix)) == prefix
            frames = turn.read(40*512)
            assert len(frames) == 40*512
            # The tone resets at absolute hop 70. Duplicating the last
            # history hop or losing the first live hop shifts this edge.
            peaks = [max(block) for block in struct.iter_unpack('<256h',frames)]
            edge = 70 - data['detection_sample']//256
            assert min(peaks[edge-2:edge]) > 2*max(peaks[edge:edge+2]), peaks
        muted.set()
        result = expect(agent, 'idle reason=capture-ended')
        assert int(result['samples']) >= data['emitted_sample'] - first
        feedback(ring, 'stop')
        assert not call(root/'agent', 'status')['audio_connected']
        wait_for(lambda: not call(wake, 'status')['capture_active'])
        muted.clear()
        new = json.loads(events.readline())['data']
        assert new['capture_id'] != data['capture_id']
        expect(agent, 'connecting')
        expect(agent, 'active')
        feedback(ring, 'flash')
        with request(tracking, 'subscribe_turn', **args) as stale:
            assert stale.read(1) == b''
        assert call(wake, 'listen')['listening']
        expect(agent, 'idle reason=button')
        feedback(ring, 'stop')
        assert call(wake, 'listen')['listening']
        manual = expect(agent, 'connecting')
        assert manual['first'] == manual['trigger'] and manual['angle'] == '-1'
        expect(agent, 'active')
        feedback(ring, 'flash')
        # Keep capture running past the former 20-second energy timeout.
        (root/'quiet').touch()
        assert not select.select([agent.stdout], [], [], 21)[0], 'silent session ended early'
        assert call(root/'agent', 'status')['audio_connected']
        detector.terminate()
        result = expect(agent, 'idle reason=wake-disconnected')
        assert int(result['samples']) >= 16_000 * 10
        feedback(ring, 'stop')
        agent.terminate()
        assert agent.wait(timeout=3) == 0


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir='/tmp') as tmp:
        root = Path(tmp)
        build(root)
        os.environ.update(TZ='UTC0', LE_TIMEZONE_CONFIG=str(root/'clock.json'))
        latch = root/'sys/devices/platform/amz_privacy/privacy_state'
        latch.parent.mkdir(parents=True)
        latch.write_text('0\n')
        muted = threading.Event()
        with audio_status(root, muted):
            # Exercise the real bounded agentd -> worker socket. A delayed
            # handshake forces capture to queue the directional pre-roll.
            (root/'key').touch(mode=0o600)
            transport = root/'rtc'
            transport.write_text(f"""#!{sys.executable}
import os, select, socket, struct, sys, time
from pathlib import Path
root = Path(__file__).parent
assert sys.argv[1:] == [str(root/'test-curl')]
assert os.getpgrp() == os.getpid()
sock = socket.socket(fileno=0)
sock.settimeout(2)
reports = socket.socket(fileno=int(os.environ['LE_AGENT_REPORTS']))
reports.settimeout(1)
assert os.environ['LE_AGENT_PREPARE']=='1'
identity = os.environ['LE_AGENT_CALL'].split('-')
assert len(identity)==3 and all(part.isdecimal() for part in identity)
assert os.environ['TZ']=='UTC0'
assert os.environ['LE_TIMEZONE_CONFIG']==str(root/'clock.json')
assert os.environ['LE_AGENT_TIMER']==str(root/'ring'/'timer')
assert os.environ['LE_AGENT_AUDIO'].endswith('/audio.sock')
assert os.environ['LE_AGENT_RADIO'].endswith('/radio.sock')
time.sleep(.12)
race = root/'race'
legacy = (root/'ready').exists()
sock.sendall(b'R' if legacy else b'P')
# At least 100 ms of pre-roll is already available when the peer opens.
# A stream may split a single send across reads. The send shim checks
# for batching separately on both sides of the release gate.
def read_frames(count):
    audio=bytearray()
    while len(audio)<count*640:
        block=sock.recv(count*640-len(audio))
        assert block
        audio.extend(block)
    return audio
assert any(read_frames(5)[:640])
(root/'started').write_text(str(os.getpid()))
(root/'started').rename(root/'streaming')
if race.exists():
    until=time.monotonic()+3
    while race.exists() and time.monotonic()<until:
        time.sleep(.005)
    sock.sendall(b'R')
    (root/'ready').touch()
    assert not reports.recv(9)
    sys.exit(1)
if not legacy:
    # Simulate a slow handshake. Once all 128 encoder slots are in use,
    # leave new audio with the parent past the normal stall timeout.
    read_frames(128-5)
    assert not select.select([sock],[],[],.68)[0]
    sock.sendall(b'R')
    grant,frames=struct.unpack('=II',reports.recv(9))
    assert grant==ord('G') and 150<=frames<=300
    read_frames(frames-128)
reports.send(struct.pack('<IIiI',ord('E'),1,-1,1))
for code in [6,16,43,17,20,24,10,15]:
    reports.send(struct.pack('<IIiI',ord('E'),code,42,1))
for code in [6,16,17,34,26,28,29,30,31,10,15]:
    reports.send(struct.pack('<IIiI',ord('E'),code,43,1))
for i, text in enumerate([' private text\\n💬', ' red', ' red']+['"'*900]*4):
    packet = struct.pack('<IIii1008s', ord('U' if i<3 else 'A'), 1,
                         25*i, 25*(i+1), text.encode())
    assert reports.send(packet)==len(packet)
sock.sendall(b'UA')
while sock.recv(640):
    pass
""")
            transport.chmod(0o700)
            exercise(root, muted, directional=True)
            (root/'key').unlink()
            muted.clear()
            exercise(root, muted)
    print('tracking agent wake, pre-roll, live PCM, mute, stale capture, button, silence and LEDs: ok')

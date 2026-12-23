"""Exercise native micd with generated wavefronts and a fake capture device."""
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, ExitStack
import io
import json
from pathlib import Path
import queue
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

import numpy as np

from tools.micd import client as source_client, scene
from tools.micd.eval import compare, paired

SOURCE = Path(__file__).resolve().parent / 'micd'
TRACK = SOURCE.parents[1] / 'src/adapter/tracking'
RATE = scene.RATE
HOP = 256
BLUE, RED, GREEN = "6b98b3", "ff0000", "00ff00"
YELLOW = "ffff00"


def invoke(*args, success=True):
    result = subprocess.run(args, capture_output=True, timeout=20)
    if (result.returncode == 0) != success or result.returncode < 0:
        raise AssertionError(f'{args} returned {result.returncode}\n{result.stderr.decode()}')
    return result


def sdr(clean, actual):
    projected = clean * (clean @ actual) / (clean @ clean)
    return 10 * np.log10(np.sum(projected**2) / np.sum((actual-projected)**2))


class ServiceHandoff(unittest.TestCase):
    def test_restore_releases_local_leds_and_respects_other_owners(self):
        # Run the real helper against private sockets and stub init calls.
        script = (SOURCE/'service/restore-stock').read_text()
        with tempfile.TemporaryDirectory(dir='/tmp') as tmp, ExitStack() as stack:
            root = Path(tmp)
            for prefix in ('/var/run/', '/run/libreecho/', '/etc/init.d/', '/proc/'):
                script = script.replace(prefix, tmp + '/')
            (root/'libreecho-ledd.pid').write_text('42')
            (root/'42').mkdir()
            exe = root/'42/exe'
            exe.symlink_to(root/'libreecho-ledd')
            stub = """
cd "$1" || exit 1
shift
timeout() { echo "${2##*/} $3"; }
"""

            def restore(led, wake):
                result = invoke('sh', '-c', stub + script, 'restore-stock', tmp, led, wake)
                return [line for line in result.stdout.decode().splitlines() if '.init ' in line]

            self.assertEqual(restore('0', '0'), [])
            self.assertEqual(restore('1', '1'), [
                'libreecho-ledd.init stop', 'libreecho-ledd.init start',
                'libreecho-waked.init start'])
            exe.unlink()
            exe.symlink_to(root/'external-ledd')
            for name in ('led.sock', 'wakeword.sock'):
                sock = stack.enter_context(socket.socket(socket.AF_UNIX))
                sock.bind(str(root/name))
            self.assertEqual(restore('1', '1'), [])


class Evaluation(unittest.TestCase):
    def test_paired_comparison_requires_the_same_inputs_as_stock(self):
        rows = paired.reference()
        self.assertEqual(sum(int(r['stock_wake']) for r in rows.values()), 12)
        with self.assertRaises(ValueError):
            paired.index([rows['A00'], rows['A00']])
        for bad in ({}, {**rows, 'A00': dict(rows['A00'], raw_sha256='bad')},
                    {**rows, 'A00': dict(rows['A00'], wake_expected='0')}):
            with self.assertRaises(ValueError):
                paired.verify(rows, bad)

    def test_source_snr_and_hold(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp)/'test-snr'
            invoke('c++', '-O2', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                   '-I', TRACK, SOURCE/'eval/test_snr.cpp', TRACK/'beam.cpp', '-lm', '-o', binary)
            invoke(binary)

    def test_hybrid_overload_preserves_discovery_and_resets_the_extra_stream(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp)/'test-hybrid'
            invoke('c++', '-O2', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                   '-I', TRACK, SOURCE/'eval/test_hybrid.cpp', TRACK/'wake/hybrid.cpp',
                   TRACK/'wake/detect.cpp', TRACK/'wake/priority.cpp', '-pthread', '-lm', '-o', binary)
            invoke(binary)

    def test_level_changes_are_not_noise_reduction(self):
        rng = np.random.default_rng(53)
        voice, noise = rng.standard_normal((2, 16000))
        mix = voice+noise
        quiet = compare.score(voice, mix, .25*mix, .25*voice)
        self.assertAlmostEqual(quiet['snr_gain'], 0)
        self.assertAlmostEqual(quiet['sdr_gain'], 0)
        clean = compare.score(voice, mix, voice+.5*noise, voice)
        self.assertAlmostEqual(clean['snr_gain'], 6.0206, places=4)
        # Time distortion can leave power SNR intact while hurting similarity.
        shifted = np.roll(voice, 80)
        delayed = compare.score(voice, mix, shifted+noise, shifted)
        self.assertAlmostEqual(delayed['snr_gain'], 0)
        self.assertLess(delayed['sdr_gain'], -10)

    def test_direction_matching_is_circular_and_one_to_one(self):
        truth = np.array([[359, 5, 201]])
        tracks = np.array([[[1., 1.], [2., 210.], [0., 5.], [3., 55.]]])
        slots, distance = compare.match(truth, tracks)
        self.assertEqual(len(set(slots[0])), 3)
        self.assertEqual((distance <= 20).sum(), 2)
        self.assertEqual(distance[0, 0], 2)
        self.assertEqual(distance[0, 2], 9)


class Micd(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # AF_UNIX paths on macOS are limited to 104 bytes.
        temp = tempfile.TemporaryDirectory(dir='/tmp')
        cls.addClassCleanup(temp.cleanup)
        cls.base = Path(temp.name)
        cls.bin = cls.base / 'bin/micd'
        invoke('make', '-C', SOURCE, f'DIR={cls.bin.parent}')
        cls.mock = cls.base / 'fake-device'
        invoke('c++', '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
               f'-DPATH_ROOT="{cls.base}"', '-I', cls.bin.parent, '-I', TRACK,
               *sorted(TRACK.glob('*.cpp')),
               *sorted(SOURCE.glob('*.cpp')), '-lm', '-o', cls.mock)
        cls.room = cls.base / 'room'
        cls.signals = scene.generate(cls.room)
        cls.raw = cls.room / 'scene.raw'
        cls.word = cls.room / 'word.wav'
        cls.latch = cls.base / 'sys/devices/platform/amz_privacy/privacy_state'
        cls.latch.parent.mkdir(parents=True)
        cls.control = cls.base / 'run/libreecho/audio.sock'
        cls.control.parent.mkdir(parents=True)

    def setUp(self):
        # Each replay includes the raw capture, WAVs and a self-contained
        # viewer. Free them after each test, keeping only the shared scene.
        workspace = tempfile.TemporaryDirectory(dir=self.base)
        self.addCleanup(workspace.cleanup)
        self.work = Path(workspace.name)
        self.out = self.work / 'session'

    def replay(self, *options, raw=None):
        invoke(self.bin, 'replay', '--raw', raw or self.raw, '--out', self.out, *options)
        return json.loads((self.out / 'analysis.json').read_text())['frames']

    def test_moving_wake_speaker_and_two_interferers(self):
        frames = self.replay('--keyword', self.word)
        hits = [(i, f) for i, f in enumerate(frames) if f['wake']]
        self.assertEqual(len(hits), 1)
        i, wake = hits[0]
        self.assertTrue(1.32 < i*HOP/RATE < 2.2)
        self.assertEqual(wake['wake'], 2)
        slot = wake['lock']
        self.assertGreaterEqual(slot, 0)
        self.assertLessEqual(abs(wake['tracks'][slot]['deg']-316), 5)
        # Track IDs must survive wrap at 0 degrees, even when the TV is louder.
        tracks = frames[225:445]
        self.assertTrue(all(f['lock'] == slot for f in tracks))
        self.assertEqual(len({f['tracks'][slot]['id'] for f in tracks}), 1)
        angles = np.array([[t['deg'] for t in f['tracks']] for f in tracks])
        for _, truth in self.signals:
            degrees = truth[225*HOP:445*HOP:HOP, None]
            error = np.abs((degrees-angles+180) % 360-180)
            self.assertLessEqual(np.min(np.percentile(error, 90, axis=0)), 10)
        for frame in tracks:
            self.assertTrue(all(-40 <= t['snr_db'] <= 40 for t in frame['tracks']))
            gain = np.frombuffer(base64.b64decode(frame['gain']), 'u1').reshape(3, 5, 72)
            aim = frame['tracks'][slot]['deg']//5
            self.assertTrue(np.all(gain[slot, :, aim] == 64))  # unity gain
        part = slice(4*RATE, 7*RATE)
        clean = self.signals[0][0][part]
        scores = {name: sdr(clean, scene.load(self.out / (name+'.wav'))[part])
                  for name in ('mix', 'delay-sum', 'beam', 'target')}
        self.assertGreater(scores['beam'], scores['delay-sum'] + 3)
        self.assertGreater(scores['target'], scores['mix'] + 8)
        self.assertGreater(scores['target'], scores['beam'] + 2)
        self.assertEqual((self.out / 'capture.raw').read_bytes(), self.raw.read_bytes())
        html = (self.out / 'index.html').read_text()
        audio = json.loads(html.split('const audioData=')[1].split(';\n')[0])
        self.assertEqual(len(audio), 14)
        for i, name in enumerate(('mix', 'target', 'delay-sum', 'source-1', 'source-2',
                                  'source-3', 'beam')):
            self.assertEqual(base64.b64decode(audio[i]), (self.out / (name+'.wav')).read_bytes()[44:])
        lanes = np.frombuffer(self.raw.read_bytes(), 'u1').reshape(-1, 9, 3)
        for mic in range(7):
            self.assertEqual(base64.b64decode(audio[7+mic]), lanes[:, mic, 1:].tobytes())

    def test_manual_marker_and_expiry(self):
        raw = self.work / 'raw'
        t = np.zeros(6*RATE)
        t[:2*RATE] = scene.tone(2, 139, 1.65)*.06
        raw.write_bytes(scene.pack(scene.project([(t, 0)])))
        frames = self.replay('--wake', '1.024:0', '--wake', '2.944:0', raw=raw)
        self.assertTrue(all(f['lock'] < 0 for f in frames[:64]))
        self.assertEqual(frames[64]['wake'], 1)
        self.assertGreaterEqual(frames[64]['lock'], 0)
        self.assertGreaterEqual(frames[154]['lock'], 0)  # coast through pause
        self.assertEqual(frames[184]['lock'], -1)  # don't relock onto silence
        self.assertTrue(all(t['id'] == 0 for t in frames[-1]['tracks']))
        target = scene.load(self.out / 'target.wav')
        self.assertTrue(np.all(target[:64*HOP] == 0))
        self.assertGreater(np.max(np.abs(target[65*HOP:80*HOP])), .01)

    def test_timing_only_uses_recent_activity(self):
        frames = self.replay('--wake', '1.95')
        hit, = [f for f in frames if f['wake']]
        self.assertGreaterEqual(hit['lock'], 0)
        self.assertLessEqual(abs(hit['tracks'][hit['lock']]['deg']-316), 5)

    def test_partial_hop_lane_mapping_and_calibrated_mix(self):
        data = np.zeros((HOP+11, 9))
        data[:, 0] = -.5
        data[:, 1] = .75
        data[-1, 8] = -.25
        raw, config = self.work / 'raw', self.work / 'array'
        raw.write_bytes(scene.pack(data))
        config.write_text('8 0 30 1\n0 20 -10 .5\n3 -20 -10 1\n')
        frames = self.replay('--array', config, raw=raw)
        self.assertEqual(len(frames), 2)
        pcm = scene.load(self.out / 'mix.wav')
        np.testing.assert_allclose(pcm, (-.25 + data[:, 8])/3, atol=1/32768)
        self.assertFalse(np.any(scene.load(self.out / 'target.wav')))
        self.assertEqual(self.out.stat().st_mode & 0o077, 0)
        invoke(self.bin, 'replay', '--raw', raw, '--out', self.out, success=False)

    def test_invalid_inputs(self):
        raw = self.work / 'short'
        raw.write_bytes(bytes(HOP*27+1))
        config = self.work / 'bad'
        config.write_text('0 0 0 1\n1 1 1 1\n1 0 2 1\n')
        for opts in [('--raw', raw), ('--array', config), ('--keyword', raw),
                     ('--wake', '11'), ('--wake', 'nan')]:
            invoke(self.bin, 'replay', '--raw', self.raw, '--out', self.out,
                   *opts, success=False)
            self.assertFalse(self.out.exists())

    def device(self, mute_after=None, payload=None, paced=False):
        self.latch.write_text('0\n')
        self.log = self.work / 'args'
        self.fake = self.work / 'tinycap'
        self.source = self.work / 'source'
        self.source.write_bytes(self.raw.read_bytes()[:RATE*27])
        self.fake.write_text(f"""#!{sys.executable}
from pathlib import Path
import sys
import time
Path({str(self.log)!r}).write_text(' '.join(sys.argv[1:]))
data = Path({str(self.source)!r}).read_bytes()
step = {HOP*27 if paced else 1723}
for i in range(0, len(data), step):
    sys.stdout.buffer.write(data[i:i+step])
    sys.stdout.buffer.flush()
    if {paced}:
        time.sleep(.005)
""")
        self.fake.chmod(0o700)
        server = socket.socket(socket.AF_UNIX)
        self.addCleanup(server.close)
        server.bind(str(self.control))
        server.listen()
        server.settimeout(.05)
        stop = threading.Event()
        self.queries = []

        def respond():
            while not stop.is_set():
                try:
                    client, _ = server.accept()
                except socket.timeout:
                    continue
                with client:
                    client.settimeout(.5)
                    query = client.recv(512)
                    if not query:
                        continue
                    self.queries.append(json.loads(query)['cmd'])
                    muted = mute_after is not None and len(self.queries) > mute_after
                    response = {'v': 1, 'id': 1, 'ok': True, 'data': {'muted': muted}}
                    try:
                        client.sendall(payload or (json.dumps(response, separators=(',', ':'))+'\n').encode())
                    except BrokenPipeError:
                        # A SIGTERM can interrupt an in-flight status poll.
                        continue

        listener = threading.Thread(target=respond, daemon=True)
        listener.start()

        def cleanup():
            stop.set()
            listener.join(timeout=1)
            server.close()
            self.control.unlink()
            self.assertFalse(listener.is_alive())

        self.addCleanup(cleanup)
        return [self.mock, 'record', '--seconds', '1', '--out', self.out, '--tinycap', self.fake]

    def test_capture_with_fake_tinycap_and_replay(self):
        invoke(*self.device())
        self.assertEqual(self.log.read_text(), '-- -D 0 -d 24 -c 9 -r 16000 -b 24 -p 640 -n 4')
        self.assertGreater(len(self.queries), 2)
        self.assertEqual(set(self.queries), {'status'})
        self.assertEqual(self.source.read_bytes(), (self.out / 'capture.raw').read_bytes())
        second = self.work / 'replay'
        invoke(self.bin, 'replay', '--raw', self.out / 'capture.raw', '--out', second,
               '--array', self.out / 'array.txt')
        for wav in self.out.glob('*.wav'):
            self.assertEqual(wav.read_bytes(), (second / wav.name).read_bytes())

    def test_latch_and_software_mute(self):
        cmd = self.device(mute_after=0)
        for state in ('1\n', 'unknown\n', '0\n'):
            self.latch.write_text(state)
            invoke(*cmd, success=False)
            self.assertFalse(self.log.exists())
            self.assertFalse(self.out.exists())
        self.assertEqual(self.queries, ['status'])

    def test_mute_mid_recording_discards_all_audio(self):
        invoke(*self.device(mute_after=4), success=False)
        self.assertTrue(self.log.exists())
        self.assertFalse(self.out.exists())

    def test_truncated_mute_status(self):
        invoke(*self.device(payload=b'{"ok":true,"muted":false\n'), success=False)
        self.assertFalse(self.log.exists())

    def test_tinycap_eof_and_wav_header(self):
        cmd = self.device()
        for data in (bytes(19000), b'RIFF'+bytes(27200)):
            self.source.write_bytes(data)
            invoke(*cmd, success=False)
            self.assertFalse(self.out.exists())

    @contextmanager
    def serving(self, *options):
        path = self.work / 'mic.sock'
        with subprocess.Popen([self.mock, 'serve', '--socket', path, '--tinycap', self.fake,
                               *options], stderr=subprocess.PIPE) as proc:
            try:
                for _ in range(200):
                    if path.exists() or proc.poll() is not None:
                        break
                    time.sleep(.01)
                self.assertTrue(path.exists())
                self.assertFalse(self.log.exists())
                yield path
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=3)
                    raise
            self.assertEqual(proc.returncode, 0, proc.stderr.read())
        self.assertFalse(path.exists())
        self.assertFalse(list(self.work.glob('*.wav')))

    def check_lifecycle(self, messages):
        active, seen, blocks = set(), set(), []
        for message in messages:
            self.assertEqual(message['sample'], len(blocks)*HOP)
            if message['type'] == 'source_added':
                self.assertNotIn(message['id'], seen)
                active.add(message['id'])
                seen.add(message['id'])
            elif message['type'] == 'source_removed':
                self.assertIn(message['id'], active)
                active.remove(message['id'])
            else:
                self.assertEqual(message['type'], 'audio')
                ids = [s['id'] for s in message['sources']]
                self.assertCountEqual(ids, active)
                blocks.append(message)
        self.assertFalse(active)
        return blocks

    def test_shared_audio_and_history(self):
        self.device(paced=True)
        signal = np.zeros(5*RATE)
        signal[RATE//2:RATE*3//2] = scene.tone(1, 139, 1.65)*.06
        signal[3*RATE:] = scene.tone(2, 171, 1.55)*.06
        data = scene.project([(signal, 145)])
        # Make every raw hop identifiable, even in the pause between phrases.
        data[:, 8] = np.random.default_rng(23).uniform(-.5, .5, len(data))
        raw = scene.pack(data)
        self.source.write_bytes(raw)
        with self.serving() as path, ExitStack() as stack:
            self.assertEqual(source_client.get_history(path), b'')
            self.assertFalse(self.log.exists())
            messages = stack.enter_context(source_client.subscribe(path))
            items = [next(messages)]
            self.assertEqual(items[0]['sources'], [])
            readers = stack.enter_context(ThreadPoolExecutor(max_workers=5))

            def read(subscription):
                return readers.submit(list, stack.enter_context(subscription))

            # A fixed bearing must work before the first ID even exists.
            direction = read(source_client.subscribe_direction(path, 145))
            lanes = read(source_client.subscribe_raw(path))
            while items[-1]['type'] != 'source_added':
                items.append(next(messages))
            track = items[-1]['id']
            mono = read(source_client.subscribe_source(path, track))
            following = read(source_client.subscribe_direction(path, 145, follow=True))
            while items[-1]['sample'] < 4*RATE:
                items.append(next(messages))
            # Drain the multiplexed stream while reading history, including a
            # non-hop-aligned interval that straddles the ring's wrap point.
            rest = readers.submit(list, messages)
            end = 3*RATE + 1701
            clip = source_client.get_history(path, .25, end=end)
            self.assertEqual(clip, raw[(end-RATE//4)*27:end*27])
            directed = source_client.get_history(path, .25, azimuth=145, end=end)
            self.assertEqual(len(directed), RATE//4*2)
            # The default geometry needs a common two-sample delay to keep
            # interpolation causal, including at the latest available sample.
            self.assertGreater(np.corrcoef(np.frombuffer(directed, '<i2'),
                                           signal[end-RATE//4-2:end-2])[0, 1], .9)
            self.assertEqual(len(source_client.get_history(path, .25, 145)), RATE//4*2)
            self.assertEqual(source_client.get_history(path, .125, end=RATE//2), b'')
            self.assertEqual(source_client.get_history(path, .125, end=6*RATE), b'')
            latest = source_client.get_history(path)
            self.assertEqual(len(latest), 3*RATE*27)
            self.assertGreaterEqual(raw.find(latest), 0)
            with source_client.subscribe_source(path, track) as resumed:
                self.assertTrue(any(block.strip(b'\0') for block in resumed))
            items.extend(rest.result(timeout=5))
            blocks = self.check_lifecycle(items)
            self.assertEqual([m['id'] for m in items if m['type'] == 'source_added'], [track])
            self.assertEqual(blocks[2*RATE//HOP]['sources'][0]['id'], track)
            expected = [s['pcm'] for b in blocks for s in b['sources'] if s['id'] == track]
            selected = mono.result(timeout=3)
            self.assertTrue(selected)
            self.assertEqual(selected, expected[-len(selected):])
            received = lanes.result(timeout=3)
            self.assertTrue(received)
            self.assertEqual(received, [b['raw'] for b in blocks[-len(received):]])
            first_track = next(m['sample'] for m in items if m['type'] == 'source_added')
            self.assertGreater(len(direction.result(timeout=3)), len(blocks)-first_track//HOP)
            for future in (direction, following):
                pcm = future.result(timeout=3)
                self.assertTrue(any(b.strip(b'\0') for b in pcm))
                self.assertTrue(all(len(b) == 2*HOP for b in pcm))
            self.assertEqual(source_client.get_history(path), b'')

    def test_history_and_stream_bounds(self):
        for args in ({'duration': 0}, {'duration': 3.001}, {'duration': float('nan')},
                     {'end': -1}, {'end': 3*RATE-1}, {'end': 2**64}, {'azimuth': 360}):
            with self.subTest(args=args), self.assertRaises(ValueError):
                source_client.get_history(self.work / 'absent', **args)
        with self.assertRaises(EOFError):
            list(source_client._blocks(io.BytesIO(bytes(2*HOP+1)), 2*HOP))

    def test_listener_channels_are_mono_and_aligned(self):
        self.device()
        pcm = scene.project([(scene.tone(1, 180, 2)*.05, 95)])
        self.source.write_bytes(scene.pack(pcm))
        layout = struct.Struct('<Q12i')
        with self.serving() as path, source_client._request(path, 'subscribe_listener', {}, 4) as f:
            blocks = list(source_client._blocks(f, 3128))
        self.assertEqual(len(blocks), RATE//HOP-1)
        ids = set()
        for i, block in enumerate(blocks):
            start, version, count, *meta = layout.unpack_from(block)
            self.assertEqual((start, version), (i*HOP, 1))
            self.assertIn(count, range(4))
            ids.update(meta[:count])
            samples = np.frombuffer(block[layout.size:], '<i2').reshape(6, HOP)
            self.assertTrue(np.array_equal(samples[0], np.rint(pcm[start:start+HOP, 6]*32768)))
            self.assertFalse(samples[2+count:].any())
        self.assertTrue(ids)

    @contextmanager
    def ring(self, *options):
        path, led = self.work/'ring.sock', self.work/'led.sock'
        status = dict(brightness=70, profiles={'listening': {'brightness': 60}},
                      visualizer_enabled=True, visualizer_rgb_supported=True, listening_direction=True,
                      pattern_active=False, meter_active=False, animation_active=False,
                      visualizer_active=False, visualizer_owner='')
        actions = queue.Queue()
        stop = threading.Event()

        def respond():
            while not stop.is_set():
                try:
                    client, _ = server.accept()
                except socket.timeout:
                    continue
                with client:
                    client.settimeout(.5)
                    request = json.loads(client.recv(512))
                    if request['cmd'] != 'status':
                        self.assertEqual(request['cmd'], 'visualizer')
                        args = request['args']
                        active = args['action'] == 'rgb'
                        status['accepted'] = active
                        if active or args['owner'] == status['visualizer_owner']:
                            status.update(visualizer_active=active,
                                          visualizer_owner=args['owner'] if active else '')
                        actions.put(args)
                    response = dict(v=1, id=1, ok=True, data=status)
                    try:
                        client.sendall((json.dumps(response, separators=(',', ':'))+'\n').encode())
                    except BrokenPipeError:
                        continue

        with socket.socket(socket.AF_UNIX) as server, ThreadPoolExecutor(1) as pool:
            server.bind(str(led))
            server.listen()
            server.settimeout(.05)
            replies = pool.submit(respond)
            try:
                with subprocess.Popen([self.bin.parent/'ringd', '--socket', path,
                                       '--led', led, *options]) as proc:
                    try:
                        for _ in range(200):
                            if path.is_socket() or proc.poll() is not None:
                                break
                            time.sleep(.01)
                        self.assertTrue(path.is_socket())
                        yield path, status, actions
                    finally:
                        proc.terminate()
                        try:
                            proc.wait(timeout=2)
                        except subprocess.TimeoutExpired:
                            proc.kill()
                            raise
                    self.assertEqual(proc.returncode, 0)
            finally:
                stop.set()
                replies.result(timeout=1)
        self.assertFalse(path.exists())

    @staticmethod
    def send_ring(sock, angles=(), wake=False, focus=0, age=0, end=False):
        timestamp = time.clock_gettime_ns(time.CLOCK_MONOTONIC)//1_000_000 - age
        sock.send(struct.pack('<q8i', timestamp, 0x52494e02, -1 if end else len(angles),
                              *angles, *([0]*(4-len(angles))), wake, focus))

    def test_ring_tracks_wake_and_release(self):
        with self.ring() as (path, status, actions), socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.connect(str(path))
            sock.send(b'incomplete')
            self.send_ring(sock, [360])
            self.send_ring(sock, [105], age=500)
            self.send_ring(sock, wake=True, age=-1000)
            self.send_ring(sock, [105], focus=2)
            self.send_ring(sock, wake=2)
            with self.assertRaises(queue.Empty):
                actions.get(timeout=.12)
            self.send_ring(sock)
            frame = actions.get(timeout=1)
            self.assertEqual(frame['pixels'], BLUE*12)
            self.assertEqual(frame['brightness'], 60)
            self.send_ring(sock, [0, 105])
            self.assertEqual(actions.get(timeout=1)['pixels'], BLUE*2+RED+BLUE*7+RED*2)
            # Flash even when no direction or ID exists. A newer snapshot
            # can arrive before the next render and must not eat the flash.
            self.send_ring(sock, wake=True)
            self.send_ring(sock, [105])
            cue = actions.get(timeout=1)
            self.assertEqual(cue['pixels'], GREEN*12)
            self.assertEqual(cue['brightness'], 60)
            for _ in range(8):
                self.send_ring(sock, [105])
                frame = actions.get(timeout=1)
                if frame['pixels'] != GREEN*12:
                    break
            self.assertEqual(frame['pixels'], BLUE*2+RED+BLUE*9)
            self.send_ring(sock, end=True)
            self.assertEqual(actions.get(timeout=1), dict(action='stop', owner=frame['owner']))
            self.send_ring(sock, wake=True)
            self.assertEqual(actions.get(timeout=1)['pixels'], GREEN*12)
            # A vanished publisher must clear even the idle background.
            for _ in range(12):
                if actions.get(timeout=1)['action'] == 'stop':
                    break
            else:
                self.fail('stale display remained active')

    def test_ring_follows_focus_and_yields_when_rgb_is_unavailable(self):
        with self.ring() as (path, status, actions), socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.connect(str(path))
            status.update(brightness=100, profiles={'listening': {'brightness': 100}})
            self.send_ring(sock, [105, 45], focus=2)
            frame = actions.get(timeout=1)
            self.assertEqual(frame['pixels'], GREEN+BLUE+RED+BLUE*9)
            self.assertEqual(frame['brightness'], 100)
            self.send_ring(sock, [100, 105], focus=1)
            self.assertEqual(actions.get(timeout=1)['pixels'], BLUE*2+GREEN+BLUE*9)
            self.send_ring(sock, [105])
            self.assertEqual(actions.get(timeout=1)['pixels'], BLUE*2+RED+BLUE*9)
            status['visualizer_rgb_supported'] = False
            self.send_ring(sock)
            self.assertEqual(actions.get(timeout=1)['action'], 'stop')
            with self.assertRaises(queue.Empty):
                actions.get(timeout=.12)

    def test_call_ring_tracks_beam_until_stream_closes(self):
        with self.ring() as (path, status, actions), socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.connect(str(path))

            def update(call, angles=(), focus=0, wake=False):
                stamp = time.clock_gettime_ns(time.CLOCK_MONOTONIC)//1_000_000
                sock.send(struct.pack('<q10i', stamp, 0x52494e03, len(angles),
                                      *angles, *([0]*(4-len(angles))), wake, focus, call, 0))

            update(38)
            with self.assertRaises(queue.Empty):
                actions.get(timeout=.1)
            # A 100 degree beam shares pixel 2 with a track. An old wake
            # focus on pixel 0 must not paint a second target green.
            update(11, [45, 105], focus=1, wake=True)
            frame = actions.get(timeout=1)
            self.assertEqual(frame['pixels'], RED+YELLOW+GREEN+YELLOW*9)
            self.assertEqual(frame['brightness'], 60)
            # The moving beam crosses the seam with no tracked IDs.
            update(1)
            self.assertEqual(actions.get(timeout=1)['pixels'], YELLOW*10+GREEN*2)
            # Action uses the centre microphone, with no directional target.
            update(37, [45], focus=1)
            self.assertEqual(actions.get(timeout=1)['pixels'], RED+YELLOW*11)
            update(0, [45])
            self.assertEqual(actions.get(timeout=1)['pixels'], RED+BLUE*11)
            update(37)
            self.assertEqual(actions.get(timeout=1)['pixels'], YELLOW*12)
            self.send_ring(sock, end=True)
            self.assertEqual(actions.get(timeout=1)['action'], 'stop')

    def test_ring_defers_to_system_and_music(self):
        with self.ring('--reverse', '--offset', '30') as (path, status, actions), \
                socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.connect(str(path))
            status['meter_active'] = True
            self.send_ring(sock, [135], wake=True)
            with self.assertRaises(queue.Empty):
                actions.get(timeout=.12)
            status['meter_active'] = False
            self.send_ring(sock, [135])
            frame = actions.get(timeout=1)
            self.assertEqual(frame['pixels'], BLUE*7+RED+BLUE*4)
            status.update(visualizer_active=True, visualizer_owner='music')
            self.send_ring(sock, [135])
            self.assertEqual(actions.get(timeout=1), dict(action='stop', owner=frame['owner']))
            self.assertEqual(status['visualizer_owner'], 'music')
            with self.assertRaises(queue.Empty):
                actions.get(timeout=.12)
            status.update(visualizer_active=False, visualizer_owner='')
            self.send_ring(sock, [135])
            self.assertEqual(actions.get(timeout=1)['action'], 'rgb')
        self.assertEqual(actions.get(timeout=1)['action'], 'stop')

    def check_single_live(self):
        self.check_alexa_stream(False)

    def check_hybrid_live(self):
        self.check_alexa_stream(True)

    def check_priority_live(self):
        self.check_stock_live(priority=True)

    def check_priority_call(self):
        """Drive two off-beam tracks and a conversation through the real listener."""
        import os
        self.device(paced=True)
        self.latch.write_text('1\n')
        endpoint, path = self.work/'wakeword.sock', self.work/'feed.sock'
        invoke('make', '-C', SOURCE, 'waked', f'DIR={self.work}',
               f'CXXFLAGS=-O2 -DPATH_ROOT=\\"{self.base}\\"')
        with socket.socket(socket.AF_UNIX) as feed, ExitStack() as stack:
            feed.settimeout(5)
            feed.bind(str(path))
            feed.listen()
            proc = stack.enter_context(subprocess.Popen([
                self.work/'waked', '--runtime', os.environ['ORT_LIB'], '--models', SOURCE/'build/oww',
                '--priority', '--socket', path, '--libreecho', endpoint]))
            try:
                for _ in range(300):
                    if endpoint.is_socket() or proc.poll() is not None:
                        break
                    time.sleep(.01)
                trace = stack.enter_context(source_client._request(endpoint, 'subscribe_trace', {}, 3))
                self.assertTrue(json.loads(trace.readline())['data']['subscribed'])
                self.latch.write_text('0\n')
                peer = stack.enter_context(feed.accept()[0])
                peer.settimeout(3)
                with peer.makefile('rb') as request:
                    command = json.loads(request.readline())['cmd']
                if command == 'subscribe_detector':
                    peer.sendall(struct.pack('<Q', 1))  # session-aware micd capture ID
                else:
                    self.assertEqual(command, 'subscribe_listener')
                pcm = bytes(1024) + struct.pack('<h', 100)*HOP + struct.pack('<h', 200)*HOP + bytes(1024)
                for hop in range(26):
                    call = 37 if 6 <= hop <= 15 else 0
                    peer.sendall(struct.pack('<Q11i4B', hop*HOP, 1, 2, 41, 42, 0, 0,
                                             90, 180, 0, 0, 0, 0, 0, 0, call) + pcm)
                    if not hop or hop % 5:
                        continue
                    row = json.loads(trace.readline())
                    self.assertEqual(row['sample'], hop*HOP)
                    if hop in (5, 25):
                        self.assertIsNotNone(row['discovery'])
                        self.assertEqual({row[k]['id'] for k in ('source', 'second')}, {41, 42})
                        self.assertEqual(row['calls'], 2)
                    else:  # The first aligned packet after the call still contains call audio.
                        self.assertEqual(row['conversation'], bool(call))
                        self.assertEqual(row['calls'], 0)
                        self.assertTrue(all(row[k] is None for k in ('discovery', 'source', 'second')))
                if sys.platform.startswith('linux') and {1, 2, 3} <= os.sched_getaffinity(0):
                    masks = [os.sched_getaffinity(int(t.name)) for t in Path(f'/proc/{proc.pid}/task').iterdir()]
                    for cpu in (1, 2, 3):
                        self.assertIn({cpu}, masks)
                peer.close()
                self.assertEqual(proc.wait(timeout=4), 0)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=2)

    def check_stock_live(self, priority=False):
        """Exercise the actual two-socket agent protocol and both sides of a mute."""
        import os
        from tools.micd.eval import rooms
        self.device(paced=True)
        self.latch.write_text('1\n')
        endpoint = self.work/'wakeword.sock'
        invoke('make', '-C', SOURCE, 'waked', f'DIR={self.work}',
               f'CXXFLAGS=-O2 -DPATH_ROOT=\\"{self.base}\\"')
        signal = np.zeros(5*RATE)
        word = rooms.read(SOURCE/'build/alexa-voices/Samantha-wake.wav')/32768
        signal[2*RATE:2*RATE+len(word)] = word
        self.source.write_bytes(scene.pack(scene.project([(signal, 145)])))

        def call(cmd):
            with source_client._request(endpoint, cmd, {}, 2) as f:
                return json.loads(f.readline())

        with self.serving() as path, self.ring() as (ring, _, actions), subprocess.Popen([
            self.work/'waked', '--runtime', os.environ['ORT_LIB'], '--models', SOURCE/'build/oww',
            '--socket', path, '--libreecho', endpoint, '--ring', ring,
            *(['--priority'] if priority else [])
        ], stdout=subprocess.PIPE) as proc, ExitStack() as stack:
            try:
                for _ in range(300):
                    if endpoint.is_socket() or proc.poll() is not None:
                        break
                    time.sleep(.01)
                self.assertFalse(call('status')['data']['capture_active'])
                self.assertFalse(call('listen')['ok'])
                self.assertFalse(self.log.exists())
                events = stack.enter_context(source_client._request(endpoint, 'subscribe', {}, 4))
                self.assertTrue(json.loads(events.readline())['data']['subscribed'])
                self.latch.write_text('0\n')
                with source_client._request(endpoint, 'stream_audio', {}, 3) as audio:
                    self.assertTrue(json.loads(audio.readline())['data']['sample_indexed'])
                    self.assertEqual(len(audio.read(536)), 536)
                    self.latch.write_text('1\n')
                    audio.read()  # End the PCM stream and discard all detector history.
                self.assertFalse(call('status')['data']['capture_active'])
                audio = stack.enter_context(source_client._request(endpoint, 'stream_audio', {}, 3))
                self.assertTrue(json.loads(audio.readline())['ok'])
                traces = stack.enter_context(source_client._request(endpoint, 'subscribe_trace', {}, 3))
                self.assertTrue(json.loads(traces.readline())['data']['subscribed'])
                self.latch.write_text('0\n')
                clocks, decisions = [], []
                for block in source_client._blocks(audio, 24+2*HOP):
                    magic, version, flags, start, count, pad = struct.unpack_from('<IHHQII', block)
                    self.assertEqual((magic, version, flags, count, pad), (0x3153564c, 1, 0, HOP, 0))
                    clocks.append(start)
                    # Subscribers are nonblocking. Drain both feeds as they
                    # arrive so the test never simulates a stalled monitor.
                    if start and start % 1280 == 0:
                        row = json.loads(traces.readline())
                        self.assertEqual(row['sample'], start)
                        self.assertEqual(row['policy'], 'priority' if priority else 'hybrid')
                        if row['hit']:
                            decisions.append(row['hit'])
                    if start >= 4*RATE:
                        break
                self.assertEqual(clocks, list(range(0, 4*RATE+1, HOP)))
                event = json.loads(events.readline())
                self.assertEqual(event['event'], 'wake_detected')
                self.assertIn(event['data']['detection_sample'], clocks)
                self.assertEqual([h['sample'] for h in decisions], [event['data']['detection_sample']])
                state = call('status')['data']
                self.assertEqual(state['listener'], 'micd-hybrid')
                self.assertTrue(state['inference_active'])
                self.assertEqual((state['event_clients'], state['audio_clients']), (1, 1))
                self.assertEqual(state['detected_count'], 1)
                # The selected source is green after the wake flash. A
                # button request returns to the center mic without flashing.
                rows = [actions.get_nowait().get('pixels') for _ in range(actions.qsize())]
                self.assertIn(GREEN*12, rows)
                self.assertIn(GREEN, rows[-1])
                self.assertNotEqual(rows[-1], GREEN*12)
                self.assertTrue(call('listen')['data']['listening'])
                self.assertEqual(json.loads(events.readline())['data']['model'], 'button')
                self.assertEqual(proc.wait(timeout=5), 0)
                self.assertEqual(event['data']['detection_sample'], json.loads(proc.stdout.readline())['sample'])
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=2)
            frames = [actions.get_nowait() for _ in range(actions.qsize())]
            self.assertEqual(frames[-1]['action'], 'stop')
            self.assertNotIn(GREEN, frames[-2]['pixels'])
            self.assertNotIn(GREEN*12, [f.get('pixels') for f in frames])
        self.assertFalse(endpoint.exists())

    def check_alexa_stream(self, competing):
        # Invoked by make test-waked with the pinned local assets.
        from tools.micd.eval import rooms
        import os
        self.device(paced=True)
        signal = np.zeros(5*RATE)
        word = rooms.read(SOURCE/'build/alexa-voices/Samantha-wake.wav')/32768
        signal[2*RATE:2*RATE+len(word)] = word
        sources = [(signal, 145)]
        if competing:
            sources.append((scene.tone(5, 185, 1.5)*.004, 25))
        self.source.write_bytes(scene.pack(scene.project(sources)))
        with self.serving() as path, ExitStack() as stack:
            # A missing display must not block inference. With a competing
            # source exercise the complete path through ringd to the mock ledd.
            ring = self.work/'missing.sock'
            if competing:
                ring, _, actions = stack.enter_context(self.ring())
            result = invoke(SOURCE/'build/waked', '--socket', path,
                            '--models', SOURCE/'build/oww', '--runtime', os.environ['ORT_LIB'],
                            '--ring', ring, '--stats')
        work = dict(pair.split('=') for pair in result.stderr.decode().split())
        self.assertEqual(int(work['received']), len(signal)//HOP-1)
        if competing:
            self.assertGreater(int(work['extra']), 0)
            self.assertLessEqual(int(work['extra']), int(work['discovery'])+1)
            self.assertGreater(int(work['starts']), 0)
        else:
            # One speaker never starts the extra stream.
            self.assertEqual((int(work['extra']), int(work['starts'])), (0, 0))
        events = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual(len(events), 1)
        e = events[0]
        self.assertEqual(e['type'], 'wake')
        self.assertGreater(e['source_id'], 0)
        self.assertLessEqual(compare.error(e['azimuth_deg'], 145), 20)
        self.assertGreaterEqual(e['confidence'], .55)
        self.assertTrue(e['held'])
        if competing:
            frames = [actions.get_nowait() for _ in range(actions.qsize())]
            self.assertEqual(frames[-1]['action'], 'stop')
            rows = [f['pixels'] for f in frames if f['action'] == 'rgb']
            flash = rows.index(GREEN*12)
            self.assertTrue(any(RED in row for row in rows[:flash]))
            peaks = [i for row in rows[flash+1:] if row != GREEN*12
                     for i in range(12) if row[6*i:6*i+6] == GREEN]
            self.assertTrue(peaks)
            for pixel in peaks:
                self.assertLessEqual(compare.error(45+30*pixel, e['azimuth_deg']), 15)

    def test_hold_and_release(self):
        for seconds in (-.1, 30.01, float('nan'), True):
            with self.assertRaises(ValueError):
                source_client.hold_source(self.work/'absent', 1, seconds)
        self.device(paced=True)
        pcm = scene.project([(scene.tone(2, 180, 2)*.05, 95)])
        self.source.write_bytes(scene.pack(pcm))
        with self.serving() as path, source_client.subscribe(path) as messages:
            tracks = (s for m in messages for s in m.get('sources', []))
            first = next(tracks)
            sid = first['id']
            self.assertFalse(first['held'])
            with self.assertRaises(LookupError):
                source_client.hold_source(path, sid+100)
            source_client.hold_source(path, sid)
            self.assertTrue(next(s for s in tracks if s['id'] == sid and s['held']))
            source_client.hold_source(path, sid, 0)
            self.assertTrue(next(s for s in tracks if s['id'] == sid and not s['held']))
            list(tracks)

    def test_stream_on_demand(self):
        self.device()
        raw = bytearray(self.raw.read_bytes())
        # Preserve all nine lanes, including bytes the DSP never uses and
        # newline characters that must not be interpreted as JSON boundaries.
        raw[::3] = b'\n' * (len(raw)//3)
        self.source.write_bytes(raw)
        # A legacy keyword option must not change source lifetimes in serve.
        frames = self.replay(raw=self.source)
        with self.serving('--keyword', self.word) as path:
            with source_client.subscribe(path) as messages:
                blocks = self.check_lifecycle(list(messages))
        # The final hop needs lookahead and must not be flushed on capture loss.
        self.assertEqual(len(blocks), len(raw)//(HOP*27)-1)
        self.assertEqual(b''.join(b['raw'] for b in blocks), raw[:len(blocks)*HOP*27])
        self.assertTrue(any(b['growth_deg'] for b in blocks))
        for b in blocks:
            self.assertLessEqual(len(b['growth_deg']), 3)
            for s in b['sources']:
                self.assertTrue(-40 <= s['snr_db'] <= 40)
                self.assertFalse(s['held'])
        self.assertEqual(max(len(b['sources']) for b in blocks), 3)
        self.assertFalse(blocks[0]['sources'])
        outputs = [(self.out / f'source-{i}.wav').read_bytes()[44:] for i in (1, 2, 3)]
        for block, frame in zip(blocks, frames):
            self.assertEqual(frame['lock'], -1)
            begin = block['sample'] * 2
            end = begin + HOP * 2
            expected = {t['id']: (slot, t['deg']) for slot, t in enumerate(frame['tracks'])
                        if t['deg'] >= 0}
            self.assertCountEqual([s['id'] for s in block['sources']], expected.keys())
            for source in block['sources']:
                slot, bearing = expected[source['id']]
                self.assertEqual(source['azimuth_deg'], bearing)
                self.assertEqual(source['pcm'], outputs[slot][begin:end])

        # Preserve the old offline template/target reconstruction check.
        self.out = self.work / 'keyword'
        tagged = self.replay('--keyword', self.word, raw=self.source)
        target = (self.out / 'target.wav').read_bytes()[44:]
        sources = [(self.out / f'source-{i}.wav').read_bytes()[44:] for i in (1, 2, 3)]
        locked = set()
        for i, frame in enumerate(tagged):
            slot = frame['lock']
            if slot >= 0:
                begin = i*HOP*2
                self.assertEqual(sources[slot][begin:begin+2*HOP], target[begin:begin+2*HOP])
                locked.add(frame['tracks'][slot]['id'])
        self.assertEqual(len(locked), 1)

    def test_stream_slot_reuse_and_reconnect(self):
        self.device()
        sound = scene.tone(.6, 139, 1.65)*.06
        signal = np.zeros(9*RATE)
        signal[:len(sound)] = sound
        signal[4*RATE:4*RATE+len(sound)] = sound
        self.source.write_bytes(scene.pack(scene.project([(signal, 40)])))
        with self.serving() as path:
            # A stock mono consumer must never be handed multiplexed audio.
            with socket.socket(socket.AF_UNIX) as peer:
                peer.settimeout(2)
                peer.connect(str(path))
                peer.sendall(b'{"v":1,"id":1,"cmd":"stream_mono","args":{}}\n')
                self.assertEqual(peer.recv(1), b'')
            self.assertFalse(self.log.exists())
            for _ in range(2):
                with source_client.subscribe(path) as messages:
                    items = []
                    for message in messages:
                        items.append(message)
                        if message['type'] == 'source_removed' and message['sample'] < 4*RATE:
                            with source_client.subscribe_source(path, message['id']) as expired:
                                self.assertEqual(list(expired), [])
                self.check_lifecycle(items)
                events = [m for m in items if m['type'] != 'audio']
                self.assertEqual([e['type'] for e in events], ['source_added', 'source_removed']*2)
                self.assertNotEqual(events[0]['id'], events[2]['id'])
                self.assertGreater(events[1]['sample'], 3.5*RATE)
                self.assertLess(events[1]['sample'], 4*RATE)
                self.assertLess(events[3]['sample'], 9*RATE-HOP)

    def test_long_pause_keeps_both_steady_and_intermittent_sources(self):
        voice = np.zeros(7*RATE)
        phrase = scene.tone(.8, 159, 2)*.05
        resume = len(phrase) + 3*RATE
        voice[:len(phrase)] = phrase
        voice[resume:resume+len(phrase)] = phrase
        noise = np.zeros_like(voice)
        pulse = scene.tone(.08, 218, 1.1)*.04
        # Each pulse used to be too short to earn the longer timeout.
        for seconds in (1.2, 1.9, 2.6):
            start = round(seconds*RATE)
            noise[start:start+len(pulse)] = pulse
        raw = self.work / 'raw'
        raw.write_bytes(scene.pack(scene.project([(voice, 145), (noise, 240)])))
        frames = self.replay(raw=raw)

        def ids(frame):
            return {t['id'] for t in frame['tracks'] if t['deg'] >= 0}

        first = RATE//2//HOP
        speaker, = ids(frames[first])
        self.assertTrue(all(speaker in ids(f) for f in frames[first:]))
        both = ids(frames[2*RATE//HOP])
        self.assertEqual(len(both), 2)
        self.assertTrue(all(ids(f) == both for f in frames[2*RATE//HOP:5*RATE//HOP]))
        self.assertEqual(ids(frames[-1]), {speaker})

    def test_single_brief_source_stays_visible_for_three_seconds(self):
        self.device()
        signal = np.zeros(4*RATE)
        pulse = scene.tone(.08, 218, 1.1)*.04
        signal[:len(pulse)] = pulse
        self.source.write_bytes(scene.pack(scene.project([(signal, 220)])))
        with self.serving() as path, source_client.subscribe(path) as messages:
            items = list(messages)
        blocks = self.check_lifecycle(items)
        added, removed = [m for m in items if m['type'] != 'audio']
        self.assertEqual(added['id'], removed['id'])
        self.assertGreaterEqual(removed['sample'] - added['sample'], 3*RATE)
        self.assertLess(removed['sample'], 3.6*RATE)
        self.assertEqual(blocks[2*RATE//HOP]['sources'][0]['id'], added['id'])

    def full_room(self, resume=False):
        sources = []
        for i, angle in enumerate((0, 90, 180, 270)):
            signal = np.zeros(4*RATE)
            start = i*RATE*3//4
            tone = scene.tone(.65, 150+10*i, 1.65)*.06
            signal[start:start+len(tone)] = tone
            if i == 0 and resume:
                # The quieter talker and the loud newcomer start together.
                signal[9*RATE//4:9*RATE//4+len(tone)] = tone*.4
            sources.append((signal, angle))
        return scene.pack(scene.project(sources))

    def test_returning_source_keeps_id_under_slot_pressure(self):
        for resume in (False, True):
            with self.subTest(resume=resume):
                self.out = self.work/f'pressure-{resume}'
                raw = self.work/'pressure.raw'
                raw.write_bytes(self.full_room(resume))
                frames = self.replay(raw=raw)

                def at(seconds):
                    tracks = frames[int(seconds*RATE/HOP)]['tracks']
                    return {s['deg']: s['id'] for s in tracks if s['deg'] >= 0}

                before, after = at(2.1), at(2.6)
                self.assertEqual(set(before), {0, 90, 180})
                self.assertEqual(set(after), {0 if resume else 90, 180, 270})
                self.assertNotIn(after[270], before.values())
                for angle in before.keys() & after.keys():
                    self.assertEqual(before[angle], after[angle])

    def test_new_source_reclaims_oldest_quiet_unheld_slot(self):
        self.device(paced=True)
        self.source.write_bytes(self.full_room())
        with self.serving() as path, source_client.subscribe(path) as messages:
            items = []
            for message in messages:
                items.append(message)
                if message['type'] == 'source_added' and message['sample'] < RATE//2:
                    source_client.hold_source(path, message['id'], 5)
        blocks = self.check_lifecycle(items)
        north, east, south, west = [m['id'] for m in items if m['type'] == 'source_added']

        def ids(t):
            return {s['id'] for s in blocks[int(t*RATE/HOP)]['sources']}

        self.assertEqual(ids(2.1), {north, east, south})
        self.assertEqual(ids(2.6), {north, south, west})
        self.assertTrue(any(s['held'] and s['id'] == north
                            for s in blocks[3*RATE//HOP]['sources']))

    def test_stream_mute_discards_pending_audio(self):
        self.device(mute_after=50)
        with self.serving() as path:
            with source_client.subscribe(path) as messages:
                items = list(messages)
        blocks = self.check_lifecycle(items)
        self.assertTrue(blocks)
        self.assertEqual(items[-1]['type'], 'source_removed')
        # First query precedes launch, then at most one full hop per allowed
        # read. The priming hop plus any partial input must stay private.
        self.assertLessEqual(len(blocks), 48)
        self.assertEqual(len(self.queries), 51)

    def test_stalled_reader_does_not_hold_capture(self):
        self.device()
        self.source.write_bytes(self.raw.read_bytes())
        with self.serving() as path, socket.socket(socket.AF_UNIX) as stalled:
            stalled.settimeout(3)
            stalled.connect(str(path))
            stalled.sendall(b'{"v":1,"id":1,"cmd":"stream_sources","args":{}}\n')
            # The second subscriber runs concurrently. Keep the first unread
            # long enough to exhaust its queue while the second keeps going.
            with source_client.subscribe(path) as messages:
                first = next(messages)
                self.assertEqual(first['sample'], 0)
                self.assertEqual(first['raw'], self.raw.read_bytes()[:HOP*27])
                rest = list(messages)
                self.assertEqual(sum(m['type'] == 'audio' for m in rest)+1,
                                 self.raw.stat().st_size//(27*HOP)-1)
            with stalled.makefile('rb') as stream:
                partial = stream.read()
            self.assertGreater(len(partial), 0)
            self.assertLess(len(partial), self.raw.stat().st_size)

    def test_reader_rejects_truncated_audio(self):
        header = b'{"type":"audio","sample":0,"samples":256,"raw_bytes":6912,"sources":[{"id":1}]}\n'
        for payload in (header[:-1], header+bytes(6911), header+bytes(6912+511)):
            with self.assertRaises(EOFError):
                list(source_client._messages(io.BytesIO(payload)))

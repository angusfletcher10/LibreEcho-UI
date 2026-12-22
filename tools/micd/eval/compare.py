"""Run the paired micd/arrayd speech benchmark. See README.md for scoring."""
import argparse
import ctypes as ct
from hashlib import sha256
from itertools import permutations
import json
from pathlib import Path
import platform
import subprocess
import tempfile
import time

import numpy as np

if __package__:
    from . import rooms
else:
    import rooms

HERE = Path(__file__).resolve().parent
TRACK = HERE.parents[2]/'src/adapter/tracking'
HOP, W = rooms.HOP, rooms.WINDOW
ENGINES = ('micd', 'arrayd')
TAPS = ('filtered', 'linear', 'null', 'mvdr')
RESULT = np.dtype([('tracks', '<f4', (2, 5, 2)), ('audio', '<i2', (4, 2, HOP)),
                   ('source_stem', '<i2', (4, 2, HOP))])


def digest(data):
    return sha256(data).hexdigest()


def build(other, tmp):
    # Freeze the tested files before building. Never build in the other checkout.
    files = {}
    src = tmp / 'src'
    src.mkdir()
    for name in ('ar_math.c', 'ar_math.h', 'ar_array.c', 'ar_array.h',
                 'ar_beam.c', 'ar_pipeline.c', 'ar_pipeline.h', 'ar_io.c', 'ar_io.h', 'arraysim.c'):
        data = (other / 'src' / name).read_bytes()
        (src / name).write_bytes(data)
        files[name] = digest(data)
    for name in ('beam.cpp', 'beam.h', 'fft.h', 'spatial.cpp', 'spatial.h', 'ears.cpp', 'ears.h',
                 'listener.h', 'eval/replay.cpp', 'eval/driver.cpp', 'eval/compare.py',
                 'eval/rooms.py'):
        directory = HERE.parent if name.startswith('eval/') else TRACK
        files[name] = digest((directory / name).read_bytes())
    # arrayd stays C. Only the bridge and micd's beamformer are C++.
    common = ['cc', '-O3', '-std=c11', '-D_POSIX_C_SOURCE=200809L', '-D_DARWIN_C_SOURCE',
              '-I', src]
    lib = tmp / 'runner.so'
    sim = tmp / 'arraysim'
    objects = []
    for name in ('ar_math', 'ar_array', 'ar_beam', 'ar_pipeline'):
        objects.append(tmp / f'{name}.o')
        subprocess.run(common + ['-fPIC', '-c', src/f'{name}.c', '-o', objects[-1]],
                       check=True, timeout=45)
    subprocess.run(['c++', '-O3', '-std=c++20', '-I', TRACK, '-I', src, '-fPIC', '-shared',
                    HERE/'driver.cpp', *objects, '-lm', '-o', lib], check=True, timeout=45)
    subprocess.run(common + [src/'ar_math.c', src/'ar_array.c', src/'ar_io.c',
                             src/'arraysim.c', '-lm', '-o', sim], check=True, timeout=45)
    core = ct.CDLL(str(lib)).run_core
    core.argtypes = [ct.c_int, ct.c_void_p, ct.c_void_p, ct.c_int, ct.c_int, ct.c_int, ct.c_void_p]
    core.restype = ct.c_int
    return core, sim, files


def execute(core, raw, stem, wake, delay=0, reverse=False):
    n = len(raw)
    if raw.shape != (n, 9, 3) or raw.dtype != np.uint8 or not raw.flags.c_contiguous:
        raise ValueError('invalid raw array')
    if stem is not None and (stem.shape != (n, 7) or stem.dtype != np.int16 or
                             not stem.flags.c_contiguous):
        raise ValueError('invalid reference')
    data = np.zeros(n//HOP-1, dtype=RESULT)
    costs = {}
    for j in ((1, 0) if reverse else (0, 1)):
        t = time.process_time()
        error = core(j, raw.ctypes.data, None if stem is None else stem.ctypes.data,
                     n, wake, wake+delay, data.ctypes.data)
        costs[ENGINES[j]] = (time.process_time()-t) * 1000 / (n/rooms.RATE)
        if error:
            raise RuntimeError(f'core error {error}')
    return data, costs


def pcm(raw):
    return raw[:, :7, 1:].copy().view('<i2').reshape(len(raw), 7)


def db(num, den):
    return float(10*np.log10(max(num, 1e-12) / max(den, 1e-12)))


def energy(signal):
    return np.sum(np.square(signal, dtype=np.float64))


def sdr(x, y):
    x = x.astype(np.float64)
    ref = x * (np.sum(x*y)/energy(x))
    return db(energy(ref), energy(y-ref)) if np.any(y) else -120.


def score(x, mix, y, wanted):
    """x = target-only centre mic. wanted = target through frozen mixture filters."""
    x, mix, y, wanted = (v.astype(np.float64) for v in (x, mix, y, wanted))
    before = db(energy(x), energy(mix-x))
    after = db(energy(wanted), energy(y-wanted))
    return {'snr_gain': after-before, 'sdr_gain': sdr(x, y)-sdr(x, mix),
            'target_level': db(energy(wanted), energy(x)),
            'noise_level': db(energy(y-wanted), energy(mix-x))}


def error(a, b):
    return abs((a-b+180) % 360-180)


def match(angles, tracks):
    # Every estimated track can explain at most one physical source. Maximise
    # matches within 20 degrees before minimising total circular error.
    candidates = np.array(list(permutations(range(4), angles.shape[1])))
    cost = error(angles[:, :, None], tracks[:, None, :, 1])
    cost[(cost > 20) | (tracks[:, None, :, 0] == 0)] = 1000
    rows = np.arange(angles.shape[1])
    totals = cost[:, rows, candidates].sum(axis=2)
    slots = candidates[totals.argmin(axis=1)]
    distance = np.take_along_axis(cost, slots[:, :, None], axis=2)[:, :, 0]
    return slots, distance


def assess(room, marked, unmarked, audio_dir):
    truth = room.angles[W]
    raw = pcm(room.raw)[:, 6].reshape(-1, HOP)[W]
    target = room.target[:, 6].reshape(-1, HOP)[W]
    result = {}
    if audio_dir:
        for name, clip in [('raw', raw), ('reference', target)]:
            rooms.write(audio_dir / f'{name}.wav', clip)
    for j, name in enumerate(ENGINES):
        lock = marked['tracks'][W, j, 0]
        present = lock[:, 0] > 0
        correct = present & (error(lock[:, 1], truth[:, 0]) <= 20)
        tracks = unmarked['tracks'][W, j, 1:]
        slots, distance = match(truth, tracks)
        good = distance <= 20
        indices = np.arange(len(slots)), slots[:, 0], j
        chosen = np.where(good[:, :1], unmarked['audio'][W][indices], raw)
        isolated = np.where(good[:, :1], unmarked['source_stem'][W][indices], target)
        source_score = score(target, raw, chosen, isolated)
        ids = tracks[np.arange(len(slots))[:, None], slots, 0]
        changes = (ids[1:] != ids[:-1]) & good[1:] & good[:-1]
        result[name] = dict(
            woke=bool(correct[0]), locked_pct=float(present.mean()*100),
            correct_pct=float(correct.mean()*100),
            recall=float(100*good.mean()),
            precision=float(100*good.sum()/max(1, np.count_nonzero(tracks[:, :, 0]))),
            switches=int(changes.sum()),
            source_pct=float(100*good[:, 0].mean()),
            source_snr_gain=source_score['snr_gain'], source_sdr_gain=source_score['sdr_gain'])
        if audio_dir:
            rooms.write(audio_dir / f'{name}-source.wav', chosen)
        for k in range(2*j, 2*j+2):
            # Identical passthrough on missing lock. Wrong locks stay in.
            y, wanted = marked['audio'][W, k].transpose(1, 0, 2)
            y = np.where(present[:, None], y, raw)
            wanted = np.where(present[:, None], wanted, target)
            result[TAPS[k]] = score(target, raw, y, wanted)
            if audio_dir:
                rooms.write(audio_dir / f'{TAPS[k]}.wav', y)
    return result


def run(other, voice_dir, out):
    out.mkdir(mode=0o700)
    results = []
    with tempfile.TemporaryDirectory() as scratch:
        tmp = Path(scratch)
        core, sim, files = build(other, tmp)
        for i, room in enumerate(rooms.generate(sim, voice_dir, tmp)):
            marked, _ = execute(core, room.raw, room.target, rooms.WAKE)
            # A shadow made of the entire mixture must reconstruct *all*
            # output samples. Catch mistakes in alignment, masks and scaling.
            control, _ = execute(core, room.raw, pcm(room.raw), rooms.WAKE)
            if not np.array_equal(control['audio'][:, :, 0], control['audio'][:, :, 1]):
                raise ValueError(f'{room.name}: frozen-filter reconstruction failed')
            if not np.array_equal(control['audio'][:, :, 0], marked['audio'][:, :, 0]):
                raise ValueError('reference changed audio')
            unmarked, _ = execute(core, room.raw, room.target, 0)
            check, _ = execute(core, room.raw, pcm(room.raw), 0)
            timed, cpu = execute(core, room.raw, None, 0, reverse=i % 2)
            if (not np.array_equal(check['audio'], check['source_stem']) or
                    not np.array_equal(timed['audio'], unmarked['audio'])):
                raise ValueError(f'{room.name}: source reconstruction failed')
            path = out / f'{i:02d}'
            path.mkdir()
            row = assess(room, marked, unmarked, path)
            voice = rooms.VOICES[room.index][0]
            # Alternative markers use the end of audible speech instead of
            # the fixed 800 ms word slot. Keep the scored window unchanged.
            word = abs(rooms.read(voice_dir / f'{voice}-wake.wav'))
            last = np.flatnonzero(word > .015*word.max())[-1]
            end = rooms.START+(int(last)//HOP+1)*HOP
            for label, delay in [('word_end', 0), ('late', 19*HOP)]:
                if end+delay > W.start*HOP:
                    raise ValueError('wake delivery exceeds scoring window')
                other_mark, _ = execute(core, room.raw, room.target, end, delay)
                alt = assess(room, other_mark, unmarked, None)
                row[label] = {key: alt[key]['snr_gain'] for key in TAPS}
                row[label]['sample'] = end
            row.update(scene=room.name, voice=voice, cpu=cpu,
                       raw_sha256=digest(room.raw), stem_sha256=digest(room.target))
            results.append(row)
            print(f'{i+1:2} {room.name:14} {row["voice"]:9}',
                  ' '.join(f'{row[k]["snr_gain"]:6.2f}' for k in TAPS), flush=True)
    meta = {'files': files, 'platform': platform.system()+' '+platform.machine(),
            'compiler': subprocess.check_output(['cc', '--version'], text=True, timeout=5).splitlines()[0],
            'rows': results}
    (out / 'results.json').write_text(json.dumps(meta, indent=2, allow_nan=False)+'\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--arrayd', required=True, type=Path)
    parser.add_argument('--voices', required=True, type=Path)
    parser.add_argument('--out', required=True, type=Path)
    args = parser.parse_args()
    run(args.arrayd.resolve(), args.voices.resolve(), args.out.resolve())

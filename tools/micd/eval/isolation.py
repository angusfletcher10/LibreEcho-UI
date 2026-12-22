"""Replay the wake event against published sources. Truth is used only for grading."""
import argparse
import ctypes as ct
import subprocess
import json
from pathlib import Path
import tempfile

import numpy as np

if __package__:
    from . import compare, rooms
else:
    import compare, rooms

W, HOP, RATE = rooms.WINDOW, rooms.HOP, rooms.RATE


def route(tracks, events):
    """A listener can retain 1 s of published audio for the start of a command.

    Follow the emitted ID. If it disappears or the wake has only a bearing,
    accept a unique nearby source. No identity is inferred from slot order.
    -1 requests the centre mic. Never infer where or when a wake should be.
    """
    selected = np.full(len(tracks), -1, int)
    for event in events:
        sid, angle = event['source_id'], event['azimuth_deg']
        start = event['emitted_sample']//HOP
        if angle is None:
            continue
        # Search backwards for buffered audio separately. Do not let a track
        # from the past override the live ID chosen at detection.
        for indices in (range(start-1, max(-1, start-1-RATE//HOP), -1),
                        range(start, len(tracks))):
            current, direction = sid, angle
            for r in indices:
                row = tracks[r]
                choices = np.flatnonzero(row[:, 0] == current) if current else []
                if not len(choices):
                    choices = np.flatnonzero((row[:, 0] > 0) &
                                             (compare.error(row[:, 1], direction) <= 20))
                if len(choices) == 1:
                    k = choices[0]
                    current, direction = row[k]
                    selected[r] = k
                else:
                    selected[r] = -1
    return selected


def grade(room, data, engine, events, window, audio=None, begin=0):
    tracks = data['tracks'][:, engine, 1:].copy()
    tracks[:begin//HOP] = 0
    chosen = route(tracks, events)
    active = chosen >= 0
    index = np.arange(len(tracks)), chosen, engine
    bearing = tracks[index[:2]][:, 1]
    correct = active & (compare.error(bearing, room.angles[:len(tracks), 0]) <= 20)
    center, target = (a[:len(tracks)*HOP, 6].reshape(-1, HOP)
                      for a in (compare.pcm(room.raw), room.target))
    y = np.where(active[:, None], data['audio'][index], center)
    wanted = np.where(active[:, None], data['source_stem'][index], target)
    return metrics(target, center, y, wanted, active, correct, window, audio)


def metrics(target, center, y, wanted, active, correct, window, audio):
    if audio:
        rooms.write(audio, y.reshape(-1))
    x, mix, y, wanted = [v[window] for v in (target, center, y, wanted)]
    before = compare.db(compare.energy(x), compare.energy(mix.astype(float)-x))
    metrics = compare.score(x, mix, y, wanted)
    return dict(metrics, snr_in=before, snr_out=before+metrics['snr_gain'],
                coverage=float(correct[window].mean()), wrong=float((active & ~correct)[window].mean()),
                fallback=float((~active[window]).mean()))


def build_focus(tmp):
    lib = tmp/'focus.so'
    subprocess.run(['cc', '-O3', '-std=c11', '-fPIC', '-shared', compare.HERE/'focus.c',
                    '-I', compare.TRACK, compare.TRACK/'spatial.c', '-lm', '-o', lib], check=True, timeout=45)
    fn = ct.CDLL(str(lib)).focus
    fn.argtypes = [ct.c_void_p, ct.c_void_p, ct.c_int, ct.c_int, ct.c_int,
                   ct.c_void_p, ct.c_void_p, ct.c_void_p]
    fn.restype = ct.c_int
    return fn


def focus(fn, room, events, window, audio=None, check=False):
    # This listener uses the frozen background after a real, directed wake.
    # A missed or unlocalised wake earns exactly zero improvement.
    hops = len(room.raw)//HOP-1
    center, target = (a[:hops*HOP, 6].reshape(-1, HOP) for a in (compare.pcm(room.raw), room.target))
    y, wanted = center.copy(), target.copy()
    active = np.zeros(hops, bool)
    correct = active.copy()
    # The latest wake supersedes the previous focus. It takes effect only
    # from that packet onwards, without revising previously routed audio.
    for event in events:
        if event['azimuth_deg'] is None:
            continue
        decision = event['emitted_sample']//HOP
        angle = event['azimuth_deg']
        def run(shadow):
            out, ref = np.empty_like(y), np.empty_like(y)
            angles = np.empty(hops, np.int16)
            if fn(room.raw.ctypes.data, shadow.ctypes.data, hops, decision, angle,
                  out.ctypes.data, ref.ctypes.data, angles.ctypes.data):
                raise RuntimeError('focus failed')
            return out, ref, angles
        out, ref, angles = run(room.target)
        if check:
            control, identical, check_angles = run(compare.pcm(room.raw))
            if not (np.array_equal(control, identical) and np.array_equal(out, control)
                    and np.array_equal(angles, check_angles)):
                raise ValueError('focus shadow altered the result')
        active[decision:] = True
        correct = active & (compare.error(angles, room.angles[:hops, 0]) <= 20)
        y[active], wanted[active] = out[active], ref[active]
    return metrics(target, center, y, wanted, active, correct, window, audio)


def verify(core, room):
    data, _ = compare.execute(core, room.raw, room.target, 0)
    control, _ = compare.execute(core, room.raw, compare.pcm(room.raw), 0)
    raw, _ = compare.execute(core, room.raw, None, 0)
    if not (np.array_equal(data['audio'], raw['audio']) and
            np.array_equal(data['tracks'], raw['tracks']) and
            np.array_equal(control['audio'], control['source_stem'])):
        raise ValueError('reference changed the DSP or failed reconstruction')
    return data


def credit(rows):
    # Score only after routing. A false trigger can accidentally clean up
    # a later command. Give no improvement for a missed invocation, retain
    # the actual events and count all out-of-window triggers separately.
    for row in rows:
        for name, values in row['streams'].items():
            if not row['results'][name.removesuffix('_focus')]['hit']:
                values.update(snr_out=values['snr_in'], snr_gain=0., sdr_gain=0.,
                              target_level=0., noise_level=0., coverage=0., wrong=0., fallback=1.)


def summarize(rows):
    metrics = ('snr_in', 'snr_out', 'snr_gain', 'sdr_gain', 'target_level', 'noise_level',
               'coverage', 'wrong', 'fallback')
    print(' '.join(metrics))
    for key in rows[0]['streams']:
        part = [r['streams'][key] for r in rows]
        print(f'{key:24}', *(f'{np.mean([v[m] for v in part]):6.2f}' for m in metrics),
              '>=80%', sum(v['coverage'] >= .8 for v in part))


def run(arrayd, build, results, out):
    report = json.loads(results.read_text())
    rows = [r for r in report['rows'] if r['set'] == 'alexa']
    out.mkdir(mode=0o700)
    with tempfile.TemporaryDirectory() as scratch:
        tmp = Path(scratch)
        core, sim, files = compare.build(arrayd, tmp)
        fn = build_focus(tmp)
        if any(report['files'][key] != value for key, value in files.items()):
            raise ValueError('frontend changed since wake evaluation')
        for i, (row, room) in enumerate(zip(rows, rooms.generate(sim, build/'alexa-voices', tmp), strict=True)):
            if row['raw_sha256'] != compare.digest(room.raw):
                raise ValueError('audio changed since wake evaluation')
            data = verify(core, room)
            path = out/f'{i:02d}'
            path.mkdir()
            rooms.write(path/'center.wav', compare.pcm(room.raw)[:, 6])
            rooms.write(path/'reference.wav', room.target[:, 6])
            row['streams'] = {}
            for j, engine in enumerate(compare.ENGINES):
                for mode in ('tracks', 'replay', 'full', 'combined', 'late_full', 'late_combined'):
                    key = engine+'_'+mode
                    events = row['results'][key]['events']
                    row['streams'][key] = grade(room, data, j, events, W, path/(key+'.wav'),
                                                4*RATE if mode.startswith('late_') else 0)
                for mode in ('full', 'combined'):
                    key = engine+'_'+mode
                    events = row['results'][key]['events']
                    row['streams'][key+'_focus'] = focus(fn, room, events, W, path/(key+'_focus.wav'))
            for mode in ('spatial', 'combined'):
                key = 'raw_'+mode
                events = row['results'][key]['events']
                row['streams'][key+'_focus'] = focus(fn, room, events, W, path/(key+'_focus.wav'), True)
            print(i, room.name, row['voice'], flush=True)
    credit(rows)
    report['files']['focus.c'] = compare.digest((compare.HERE/'focus.c').read_bytes())
    report['rows'] = rows
    report['files'][Path(__file__).name] = compare.digest(Path(__file__).read_bytes())
    (out/'isolation.json').write_text(json.dumps(report, indent=2, allow_nan=False)+'\n')
    summarize(rows)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--arrayd', required=True, type=Path)
    cli.add_argument('--build', default=Path('build'), type=Path)
    cli.add_argument('--results', default=Path('build/wakes.json'), type=Path)
    cli.add_argument('--out', default=Path('build/isolation'), type=Path)
    run(**{k: v.resolve() for k, v in vars(cli.parse_args()).items()})

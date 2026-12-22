"""Continuous Alexa evaluation. No wake marker, direction cue or target stem in inference."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile

import numpy as np

if __package__:
    from . import compare, rooms
else:
    import compare, rooms

RATE, HOP = rooms.RATE, rooms.HOP
MODELS = {
    'melspectrogram.onnx': 'ba2b0e0f8b7b875369a2c89cb13360ff53bac436f2895cced9f479fa65eb176f',
    'embedding_model.onnx': '70d164290c1d095d1d4ee149bc5e00543250a7316b59f31d056cff7bd3075c1f',
    'alexa_v0.1.onnx': '6ff566a01d12670e8d9e3c59da32651db1575d17272a601b7f8a39283dfbae3e',
}


def wire(raw, data, engine=0, begin=0):
    """Serialize the complete noisy input, suppressing all IDs until begin."""
    out = bytearray()
    active = set()
    for r, rec in enumerate(data):
        start = r*HOP
        sources, channels = [], []
        if start >= begin:
            for slot, (sid, angle) in enumerate(rec['tracks'][engine, 1:]):
                if sid:
                    sources.append(dict(id=int(sid), azimuth_deg=round(float(angle)) % 360))
                    channels.append(rec['audio'][slot, engine])
        ids = {s['id'] for s in sources}
        for change, diff in [('removed', active-ids), ('added', ids-active)]:
            for sid in sorted(diff):
                event = dict(type='source_'+change, sample=start, id=sid)
                out.extend(json.dumps(event, separators=(',', ':')).encode()+b'\n')
        active = ids
        block = raw[start:start+HOP]
        header = dict(type='audio', sample=start, samples=HOP, raw_bytes=block.nbytes, sources=sources)
        out.extend(json.dumps(header, separators=(',', ':')).encode()+b'\n')
        out.extend(block.tobytes())
        for channel in channels:
            out.extend(channel.tobytes())
    return bytes(out)


def detect(cmd, mode, stream):
    result = subprocess.run([*cmd, '--mode', mode, '--stdin'], input=stream,
                            stdout=subprocess.PIPE, timeout=45, check=True)
    return [json.loads(line) for line in result.stdout.splitlines()]


def availability(tracks, angle, engine, onset, end):
    # Row r contains audio starting at r*256. The direction for micd used the next
    # hop. For arrayd, the first half's metadata used audio through r*256+256.
    # Count only tracks available at onset.
    observed = (np.arange(len(tracks)) + (2 if engine == 0 else 1))*HOP
    nearby = ((tracks[:, :, 0] > 0) &
              (compare.error(tracks[:, :, 1], angle) <= 20)).any(axis=1)
    before = np.flatnonzero(observed <= onset)
    if len(before) and nearby[before[-1]]:
        return 'present'
    if np.any(nearby & (observed > onset) & (observed <= end)):
        return 'during'
    return 'absent'


def score(events, onset, end, angle, lag):
    # One event per utterance. Charge mergers and frontend latency, never
    # backdate a wake to when the retrospective classifier peaked.
    valid = [e for e in events if onset <= e['sample'] <= end+RATE
             and e['emitted_sample']+lag <= end+RATE]
    hit = valid[0] if valid else None
    bearing = hit and hit['azimuth_deg']
    correct = bearing is not None and compare.error(bearing, angle) <= 20
    latency = (hit['emitted_sample']+lag-end)*1000/RATE if hit else None
    return dict(events=events, hit=bool(hit), correct=correct,
                assigned=bool(correct and hit['source_id'] is not None),
                latency_ms=latency, extra=len(events)-bool(hit))


def bounds(room, voice_file):
    word = abs(rooms.read(voice_file))
    active = np.flatnonzero(word > .01*word.max())
    if not len(active) or active[-1] >= rooms.WAKE-rooms.START:
        raise ValueError(f'invalid word duration: {voice_file}')
    stem = abs(room.target[rooms.START:rooms.WAKE, 6].astype(float))
    onset = rooms.START + int(np.flatnonzero(stem > .01*stem.max())[0])
    return onset, onset+int(active[-1]-active[0])+1


def evaluate(cmd, core, room, bag, positive, voice_file, pool):
    data, _ = compare.execute(core, room.raw, None, 0)
    jobs = {}
    for j, engine in enumerate(compare.ENGINES):
        stream = wire(room.raw, data, j)
        for mode in ('tracks', 'replay', 'full', 'combined'):
            jobs[engine, mode] = pool.submit(detect, cmd, mode, stream)
        if positive:
            delayed = wire(room.raw, data, j, begin=4*RATE)
            for mode in ('tracks', 'replay', 'full', 'combined'):
                jobs[engine, 'late_'+mode] = pool.submit(detect, cmd, mode, delayed)
    # Exact same raw-only input for both frontends. Run it once.
    raw_only = wire(room.raw, data, begin=len(room.raw))
    for mode in ('full', 'spatial', 'combined'):
        jobs['raw', mode] = pool.submit(detect, cmd, mode, raw_only)
    angle = float(room.angles[rooms.START//HOP, 0])
    onset, end = bounds(room, voice_file) if positive else (-2*RATE, -2*RATE)
    row = dict(set=bag, scene=room.name, voice=voice_file.name.split('-')[0],
               angle=angle, onset=onset if positive else None, end=end if positive else None,
               raw_sha256=compare.digest(room.raw), results={})
    if positive:
        row['availability'] = {name: availability(data['tracks'][:, j, 1:], angle, j, onset, end)
                               for j, name in enumerate(compare.ENGINES)}
    for (engine, mode), job in jobs.items():
        lag = HOP if engine == 'micd' else HOP//2 if engine == 'arrayd' else 0
        row['results'][engine+'_'+mode] = score(job.result(), onset, end, angle, lag)
    return row


def summary(rows):
    for bag in sorted({r['set'] for r in rows}):
        part = [r for r in rows if r['set'] == bag]
        print(f'{bag}, n={len(part)}. Hits / direction / assigned / extra / median ms')
        for key in part[0]['results']:
            runs = [r['results'][key] for r in part]
            latencies = [x['latency_ms'] for x in runs if x['hit']]
            print(f'{key:23}', *(sum(x[k] for x in runs) for k in
                                    ('hit', 'correct', 'assigned', 'extra')),
                  round(float(np.median(latencies))) if latencies else '-')
        if 'availability' in part[0]:
            for engine in compare.ENGINES:
                for stage in ('present', 'during', 'absent'):
                    group = [r for r in part if r['availability'][engine] == stage]
                    print(engine, stage, len(group), 'tracks / replay / full / combined',
                          *(sum(r['results'][engine+'_'+mode]['hit'] for r in group)
                            for mode in ('tracks', 'replay', 'full', 'combined')))


def run(arrayd, build, runtime, out):
    for name, sha in MODELS.items():
        if compare.digest((build/'oww'/name).read_bytes()) != sha:
            raise ValueError(f'unexpected model: {name}')
    cmd = [build/'wake-replay', '--models', build/'oww', '--runtime', runtime]
    rows = []
    with tempfile.TemporaryDirectory() as scratch, ThreadPoolExecutor(max_workers=4) as pool:
        tmp = Path(scratch)
        core, sim, files = compare.build(arrayd, tmp)
        for name in [runtime, build/'wake-replay', Path(__file__), *sorted((compare.HERE.parent/'wake').glob('*.[ch]'))]:
            files[name.name] = compare.digest(name.read_bytes())
        for bag, word in [('alexa', 'Alexa.'), ('hello', 'Hello.')]:
            directory = build/(bag+'-voices')
            if not directory.is_dir():
                rooms.synthesise(directory, keyword=word)
            for path in directory.glob('*.wav'):
                files[bag+'/'+path.name] = compare.digest(path.read_bytes())
            with tempfile.TemporaryDirectory(dir=tmp) as scenes:
                for room in rooms.generate(sim, directory, Path(scenes)):
                    voice = rooms.VOICES[room.index][0]
                    row = evaluate(cmd, core, room, bag, bag == 'alexa',
                                   directory/f'{voice}-wake.wav', pool)
                    rows.append(row)
                    print(len(rows), bag, room.name, voice, flush=True)
    out.write_text(json.dumps(dict(files=files, models=MODELS, rows=rows),
                              indent=2, allow_nan=False)+'\n')
    summary(rows)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--arrayd', required=True, type=Path)
    cli.add_argument('--build', default=Path('build'), type=Path)
    cli.add_argument('--runtime', type=Path, default=Path('build/ort/lib/libonnxruntime.dylib'))
    cli.add_argument('--out', type=Path, default=Path('build/wakes.json'))
    run(**{k: v.resolve() for k, v in vars(cli.parse_args()).items()})

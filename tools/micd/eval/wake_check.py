"""Run the same listener on the first 12 seconds of each arrayd Alexa scene."""
from concurrent.futures import ThreadPoolExecutor
import argparse
import importlib.util
import json
from pathlib import Path
import tempfile

import numpy as np

from wakes import HOP, RATE, MODELS, compare, detect, rooms, score, wire
from isolation import build_focus, credit, focus, grade, summarize


def check(arrayd, generator, cache, seed, out, runtime):
    build = compare.HERE.parent/'build'
    cmd = [build/'wake-replay', '--models', build/'oww', '--runtime', runtime]
    for name, sha in MODELS.items():
        if compare.digest((build/'oww'/name).read_bytes()) != sha:
            raise ValueError(f'unexpected model: {name}')
    spec = importlib.util.spec_from_file_location('evalset', generator)
    sim = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sim)
    if sim.WAKE != 'Alexa.':
        raise ValueError('requires the Alexa evaluation generator')
    rows = []
    with tempfile.TemporaryDirectory() as scratch, ThreadPoolExecutor(max_workers=3) as pool:
        tmp = Path(scratch)
        core, _, files = compare.build(arrayd, tmp)
        fn = build_focus(tmp)
        for file in [generator, build/'wake-replay', Path(__file__), runtime,
                     compare.HERE/'isolation.py', compare.HERE/'wakes.py', compare.HERE/'focus.c']:
            files[file.name] = compare.digest(file.read_bytes())
        for i, kind in sim.scenes():
            scene, mix, parts, _, _ = sim.make(i, kind, cache, seed=seed)
            n = 12*RATE
            raw = np.frombuffer(sim.pack(mix[:, :n]), 'u1').reshape(n, 9, 3)
            data, _ = compare.execute(core, raw, None, 0)
            jobs = {}
            for j, engine in enumerate(compare.ENGINES):
                stream = wire(raw, data, j)
                for mode in ('full', 'combined'):
                    jobs[engine+'_'+mode] = pool.submit(detect, cmd, mode, stream)
            jobs['raw_spatial'] = pool.submit(detect, cmd, 'spatial', wire(raw, data, begin=n))
            first = scene['wakes'][0]
            src = scene['sources'][first['source']]
            angles = np.asarray(src['azimuth'])[np.arange(n//HOP)*HOP//(RATE//10), None]
            stem = sim.pack(parts[first['source']][:, :n])
            target = compare.pcm(np.frombuffer(stem, 'u1').reshape(n, 9, 3))
            room = rooms.Room(kind, i, raw, target, angles)
            projected, _ = compare.execute(core, raw, target, 0)
            if not np.array_equal(projected['audio'], data['audio']):
                raise ValueError('shadow altered live audio')
            end = first['end']
            angle = float(angles[end//HOP, 0])
            tick = (end+HOP-1)//HOP
            window = slice(tick+10, min(tick+262, first['speech_end']//HOP))
            row = dict(scene=scene['name'], raw_sha256=compare.digest(raw),
                       start=src['start'], end=end, angle=angle, results={}, streams={})
            for key, job in jobs.items():
                events = job.result()
                lag = HOP if key.startswith('micd') else HOP//2 if key.startswith('arrayd') else 0
                row['results'][key] = score(events, src['start'], end, angle, lag)
                if key != 'raw_spatial':
                    j = compare.ENGINES.index(key.split('_')[0])
                    row['streams'][key] = grade(room, projected, j, events, window)
                row['streams'][key+'_focus'] = focus(fn, room, events, window)
            rows.append(row)
            print(scene['name'], flush=True)
    credit(rows)
    out.write_text(json.dumps(dict(files=files, models=MODELS, seed=seed, rows=rows),
                              indent=2, allow_nan=False)+'\n')
    for key in rows[0]['results']:
        print(key, 'hit / correct direction / extra',
              *(sum(r['results'][key][k] for r in rows) for k in ['hit', 'correct', 'extra']))
    summarize(rows)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    for arg in ('arrayd', 'generator', 'cache', 'out'):
        cli.add_argument('--'+arg, required=True, type=Path)
    cli.add_argument('--runtime', type=Path, default=Path('build/ort/lib/libonnxruntime.dylib'))
    cli.add_argument('--seed', type=int, default=1001)
    check(**vars(cli.parse_args()))

"""Optional cross-check using the other checkout's independent room generator."""
import argparse
import importlib.util
import json
from pathlib import Path
import tempfile

import numpy as np

from compare import HOP, TAPS, build, digest, execute, pcm, score


def crosscheck(arrayd, generator, cache, out):
    spec = importlib.util.spec_from_file_location('evalset', generator)
    sim = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sim)
    rows = []
    with tempfile.TemporaryDirectory() as tmp:
        core, _, files = build(arrayd, Path(tmp))
        plan = sim.scenes()
        for index, kind in plan:
            # Some layouts leave no valid position for a second source.
            # Resolve before scoring, independently of either engine's output.
            for attempt in range(10):
                seed_index = index + attempt*len(plan)
                try:
                    scene, capture, parts, _, _ = sim.make(seed_index, kind, cache)
                    break
                except RuntimeError as exc:
                    if str(exc) != 'no room for a source' or attempt == 9:
                        raise
                    print('No valid layout', seed_index, kind, flush=True)
            # Only the first wake per room. Keep all of its preceding context.
            first = scene['wakes'][0]
            tick = (first['end']+HOP-1)//HOP
            end = min(tick+262, first['speech_end']//HOP)
            w = slice(tick+10, end)
            n = (end+1)*HOP
            raw = np.frombuffer(sim.pack(capture[:, :n]), 'u1').reshape(n, 9, 3)
            target = pcm(np.frombuffer(sim.pack(parts[first['source']][:, :n]), 'u1').reshape(n, 9, 3))
            records, _ = execute(core, raw, target, tick*HOP)
            x, mix = [a[:, 6].reshape(-1, HOP)[w] for a in (target, pcm(raw))]
            row = {'scene': scene['name'], 'index': index, 'seed_index': seed_index,
                   'raw_sha256': digest(raw), 'wake': tick*HOP}
            for i, key in enumerate(TAPS):
                present = records['tracks'][w, i//2, 0, 0:1] > 0
                y, wanted = records['audio'][w, i].transpose(1, 0, 2)
                row[key] = score(x, mix, np.where(present, y, mix), np.where(present, wanted, x))
            rows.append(row)
            print(scene['name'], [round(row[t]['snr_gain'], 2) for t in TAPS], flush=True)
    files['evalset.py'] = digest(generator.read_bytes())
    out.write_text(json.dumps({'files': files, 'rows': rows}, allow_nan=False, indent=2)+'\n')


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    for arg in ['arrayd', 'generator', 'cache', 'out']:
        cli.add_argument('--'+arg, type=Path, required=True)
    crosscheck(**vars(cli.parse_args()))

"""Repeat the fixed Alexa comparison. Run 'make evaluate' from tools/micd."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import csv
import hashlib
import importlib.util
import json
from pathlib import Path
import statistics
import subprocess
import tempfile
import zipfile

from . import compare, isolation, wakes

HERE = Path(__file__).resolve().parent
PREVIOUS = HERE/'audio-replay.csv'
BUILD = HERE.parent/'build'
FIXTURES = '5a76b9bf4476f9672729794c0c8ed197a892fd34d510377d6635974a13f4e9ef'
MODES = ('combined', 'spatial', 'hybrid')
SYSTEMS = {'stock': 'LibreEcho', 'array': 'Claude', 'base': 'Previous',
           'combined': 'Full', 'spatial': 'Discovery', 'hybrid': 'Hybrid', 'filter': 'Extra filter'}


def index(rows):
    result = {}
    for row in rows:
        key = row['clip']
        if key in result:
            raise ValueError(f'duplicate clip {key}')
        result[key] = row
    return result


def verify(reference, candidate):
    if reference.keys() != candidate.keys():
        raise ValueError('clip sets differ from stock')
    for key, row in reference.items():
        for field in ('raw_sha256', 'wake_expected'):
            if row[field] != candidate[key][field]:
                raise ValueError(f'{key}: {field} differs from stock')


def reference():
    with (HERE/'stock.csv').open() as f:
        stock = index(csv.DictReader(f))
    with PREVIOUS.open() as f:
        previous = index(csv.DictReader(f))
    if len(stock) != 232 or sum(int(r['wake_expected']) for r in stock.values()) != 128:
        raise ValueError('incomplete stock baseline')
    verify(stock, previous)
    for key, row in previous.items():
        for name, value in stock[key].items():
            if name not in row:
                row['stock_'+name] = value
    return previous


def fixtures(tmp):
    # Use the exact cached simulator from the original paired comparison.
    # It writes disposable rooms next to the module during generation.
    with zipfile.ZipFile(BUILD/'paired-voice/replay.zip') as archive:
        source = archive.read('fixtures.py')
    if hashlib.sha256(source).hexdigest() != FIXTURES or not __debug__:
        raise ValueError('need the pinned replay package with Python assertions enabled')
    path = tmp/'fixtures.py'
    path.write_bytes(source)
    spec = importlib.util.spec_from_file_location('fixtures', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    for trial, room, meta in module.jobs():
        yield trial['id'], room, meta
    for i, room, meta in module.generate_fresh(4703):
        yield f'4703-{i}', room, meta


def measure(task, runtime, focus):
    key, room, meta = task
    digest = compare.digest(room.raw)
    row = dict(clip=key, raw_sha256=digest, wake_expected=str(int(meta['start'] >= 0)))
    for mode in MODES:
        result = subprocess.run([BUILD/'wake-replay', '--models', BUILD/'oww',
                                 '--runtime', runtime, '--mode', mode, '--raw'],
                                input=room.raw.tobytes(), capture_output=True,
                                check=True, timeout=45)
        events = [json.loads(line) for line in result.stdout.splitlines()]
        work = dict(pair.split('=') for pair in result.stderr.decode().splitlines()[-1].split())
        start, end = meta['start'], meta['end']
        score = wakes.score(events, start, end, meta['angle'], 256)
        hit = next((e for e in events if start <= e['sample'] <= end+16000
                    and e['emitted_sample']+256 <= end+16000), None)
        audio = {}
        if hit:
            window = slice(meta['begin']//256, meta['stop']//256)
            audio = isolation.focus(focus, room, [hit], window)
        metrics = dict(wake=int(score['hit']), aim=int(score['correct']),
                       coverage=audio.get('coverage'), extras=score['extra'],
                       delay_ms=score['latency_ms'], snr_gain_db=audio.get('snr_gain'),
                       si_sdr_gain_db=audio.get('sdr_gain'), held=int(bool(hit and hit['held'])),
                       growth_rank=hit and hit['growth_rank'], path=hit and hit['path'],
                       discovery_blocks=int(work['discovery']), extra_blocks=int(work['extra']),
                       starts=int(work['starts']))
        row.update({mode+'_'+name: value for name, value in metrics.items()})
    return row


def summarize(rows):
    baseline = sum(int(r['stock_wake']) for r in rows)
    print('System        Heard/128   vs stock   Aimed   Routed   Extras   Controls/104   Delay (ms)')
    for name, label in SYSTEMS.items():
        def get(r, field):
            return r[name+'_'+field]
        hits = [r for r in rows if int(get(r, 'wake'))]
        extra = sum(int(get(r, 'extras')) for r in rows)
        controls = sum(int(get(r, 'extras')) > 0 for r in rows if not int(r['wake_expected']))
        aimed = routed = '—'
        if name != 'stock':
            aims = [r for r in hits if int(get(r, 'aim'))]
            aimed = len(aims)
            routed = sum(float(get(r, 'coverage')) >= .8 for r in aims)
        delay = round(statistics.median(float(get(r, 'delay_ms')) for r in hits)) if hits else '—'
        print(f'{label:12} {len(hits):10} {len(hits)-baseline:+10} {aimed:>7} {routed:>8} '
              f'{extra:8} {controls:14} {delay:>12}')
    for name in MODES:
        paired = [r for r in rows if int(r['stock_wake']) and int(r[name+'_wake'])]
        if paired:
            def gain(path):
                return statistics.median(float(r[path+'_snr_gain_db']) for r in paired)
            print(f'{SYSTEMS[name]} vs stock on {len(paired)} common wakes, median SNR gain '
                  f'{gain(name):+.2f} vs {gain("stock"):+.2f} dB')
    for name in MODES:
        discovery = sum(int(r[name+'_discovery_blocks']) for r in rows)
        extra = sum(int(r[name+'_extra_blocks']) for r in rows)
        seconds = sum(float(r['seconds']) for r in rows)
        print(f'{SYSTEMS[name]} scored {(discovery+extra)/seconds:.2f} Alexa blocks/s '
              f'({discovery} discovery, {extra} additional)')
    common = [r for r in rows if all(int(r[m+'_wake']) for m in ('stock', *MODES))]
    if common:
        print(f'Median SNR gain on the same {len(common)} wakes across all four listeners')
        for name in ('stock', *MODES):
            gain = statistics.median(float(r[name+'_snr_gain_db']) for r in common)
            print(f'{SYSTEMS[name]:12} {gain:+.2f} dB')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--runtime', type=Path, default=BUILD/'ort/lib/libonnxruntime.dylib')
    parser.add_argument('--report', type=Path, help='re-score saved rows without replay')
    args = parser.parse_args()
    previous = reference()
    if args.report:
        with args.report.open() as f:
            current = index(csv.DictReader(f))
    else:
        with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(4) as pool:
            tmp = Path(work)
            focus = isolation.build_focus(tmp)
            current = index(pool.map(lambda task: measure(task, args.runtime, focus),
                                     fixtures(tmp), buffersize=5))
    verify(previous, current)
    # Never take baseline values from a candidate result file.
    rows = [{**current[k], **old} for k, old in previous.items()]
    summarize(rows)
    if not args.report:
        with (BUILD/'comparison.csv').open('w', newline='') as f:
            writer = csv.DictWriter(f, fieldnames=rows[0], lineterminator='\n')
            writer.writeheader()
            writer.writerows(rows)


if __name__ == '__main__':
    main()

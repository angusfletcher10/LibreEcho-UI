"""Generate an offline listening page and a compact text report from one run."""
from pathlib import Path
import argparse
import base64
import json
import statistics


def avg(rows, key, field):
    return statistics.mean(r[key][field] for r in rows)


def report(directory):
    data = json.loads((directory / 'results.json').read_text())
    rows = data['rows']
    template = Path(__file__).with_name('listen.html').read_text()
    player = template.replace('__ROWS__', json.dumps(rows).replace('<', r'\u003c'))
    clips = [{p.stem: base64.b64encode(p.read_bytes()).decode('ascii')
              for p in (directory / f'{i:02d}').glob('*.wav')} for i in range(len(rows))]
    if any(len(group) != 8 for group in clips):
        raise ValueError('each scene needs eight listening clips')
    player = player.replace('__CLIPS__', json.dumps(clips))
    (directory / 'index.html').write_text(player)
    taps = ['filtered', 'linear', 'null', 'mvdr']
    engines = ['micd', 'arrayd']
    both = [r for r in rows if all(r[e]['woke'] for e in engines)]
    text = [
        '# Paired speech evaluation',
        '',
        f"{len(rows)} simulated recordings with four synthesised voices on {data['platform']}. "
        'See [the protocol](README.md) for scoring, engine revisions and limits.',
        '',
        '## Wake-directed audio',
        '',
        'Mean target-to-noise gain in dB over the centre microphone. Higher is better. '
        'Each row contains four paired scenes. Claude defaults to Null.',
        '',
        '| Room | Codex filtered | Codex linear | Claude Null | Claude MVDR |',
        '| --- | ---: | ---: | ---: | ---: |',
    ]

    def line(title, numbers, unit=''):
        text.append(f'| {title} | ' + ' | '.join(f'{x:.2f}{unit}' for x in numbers) + ' |')

    for group in dict.fromkeys(r['scene'] for r in rows):
        part = [r for r in rows if r['scene'] == group]
        line(group, [avg(part, t, 'snr_gain') for t in taps])
    line('**All scenes**', [avg(rows, t, 'snr_gain') for t in taps])
    text.extend([
        '', '### Checks on the same recordings', '',
        '| Metric | Codex filtered | Codex linear | Claude Null | Claude MVDR |',
        '| --- | ---: | ---: | ---: | ---: |',
    ])
    line('Median SNR gain', [statistics.median(r[t]['snr_gain'] for r in rows) for t in taps])
    for name, metric in [('Mean SI-SDR gain', 'sdr_gain'), ('Mean wanted level change', 'target_level'),
                         ('Mean noise level change', 'noise_level')]:
        line(name, [avg(rows, t, metric) for t in taps])
    if both:
        line(f'SNR gain when both selected correctly ({len(both)} cases)',
             [avg(both, t, 'snr_gain') for t in taps])
    line('SNR gain at audible word end', [avg(rows, 'word_end', t) for t in taps])
    line('SNR gain with 304 ms delivery delay', [avg(rows, 'late', t) for t in taps])
    for k, label in [('null', 'Null'), ('mvdr', 'MVDR')]:
        count = sum(r[k]['snr_gain'] > r['filtered']['snr_gain'] for r in rows)
        text.extend(['', f'Claude {label} beats Codex filtered on SNR gain in {count} of {len(rows)} scenes.'])
    text.extend([
        '', '## Direction tracking and source streams', '',
        'The first two rows use the wake timestamp. The remaining rows use no wake cue. '
        'For source audio only, the evaluator selects a matching direction using ground truth. '
        'This isolates track availability and audio quality from wake selection.',
        '', '| Metric | Codex | Claude |', '| --- | ---: | ---: |',
        '| Initial direction correct | ' + ' | '.join(str(sum(r[e]['woke'] for r in rows))
                                                       for e in engines) + ' |',
    ])
    for label, metric in [('Wake direction correct over time', 'correct_pct'),
                          ('Wanted source available', 'source_pct'),
                          ('All-source direction recall', 'recall'),
                          ('All-source direction precision', 'precision')]:
        line(label, [avg(rows, e, metric) for e in engines], '%')
    line('Source SNR gain', [avg(rows, e, 'source_snr_gain') for e in engines], ' dB')
    line('Source SI-SDR gain', [avg(rows, e, 'source_sdr_gain') for e in engines], ' dB')
    line('Median CPU ms per second of input',
         [statistics.median(r['cpu'][e] for r in rows) for e in engines])
    text.extend([
        '', '## Individual cases', '',
        'SNR gains in dB. The final two columns are from the no-wake pass.',
        '', '| Room | Voice | Codex filtered | Claude Null | Claude MVDR | Codex source | Claude source |',
        '| --- | --- | ---: | ---: | ---: | ---: | ---: |',
    ])
    for r in rows:
        line(r['scene']+' | '+r['voice'], [r[t]['snr_gain'] for t in ['filtered', 'null', 'mvdr']]
             + [r[e]['source_snr_gain'] for e in engines])
    extra = directory / 'holdout.json'
    if extra.is_file():
        check = json.loads(extra.read_text())
        if any(check['files'].get(k) != v for k, v in data['files'].items()):
            raise ValueError('secondary run used different code')
        other = check['rows']
        text.extend([
            '', '## Independent room generator', '',
            f"First wake in each of {len(other)} additional scenes generated by Claude's "
            'evalset.py. Scored using the supplied word end. These scenes are separate '
            'from the listening set above.', '',
            '| Metric | Codex filtered | Codex linear | Claude Null | Claude MVDR |',
            '| --- | ---: | ---: | ---: | ---: |',
        ])
        line('Mean SNR gain', [avg(other, t, 'snr_gain') for t in taps])
        line('Median SNR gain', [statistics.median(r[t]['snr_gain'] for r in other) for t in taps])
        line('Mean SI-SDR gain', [avg(other, t, 'sdr_gain') for t in taps])
        for k, label in [('null', 'Null'), ('mvdr', 'MVDR')]:
            count = sum(r[k]['snr_gain'] > r['filtered']['snr_gain'] for r in other)
            text.extend(['', f'Claude {label} beats Codex filtered on SNR gain in {count} of {len(other)} scenes.'])
    text.extend(['', 'These are host results. The array geometry, audio quality and processing '
                 'cost still need verification on the Echo Dot.'])
    (directory / 'RESULTS.md').write_text('\n'.join(text)+'\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    report(parser.parse_args().directory)

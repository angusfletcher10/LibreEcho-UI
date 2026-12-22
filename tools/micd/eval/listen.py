"""Build a local A/B player beside the paired WAV files. No server needed."""
import argparse
import json
from pathlib import Path

import numpy as np

import rooms


def build(directory):
    rows = json.loads((directory/'isolation.json').read_text())['rows']
    for i, row in enumerate(rows):
        row['waves'] = {}
        for name in ['center', 'reference', *row['streams']]:
            pcm = rooms.read(directory/f'{i:02d}'/(name+'.wav'))
            row['waves'][name] = [int(max(abs(part))) for part in np.array_split(pcm, 320)]
    source = Path(__file__).with_name('alexa.html').read_text()
    (directory/'index.html').write_text(source.replace('/*ROWS*/[]', json.dumps(rows).replace('<', r'\u003c')))


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('directory', type=Path)
    build(cli.parse_args().directory)

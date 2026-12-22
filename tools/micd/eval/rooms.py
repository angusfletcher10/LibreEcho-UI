"""Four independent voice/angle combinations per condition. No device access."""
from dataclasses import dataclass
from pathlib import Path
import subprocess
import wave

import numpy as np

RATE, HOP = 16000, 256
N = 600*HOP
WAKE = 250*HOP
START = 200*HOP
WINDOW = slice(260, 512)
VOICES = [
    ('Samantha', 168, 'Turn off the lights in the kitchen and tell me what time the last train gets in tonight.'),
    ('Daniel', 155, 'Set the temperature in the living room to twenty one degrees and start a fifteen minute timer.'),
    ('Karen', 177, 'Can you turn down the music and check if the front door is still open for me please?'),
    ('Moira', 162, 'Set an alarm for tomorrow at seven thirty and remind me to call the dentist after breakfast.'),
]
NEWS = ('Coming up on the programme tonight, the latest stories from around the world. '
        'A cold front is moving in from the north and will bring heavy rain across the coast '
        'for most of tomorrow morning. We will have the full forecast shortly.')
CONDITIONS = [
    # name, RT60 seconds, TV offset in degrees, TV level, another speaker
    ('Dry', 0, 145, -30, False),
    ('Living room', .30, 145, -30, False),
    ('Loud TV', .30, 145, -24, False),
    ('Close angles', .30, 30, -30, False),
    ('Three voices', .35, 130, -30, True),
    ('Long reverb', .55, 145, -30, False),
    ('Moving', None, 160, -30, True),
    ('Crossing', None, 90, -30, False),
]


@dataclass
class Room:
    name: str
    index: int
    raw: np.ndarray
    target: np.ndarray
    angles: np.ndarray  # rows are 16 ms apart, column 0 is the wanted speaker


def read(path):
    with wave.open(str(path), 'rb') as wav:
        if wav.getparams()[:3] != (1, 2, RATE):
            raise ValueError(f'Expected mono 16 kHz PCM16 in {path}')
        return np.frombuffer(wav.readframes(wav.getnframes()), '<i2').astype(float)


def write(path, samples):
    with wave.open(str(path), 'wb') as wav:
        wav.setparams((1, 2, RATE, 0, 'NONE', 'not compressed'))
        wav.writeframes(np.clip(np.rint(samples), -32768, 32767).astype('<i2').tobytes())


def synthesise(directory, keyword='Computer.'):
    directory.mkdir(mode=0o700)
    for voice, speed, text in VOICES:
        for label, phrase in [('wake', keyword), ('text', text), ('tv', NEWS)]:
            subprocess.run(['say', '-v', voice, '-r', str(speed),
                            '-o', directory / f'{voice}-{label}.wav',
                            '--data-format=LEI16@16000', phrase], check=True, timeout=20)


def voices(directory, tmp):
    if not directory.is_dir():
        synthesise(directory)
    result = []
    for voice, _, _ in VOICES:
        wake, text, tv = [read(directory / f'{voice}-{role}.wav')
                          for role in ('wake', 'text', 'tv')]
        if not all(np.any(x) for x in (wake, text, tv)) or len(tv) < N:
            raise ValueError(f'Missing audio from {voice}')
        phrase = np.zeros(N-START)
        phrase[:min(len(wake), WAKE-START)] = wake[:WAKE-START]
        at = WAKE-START+5*HOP
        phrase[at:at+len(text)] = text[:len(phrase)-at]
        name = tmp / f'{voice}.wav'
        write(name, phrase)
        result.append((name, directory / f'{voice}-tv.wav'))
    if len({read(tv).tobytes() for _, tv in result}) != 4:
        raise ValueError('Need four distinct synthetic voices')
    return result


def moving(signal, angle):
    """Cubic fractional delays, 36 mm ring. No engine's steering code is used."""
    x = np.arange(len(signal))
    out = np.empty((len(signal), 7))
    for mic in range(6):
        shift = RATE*.036/343*np.cos(np.deg2rad(angle-150-60*mic))
        pos = np.clip(x+shift, 1, len(signal)-3)
        i = pos.astype(int)
        t = pos-i
        out[:, mic] = (-signal[i-1]*t*(t-1)*(t-2)/6 +
                       signal[i]*(t+1)*(t-1)*(t-2)/2 -
                       signal[i+1]*(t+1)*t*(t-2)/2 + signal[i+2]*(t+1)*t*(t-1)/6)
    out[:, 6] = signal
    return out


def moving_room(name, paths, origin, sign, seed):
    rng = np.random.default_rng(seed)
    progress = np.clip((np.arange(N)/RATE-4.16)/4, 0, 1)
    angles = [origin+sign*90*progress]
    if name == 'Moving':
        angles.extend([origin+sign*(160+12*np.sin(progress*5)), origin-sign*(95+15*progress)])
    else:
        angles.append(origin+sign*90*(1-progress))
    mixture = rng.normal(0, 8, (N, 7))
    for j, angle in enumerate(angles):
        signal = read(paths[j])[:N]
        signal *= 1036 / np.sqrt(np.mean(signal**2))
        if j == 0:
            signal = np.pad(signal, (START, 0))
        image = moving(signal, angle)
        # One specular reflection on each of two walls.
        for delay, gain, wall in [(115, .30, 60), (257, .19, 215)]:
            image[delay:] += gain*moving(signal[:-delay], wall-angle[:-delay])
        if j == 0:
            target = image
        mixture += image
    if abs(mixture).max() >= 32767:
        raise ValueError('clipped moving mixture')
    raw = np.zeros((N, 9, 3), np.uint8)
    raw[:, :7, 1:] = np.rint(mixture).astype('<i2').view('u1').reshape(N, 7, 2)
    return raw, np.rint(target).astype('<i2'), np.column_stack(angles)[::HOP] % 360


def generate(sim, directory, tmp):
    clips = voices(directory, tmp)
    for ci, (name, rt60, offset, level, third) in enumerate(CONDITIONS):
        for i, (target, _) in enumerate(clips):
            seed = 3100 + i
            origin = (315, 38, 142, 247)[i]
            sign = (1, -1, 1, -1)[i]
            paths = [target, clips[(i+1) % 4][1], clips[(i+2) % 4][1]]
            if rt60 is None:
                yield Room(name, i, *moving_room(name, paths, origin, sign, seed))
                continue
            angles = [origin, (origin+sign*offset) % 360]
            if third:
                angles.append((origin-sign*112) % 360)
            bundle = tmp / f'room-{ci}-{i}'
            args = [sim, '--out', bundle, '--rt60', str(rt60), '--seconds', str(N/RATE),
                    '--seed', str(seed)]
            for j, angle in enumerate(angles):
                role = 'noise' if j else 'target'
                start = 0 if j else START/RATE
                db = level if j == 1 else -30
                args += ['--source', f'role={role},az={angle},start={start},level={db},wav={paths[j]}']
            subprocess.run(args, check=True, timeout=30, stdout=subprocess.DEVNULL)
            raw = np.fromfile(bundle/'raw.pcm', 'u1').reshape(N, 9, 3)
            stem = np.fromfile(bundle/'stem_target.s16', '<i2').reshape(N, 7)
            yield Room(name, i, raw, stem, np.tile(angles, (N//HOP, 1)))

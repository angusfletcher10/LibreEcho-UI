"""Generate a deterministic 9-lane test recording. No microphone access."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import wave

import numpy as np

RATE = 16_000
ANGLES = [150, 210, 270, 330, 30, 90, 0]


def load(path):
    with wave.open(str(path), 'rb') as w:
        if (w.getframerate(), w.getsampwidth(), w.getnchannels()) != (RATE, 2, 1):
            raise ValueError('expected mono 16 kHz PCM16')
        return np.frombuffer(w.readframes(w.getnframes()), '<i2') / 32768.0


def write_wav(path, signal):
    with wave.open(str(path), 'wb') as w:
        w.setparams((1, 2, RATE, 0, 'NONE', 'not compressed'))
        w.writeframes(np.rint(np.clip(signal, -1, .99996) * 32768).astype('<i2').tobytes())


def project(sources, noise=0, seed=22):
    """Independent fractional delays for a 36 mm array. Zero beyond the clip."""
    n = len(sources[0][0])
    x = np.arange(n)
    data = np.zeros((n, 9))
    for signal, bearing in sources:
        for i, angle in enumerate(ANGLES):
            shift = RATE * (0.036 if i < 6 else 0) / 343 * np.cos(np.radians(bearing - angle))
            data[:, i] += np.interp(x + shift, x, signal, left=0, right=0)
    data[:, :7] += np.random.default_rng(seed).normal(0, noise, (n, 7))
    return data


def pack(data):
    pcm = np.rint(np.clip(data, -1, .99996)*32768).astype('<i2')
    raw = np.zeros((*pcm.shape, 3), np.uint8)
    raw[:, :, 1:] = pcm.view(np.uint8).reshape(*pcm.shape, 2)
    return raw.tobytes()


def tone(duration, pitch, speed):
    t = np.arange(int(RATE * duration)) / RATE
    phase = 2 * np.pi * (pitch*t + 1.5*np.sin(2*np.pi*t*speed))
    return sum(np.sin(k*phase + k*k) / k**.35 for k in range(2, 21)) * (
        .2 + np.sin(2*np.pi*speed*t)**2)


def generate(out, voices=None):
    out.mkdir(mode=0o700, exist_ok=False)
    time = np.arange(10 * RATE) / RATE
    target, tv, visitor = np.zeros((3, len(time)))

    def add(channel, name, start, amplitude, fallback):
        a = load(voices / (name + '.wav')) if voices else tone(*fallback)
        if not a.size or not np.any(a):
            raise ValueError(f'{name} must contain audible samples')
        a = amplitude * a / np.max(np.abs(a))
        at = round(start*RATE)
        channel[at:at+len(a)] += a[:len(channel)-at]
        return a

    keyword = add(target, 'wake', 1.32, .40, (.71, 178, 2.3))
    add(target, 'target', 2.24, .35, (5.6, 155, 2.1))
    add(tv, 'tv', .04, .48, (9.6, 109, 1.25))
    add(visitor, 'other', 3.30, .26, (4.8, 230, 1.6))
    # Repeatable scene: one crossing of north and two competing bearings.
    sources = [(target, (316 + 68*np.clip((time-2.15)/5, 0, 1)) % 360),
               (tv, 103 + 26*np.sin(time*.43)),
               (visitor, 240 - 40*np.clip((time-3.3)/4, 0, 1))]
    (out / 'scene.raw').write_bytes(pack(project(sources, noise=.00025)))
    write_wav(out / 'word.wav', keyword)
    (out / 'truth.json').write_text(json.dumps({
        'sample_step': 256, 'degrees': [d[::256].round(1).tolist() for _, d in sources]}))
    return sources


def speech(directory):
    """Optional macOS speech synthesis, written directly to files."""
    phrases = [
        ('wake', 'Samantha', 155, 'Alexa.'),
        ('target', 'Samantha', 175,
         'Can you turn on the lights in the kitchen? And set a timer for fifteen minutes. Thank you.'),
        ('tv', 'Daniel', 165,
         'Good evening. Tomorrow we expect rain across the coast, with clear skies inland. '
         'The forecast for the weekend is warm and sunny with a light breeze.'),
        ('other', 'Karen', 158,
         'Has anyone seen my glasses? I thought I put them on the table this morning.'),
    ]
    for name, voice, speed, phrase in phrases:
        source = directory / (name + '.aiff')
        subprocess.run(['say', '-v', voice, '-r', str(speed), '-o', source, phrase],
                       check=True, timeout=15)
        subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-i', source, '-ac', '1',
                        '-ar', str(RATE), '-c:a', 'pcm_s16le', directory / (name + '.wav')],
                       check=True, timeout=15)


def compare(out, sources, binary):
    report = out / 'replay'
    subprocess.run([binary, 'replay', '--raw', out / 'scene.raw', '--keyword',
                    out / 'word.wav', '--out', report], check=True, timeout=30)
    overlap = slice(round(3.30*RATE), round(7.20*RATE))
    x = sources[0][0][overlap]
    print('Simulated target SI-SDR over 3.30–7.20 seconds')
    for name in ('mix', 'delay-sum', 'beam', 'target'):
        y = load(report / (name + '.wav'))[overlap]
        if not np.any(x) or not np.any(y):
            print(f'{name:>10}    no signal')
            continue
        ref = x * (x @ y) / (x @ x)
        score = 10*np.log10(np.sum(ref**2) / np.sum((ref-y)**2))
        print(f'{name:>10}    {score:6.2f} dB')


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('output', type=Path)
    group = cli.add_mutually_exclusive_group()
    group.add_argument('--voices', type=Path, help='directory of wake/target/tv/other.wav')
    group.add_argument('--speech', action='store_true', help='use macOS say and ffmpeg')
    cli.add_argument('--micd', type=Path, help='also run replay and measure separation')
    args = cli.parse_args()
    if args.speech:
        with tempfile.TemporaryDirectory() as tmp:
            speech(Path(tmp))
            signals = generate(args.output, Path(tmp))
    else:
        signals = generate(args.output, args.voices)
    if args.micd:
        compare(args.output, signals, args.micd)

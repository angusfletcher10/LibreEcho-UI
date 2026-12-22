"""Deterministic synthetic live input for checking the monitor without a Dot."""
from math import pi, sin
import struct
import time
from feed import HOP, packet


def generate(cancelled):
    start = time.monotonic()
    index = 0
    while not cancelled():
        t = index*HOP/16000
        time.sleep(max(0, start+t-time.monotonic()))
        signals = []
        sources = []
        for i, angle in enumerate([48+16*sin(t*.43), 262+25*sin(t*.3), 155+12*sin(t*.91)]):
            if i == 2 and t % 18 >= 12:
                continue
            source_id = i+1 if i < 2 else 3+int(t/18)
            sources.append(dict(id=source_id, angle=round(angle),
                                snr=round(9+6*sin(t*1.3+i*3), 1), held=i == 0 and 5 <= t % 15 < 10))
            freq = [220, 330, 440][i]
            signal = []
            for j in range(HOP):
                x = t+j/16000
                amplitude = .1+.9*(.5+.5*sin(5*x+i*6.9))**2
                signal.append(round(1900*amplitude*sin(2*pi*freq*x)))
            signals.append(signal)
        mixed = list(map(sum, zip(*signals)))
        discovery = signals[0]
        sample = index*HOP
        wake = [[sample, 1, sources[0]['angle'], False]] if 5 <= t % 15 < 5+.016 else []
        meta = dict(sample=sample, sources=sources, bearing=sources[0]['angle'],
                    wakes=wake, raw=True, agent=True)
        rows = [mixed, discovery, *signals, discovery if sources[0]['held'] else mixed,
                *[mixed for _ in range(7)]]
        yield packet(meta, [struct.pack('<256h', *values) for values in rows])
        index += 1

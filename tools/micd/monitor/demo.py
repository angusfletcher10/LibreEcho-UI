"""Deterministic synthetic live input for checking the monitor without a Dot."""
from math import pi, sin
import struct
import time
from feed import HOP, packet


def simulated_trace(sample, sources):
    """Illustrate a near miss followed by a confirmed Discovery wake."""
    angle = sources[0]['angle']
    block = 5*HOP
    peak = (sample//240000*240000 + 80000)//block*block
    k = (sample-peak)//block

    def window(scores, source_id):
        values = [scores.get(i, .01) for i in range(k-2, k+1)]
        return dict(id=source_id, score=values[-1], peak=max(values),
                    speech=int(max(values) > .1), support=sum(v >= .2 for v in values))

    discovery = window({-29: .34, -28: .42, -2: .12, -1: .42, 0: .93, 1: .75, 2: .33}, 0)
    source = window({-29: .68, -2: .24, -1: .31, 0: .76, 1: .38}, 1) if -35 <= k <= 6 else None
    hit = dict(sample=peak, emitted_sample=sample+HOP, path='spatial', source_id=1,
               azimuth_deg=angle, confidence=.93) if k == 2 else None
    # Illustrate how Priority can cover another direction in parallel.
    age = min(375, sample//block)
    candidates = []
    for s in sources:
        gap = abs((s['angle']-angle+180) % 360-180)
        duration = age if s['id'] < 3 else sample % (18*16000)//block
        candidates.append(dict(id=s['id'], gap=gap, active=1,
                               penalty=1-1/(1+9*duration/375),
                               score=discovery['score'] if s['id'] == 1 else .01))
    other = sources[1+sample//block % (len(sources)-1)]['id']
    trial = dict(source=window({}, other), candidates=candidates,
                 calls=len(sources)-1, skipped=0, hold=0, hit=hit,
                 decide=peak+2*block+HOP if k in (0, 1) else 0,
                 lockout=peak+28000 if k >= 2 else 0)
    return dict(sample=sample, discovery=discovery, source=source, hit=hit, trial=trial,
                decide=peak+2*block+HOP if k in (0, 1) else 0,
                lockout=peak+28000 if k >= 2 else 0)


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
        trace = simulated_trace(sample, sources) if index and index % 5 == 0 else None
        wake = [[trace['hit']['sample'], 1, sources[0]['angle'], False, .93]] if trace and trace['hit'] else []
        meta = dict(sample=sample, sources=sources, bearing=sources[0]['angle'],
                    wakes=wake, raw=True, agent=True)
        if trace:
            meta['trace'] = trace
        rows = [mixed, discovery, *signals, discovery if sources[0]['held'] else mixed,
                *[mixed for _ in range(7)]]
        yield packet(meta, [struct.pack('<256h', *values) for values in rows])
        index += 1

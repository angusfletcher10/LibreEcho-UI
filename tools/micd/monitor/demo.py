"""Deterministic synthetic live input for checking the monitor without a Dot."""
from math import pi, sin
import struct
import time
from feed import HOP, packet


# Scripted telemetry for the demo. No scores are derived from audio.
# Each tuple gives the score, peak, speech flag and support count.
EXAMPLE = {
    -29: (.34, .34, 1, 1), -28: (.42, .42, 1, 2),
    -27: (.01, .42, 1, 2), -26: (.01, .42, 1, 1),
    -2: (.12, .12, 1, 0), -1: (.42, .42, 1, 1),
    0: (.93, .93, 1, 2), 1: (.75, .93, 1, 3), 2: (.33, .93, 1, 3),
    3: (.01, .75, 1, 2), 4: (.01, .33, 1, 1),
}


def simulated_trace(sample, sources):
    """Illustrate a near miss followed by a confirmed Discovery wake."""
    angle = sources[0]['angle']
    block = 5*HOP
    peak = (sample//240000*240000 + 80000)//block*block
    k = (sample-peak)//block
    score, high, speech, support = EXAMPLE.get(k, (.01, .01, 0, 0))
    discovery = dict(id=0, score=score, peak=high, speech=speech, support=support)
    hit = dict(sample=peak, emitted_sample=sample+HOP, path='spatial', source_id=1,
               azimuth_deg=angle, confidence=.93) if k == 2 else None
    candidates = [dict(id=s['id'], gap=abs((s['angle']-angle+180) % 360-180),
                       active=1, penalty=penalty, status=status)
                  for s, (status, penalty) in zip(sources, [('covered', .6), ('selected', .2),
                                                            ('selected', .8)])]
    first = dict(id=2, score=.01, peak=.01, speech=0, support=0, hold=0, calls=1, skipped=0)
    second = None
    if len(sources) > 2:
        second = dict(id=sources[2]['id'], score=.01, peak=.01, speech=0, support=0, hold=0, calls=1, skipped=0)
        if k in (-14, -13, -12):
            second.update(score=.31 if k == -14 else .01, peak=.31, speech=1,
                          support=1, hold=-12-k)
    return dict(sample=sample, policy='priority', discovery=discovery, hit=hit,
                source=first, second=second, candidates=candidates, calls=len(candidates)-1,
                skipped=0, hold=second['hold'] if second else 0, guarded=False,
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
        if 5.25 <= t % 15 < 11:
            ms = int((t % 15-5.25)*1000)
            events = [[at, who] for at, who in [(1100, 'U'), (2300, 'A'), (3500, 'U'), (4400, 'A')]
                      if at <= ms]
            meta.update(call=1+round(sources[0]['angle']/10),
                        diagnostics=dict(state='connected' if ms>=900 else 'connecting',
                                         source_id=1, azimuth_deg=61, elapsed_ms=ms,
                                         ready_ms=900 if ms>=900 else -1, queue_ms=max(0,min(ms,900,1800-ms)),
                                         peak_ms=min(ms,900), sent_ms=max(0,min(ms,2*(ms-900))),
                                         speakers=events, changes=len(events)))
            if trace:
                trace.update(conversation=True, discovery=None, source=None, second=None, candidates=[])
        if trace:
            meta['traces'] = [trace]
        rows = [mixed, discovery, *signals, discovery if sources[0]['held'] else mixed,
                *[mixed for _ in range(7)]]
        yield packet(meta, [struct.pack('<256h', *values) for values in rows])
        index += 1

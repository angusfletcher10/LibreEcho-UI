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


# Deliberately interleave two speakers and a late full stop. Times are
# synthetic, and the two audio channels contain the existing test tones.
SCRIPT = [
    ('U', 400, 700, 1100, 'Tell me a story'),
    ('U', 700, 1100, 1500, ' about a cat'),
    ('U', 1100, 1600, 1940, ' who sails.'),
    ('A', 1900, 2300, 2300, 'Every morning,'),
    ('A', 2300, 2900, 2940, ' a ginger cat named Pip'),
    ('A', 2900, 3500, 3550, ' climbed aboard'),
    ('A', 3500, 4100, 4200, ' a little blue boat'),
    ('U', 4000, 4400, 4690, 'Wait,'),
    ('A', 4100, 4800, 5000, ' and set sail'),
    ('U', 4400, 4800, 5230, ' what was'),
    ('A', 4800, 5300, 5480, ' for the lighthouse.'),
    ('U', 4800, 5400, 5780, ' the cat’s name'),
    ('U', 5400, 5600, 6050, '?'),
    ('A', 6900, 7100, 7250, 'Pip'),
    ('A', 7100, 7400, 7690, '.'),
]


class Examples:
    """A completely separate, deterministic archive. Never open real files."""

    def __init__(self):
        from archive import entry_id, index_row
        self.rows = {}
        self.entries = []
        started = int(time.time())*1000-18000
        for i, deltas in enumerate((SCRIPT, [
                ('U', 560, 1590, 1710, 'How many timers are running?'),
                ('A', 2800, 3930, 4000, 'There are two running timers.')])):
            events = [[0, 'call.started', 60 if not i else -1],
                      [16, 'mic.center', -1] if i else [16, 'mic.follow', 60],
                      [430, 'webrtc.preparing', -1], [801, 'webrtc.connected', -1],
                      [842, 'session.started', -1], [890, 'session.resumed', -1]]
            if i:
                events.extend([[1810, 'delegation.created', 1], [2010, 'decision.started', 1],
                               [2410, 'decision.completed', 1], [2430, 'timer.read', 1],
                               [2450, 'tool.verified', 1], [2560, 'delegation.submitted', 1],
                               [2700, 'delegation.acknowledged', 1]])
            else:
                events.extend([[1900, 'mic.follow', 70], [4600, 'mic.follow', 60]])
            duration = 4800 if i else 8800
            events.extend([[duration-300, 'session.paused', -1], [duration, 'call.ended', -1]])
            summary = dict(state='ended', started_ms=started-i*400000, capture_id='54321',
                           trigger_sample=256, emitted_sample=512, source_id=0 if i else 1,
                           elapsed_ms=duration, azimuth_deg=-1 if i else 60, ready_ms=801,
                           fragments=len(deltas), events=len(events), events_dropped=0,
                           reason='standby', dropped=0, media=None)
            key = entry_id(summary)
            item = dict(id=key, summary=summary, deltas=deltas, events=events, events_dropped=0,
                        audio=i==0, audio_status='earlier' if i else 'stereo',
                        audio_frames=0 if i else duration*16, rendered_frames=0 if i else 38400)
            self.rows[key] = item
            self.entries.append(index_row(item))

    def index(self, offset):
        return dict(status='demo', total=len(self.rows), entries=self.entries[offset:], problems=0)

    def get(self, key, audio=False):
        item = self.rows.get(key)
        if not item or audio and not item['audio']:
            raise FileNotFoundError
        if not audio:
            return item
        size = 4*item['audio_frames']
        pcm = bytearray(size)
        for who, start, end, _, _ in SCRIPT:
            freq = 220 if who=='U' else 330
            for t in range(start*16, end*16):
                sample = round(640*sin(2*pi*freq*t/16000)*sin(pi*(t-start*16)/(16*(end-start))))
                struct.pack_into('<h', pcm, 4*t+(2 if who=='A' else 0), sample)
        return struct.pack('<4sI8sIHHIIHH4sI', b'RIFF', 36+size, b'WAVEfmt ', 16, 1, 2,
                           16000, 64000, 4, 16, b'data', size)+pcm


def generate(cancelled):
    start = time.monotonic()
    wall = round(time.time()*1000)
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
                    wakes=wake, raw=True, agent=True, capture_id=str(2**55+wall))
        tracks = []
        if 5.25 <= t % 15 < 14.5:
            ms = int((t % 15-5.25)*1000)
            emitted = (sample//240000*240000+84000)//HOP*HOP
            rows = [row for row in SCRIPT if row[3] <= ms]
            events = [[row[3], row[0]] for i, row in enumerate(rows)
                      if not i or rows[i-1][0]!=row[0]]
            media = dict(sent=max(0, ms//20), received=max(0, (ms-900)//20), jitter_ms=4,
                         offer_ms=40, exchange_ms=520, ice_ms=670, track_ms=850, events_ms=930,
                         prepared_ms=1180, batch_ms=1200, batch_send_ms=9, first_packet_ms=870,
                         padded_ms=0, trimmed_ms=0,
                         first_play_ms=2270 if ms>=2270 else -1, longest_gap_ms=47,
                         lost=0, late=0, reordered=2, concealed_ms=0, stalls=0,
                         fifo_empty=0, low_ms=74, fifo_ms=129, skipped_ms=0, peak_ms=40,
                         queued_ms=0, mic_peak=1900, mic_rms=830, limited=0)
            meta.update(call=1+round(sources[0]['angle']/10), demoRows=rows,
                        uplink=True, speaker=True, aec_delay=2400,
                        diagnostics=dict(state='connected' if ms>=900 else 'connecting',
                                         started_ms=wall+emitted//16, trigger_sample=emitted-2560,
                                         emitted_sample=emitted, capture_id=meta['capture_id'],
                                         fragments=len(rows), dropped=0, reason='',
                                         media=media if ms>=900 else None,
                                         source_id=1, azimuth_deg=61, elapsed_ms=ms,
                                         ready_ms=900 if ms>=900 else -1, queue_ms=ms if ms<900 else ms%20,
                                         peak_ms=min(ms,900), sent_ms=0 if ms<900 else ms//20*20,
                                         speakers=events, changes=len(events)))
            tracks = [discovery if ms<1750 or 3960<=ms<5700 else [0]*HOP,
                      signals[1] if 2490<=ms<5630 or 7570<=ms<8130 else [0]*HOP]
            if trace:
                trace.update(conversation=True, discovery=None, source=None, second=None, candidates=[])
        if trace:
            meta['traces'] = [trace]
        rows = [mixed, discovery, *signals, discovery if sources[0]['held'] else mixed,
                *[mixed for _ in range(7)], *tracks]
        yield packet(meta, [struct.pack('<256h', *values) for values in rows])
        index += 1

"""Replay the hybrid listener offline. No wake marker, direction cue or target stem in inference."""
import json
import subprocess

if __package__:
    from . import compare, rooms
else:
    import compare, rooms

RATE, HOP = rooms.RATE, rooms.HOP
MODELS = {
    'melspectrogram.onnx': 'ba2b0e0f8b7b875369a2c89cb13360ff53bac436f2895cced9f479fa65eb176f',
    'embedding_model.onnx': '70d164290c1d095d1d4ee149bc5e00543250a7316b59f31d056cff7bd3075c1f',
    'alexa_v0.1.onnx': '6ff566a01d12670e8d9e3c59da32651db1575d17272a601b7f8a39283dfbae3e',
}


def wire(raw, data):
    """Serialize a stream_sources session from raw lanes and micd's result rows."""
    out = bytearray()
    active = set()
    for r, rec in enumerate(data):
        start = r*HOP
        sources, channels = [], []
        for slot, (sid, angle) in enumerate(rec['tracks'][0, 1:]):
            if sid:
                sources.append(dict(id=int(sid), azimuth_deg=round(float(angle)) % 360))
                channels.append(rec['audio'][slot, 0])
        ids = {s['id'] for s in sources}
        for change, diff in [('removed', active-ids), ('added', ids-active)]:
            for sid in sorted(diff):
                event = dict(type='source_'+change, sample=start, id=sid)
                out.extend(json.dumps(event, separators=(',', ':')).encode()+b'\n')
        active = ids
        block = raw[start:start+HOP]
        header = dict(type='audio', sample=start, samples=HOP, raw_bytes=block.nbytes, sources=sources)
        out.extend(json.dumps(header, separators=(',', ':')).encode()+b'\n')
        out.extend(block.tobytes())
        for channel in channels:
            out.extend(channel.tobytes())
    return bytes(out)


def replay(cmd, stream, source='--stdin'):
    """Run wake-replay on a wire session, or on packed lanes with --raw.

    Returns the wake events and the model blocks scored per stream.
    """
    result = subprocess.run([*cmd, source], input=stream, capture_output=True,
                            timeout=45, check=True)
    events = [json.loads(line) for line in result.stdout.splitlines()]
    work = dict(pair.split('=') for pair in result.stderr.decode().splitlines()[-1].split())
    return events, {key: int(value) for key, value in work.items()}


def score(events, onset, end, angle, lag):
    # One event per utterance. Charge mergers and frontend latency, never
    # backdate a wake to when the retrospective classifier peaked.
    valid = [e for e in events if onset <= e['sample'] <= end+RATE
             and e['emitted_sample']+lag <= end+RATE]
    hit = valid[0] if valid else None
    bearing = hit and hit['azimuth_deg']
    correct = bearing is not None and compare.error(bearing, angle) <= 20
    latency = (hit['emitted_sample']+lag-end)*1000/RATE if hit else None
    return dict(events=events, hit=bool(hit), correct=correct,
                assigned=bool(correct and hit['source_id'] is not None),
                latency_ms=latency, extra=len(events)-bool(hit))

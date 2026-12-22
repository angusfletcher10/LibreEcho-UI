"""Grade the command audio after a wake. Truth is used only for grading."""
import ctypes as ct
import subprocess

import numpy as np

if __package__:
    from . import compare, rooms
else:
    import compare, rooms

HOP = rooms.HOP


def metrics(target, center, y, wanted, active, correct, window, audio):
    if audio:
        rooms.write(audio, y.reshape(-1))
    x, mix, y, wanted = [v[window] for v in (target, center, y, wanted)]
    before = compare.db(compare.energy(x), compare.energy(mix.astype(float)-x))
    metrics = compare.score(x, mix, y, wanted)
    return dict(metrics, snr_in=before, snr_out=before+metrics['snr_gain'],
                coverage=float(correct[window].mean()), wrong=float((active & ~correct)[window].mean()),
                fallback=float((~active[window]).mean()))


def build_focus(tmp):
    lib = tmp/'focus.so'
    subprocess.run(['c++', '-O3', '-std=c++20', '-fPIC', '-shared', compare.HERE/'focus.cpp',
                    '-I', compare.TRACK, compare.TRACK/'spatial.cpp',
                    compare.TRACK/'array.cpp', '-lm', '-o', lib], check=True, timeout=45)
    fn = ct.CDLL(str(lib)).focus
    fn.argtypes = [ct.c_void_p, ct.c_void_p, ct.c_int, ct.c_int, ct.c_int,
                   ct.c_void_p, ct.c_void_p, ct.c_void_p]
    fn.restype = ct.c_int
    return fn


def focus(fn, room, events, window, audio=None):
    # This listener uses the frozen background after a real, directed wake.
    # A missed or unlocalised wake earns exactly zero improvement.
    hops = len(room.raw)//HOP-1
    center, target = (a[:hops*HOP, 6].reshape(-1, HOP) for a in (compare.pcm(room.raw), room.target))
    y, wanted = center.copy(), target.copy()
    active = np.zeros(hops, bool)
    correct = active.copy()
    # The latest wake supersedes the previous focus. It takes effect only
    # from that packet onwards, without revising previously routed audio.
    for event in events:
        if event['azimuth_deg'] is None:
            continue
        decision = event['emitted_sample']//HOP
        angle = event['azimuth_deg']
        def run(shadow):
            out, ref = np.empty_like(y), np.empty_like(y)
            angles = np.empty(hops, np.int16)
            if fn(room.raw.ctypes.data, shadow.ctypes.data, hops, decision, angle,
                  out.ctypes.data, ref.ctypes.data, angles.ctypes.data):
                raise RuntimeError('focus failed')
            return out, ref, angles
        out, ref, angles = run(room.target)
        active[decision:] = True
        correct = active & (compare.error(angles, room.angles[:hops, 0]) <= 20)
        y[active], wanted[active] = out[active], ref[active]
    return metrics(target, center, y, wanted, active, correct, window, audio)

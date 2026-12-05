"""Shared test helpers."""
import time
import numpy as np
from scipy.signal import lfilter, welch
from rsupp import Suppressor, Params

FS = 48000
rng = np.random.default_rng(1)


def pink(n):
    w = rng.standard_normal(n)
    b = [0.049922035, -0.095993537, 0.050612699, -0.004408786]
    a = [1, -2.494956002, 2.017265875, -0.522189400]
    return lfilter(b, a, w)


def resonator(x, f0, q, gain_db):
    """Add a narrow resonance (peaking biquad)."""
    A = 10 ** (gain_db / 40)
    w0 = 2 * np.pi * f0 / FS
    al = np.sin(w0) / (2 * q)
    b = [1 + al * A, -2 * np.cos(w0), 1 - al * A]
    a = [1 + al / A, -2 * np.cos(w0), 1 - al / A]
    return lfilter(b, a, x)


def band_db(x, f0, width=1 / 12):
    f, P = welch(x, FS, nperseg=8192)
    m = (f > f0 * 2 ** (-width / 2)) & (f < f0 * 2 ** (width / 2))
    return 10 * np.log10(P[m].mean())


def run(x, p, block=128, sc=None):
    s = Suppressor(FS, 1, p)
    out = np.zeros_like(x)
    for i in range(0, len(x), block):
        out[i:i + block] = s.process(x[None, i:i + block],
                                     None if sc is None else sc[None, i:i + block])[0]
    return out, s



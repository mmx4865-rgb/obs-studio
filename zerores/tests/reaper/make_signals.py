"""Test signals for the REAPER host tests (written to argv[1])."""
import sys, os
import numpy as np
from scipy.io import wavfile
from scipy.signal import lfilter
FS = 48000
rng = np.random.default_rng(7)
out = sys.argv[1]; os.makedirs(out, exist_ok=True)

def pink(n):
    b = [0.049922035, -0.095993537, 0.050612699, -0.004408786]
    a = [1, -2.494956002, 2.017265875, -0.522189400]
    return lfilter(b, a, rng.standard_normal(n))

def resonator(x, f0, q, g):
    A = 10 ** (g / 40); w0 = 2 * np.pi * f0 / FS; al = np.sin(w0) / (2 * q)
    return lfilter([1 + al * A, -2 * np.cos(w0), 1 - al * A], [1 + al / A, -2 * np.cos(w0), 1 - al / A], x)

n = FS * 6
L = resonator(pink(n) * 0.1, 3150, 12, 14); R = resonator(pink(n) * 0.1, 3150, 12, 14)
wavfile.write(f"{out}/res.wav", FS, np.stack([L, R], 1).astype(np.float32))
imp = np.zeros((FS, 2), np.float32); imp[FS // 2] = 0.5
wavfile.write(f"{out}/impulse.wav", FS, imp)

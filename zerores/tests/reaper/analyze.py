"""Check REAPER renders: python3 analyze.py <dir> <tag> [tag...]"""
import sys
import warnings
import numpy as np
warnings.filterwarnings('ignore', message='Chunk')
from scipy.io import wavfile
from scipy.signal import welch

d = sys.argv[1]
FS = 48000

def rd(p):
    sr, x = wavfile.read(p)
    assert sr == FS
    if np.issubdtype(x.dtype, np.integer):   # REAPER default is 24-bit PCM
        return x.astype(np.float64) / float(np.iinfo(x.dtype).max + 1)
    return x.astype(np.float64)

def band(x, f0, w=1 / 12):
    f, P = welch(x[:, 0], FS, nperseg=8192)
    m = (f > f0 * 2 ** (-w / 2)) & (f < f0 * 2 ** (w / 2))
    return 10 * np.log10(P[m].mean())

res = rd(f"{d}/res.wav")
imp = rd(f"{d}/impulse.wav")
ok = True
for tag in sys.argv[2:]:
    def check(name, cond, info):
        global ok
        ok &= bool(cond)
        print(f"[{'PASS' if cond else 'FAIL'}] {tag} {name}: {info}")
    o = lambda n: rd(f"{d}/out/{tag}_{n}.wav")
    n = len(res)
    null = o("null")[:n]
    check("null", np.abs(null - res).max() < 2e-6, f"max diff {np.abs(null - res).max():.1e}")
    im = o("impulse")
    pk = np.argmax(np.abs(im[:, 0]))
    check("latency", pk == np.argmax(np.abs(imp[:, 0])), f"peak at {pk} (input {np.argmax(np.abs(imp[:, 0]))})")
    for name, lo in (("d6", 4), ("d9", 8), ("d6ms", 4)):
        y = o(name)[:n]
        c = band(res, 3150) - band(y, 3150)
        off = band(res, 800, 1 / 3) - band(y, 800, 1 / 3)
        check(name, c > lo and off < 1.0, f"cut {c:.1f} dB, off-peak {off:.2f} dB")
    dl = o("delta")[:n]; y = o("d6")[:n]
    check("delta = in - out", np.abs(dl - (res - y)).max() < 1e-5, f"max err {np.abs(dl - (res - y)).max():.1e}")
print("ALL PASS" if ok else "SOME FAILED")
sys.exit(0 if ok else 1)

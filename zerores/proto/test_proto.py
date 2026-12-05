"""Validation of the zero-latency prototype on synthetic signals."""
import time
import numpy as np
from helpers import FS, pink, resonator, band_db, run
from rsupp import Params

ok = True
def check(name, cond, info):
    global ok
    ok &= bool(cond)
    print(f"[{'PASS' if cond else 'FAIL'}] {name}: {info}")


# 1. null test: depth 0 / no resonance -> bit-near identical
x = pink(FS * 2) * 0.1
y, _ = run(x, Params(depth=0.0, max_cut_db=0.0))
check("null (max_cut 0)", np.max(np.abs(y - x)) < 1e-12, f"max diff {np.max(np.abs(y - x)):.2e}")

# 2. latency: impulse through engine with no reduction -> peak at sample 0
imp = np.zeros(4096); imp[0] = 1
y, _ = run(imp, Params(max_cut_db=0.0))
check("latency", np.argmax(np.abs(y)) == 0, f"peak at sample {np.argmax(np.abs(y))}")

# 3. resonance reduction: pink noise + 14 dB narrow peak at 3150 Hz
base = pink(FS * 4) * 0.1
res = resonator(base, 3150, 12, 14)
y, s = run(res, Params(depth=6, detail=7))
red_peak = band_db(res, 3150) - band_db(y, 3150)
red_off = band_db(res, 800, 1 / 3) - band_db(y, 800, 1 / 3)
y9, _ = run(res, Params(depth=9, detail=7))
red9 = band_db(res, 3150) - band_db(y9, 3150)
check("resonance cut", red_peak > 4 and red9 > 8 and red_off < 1.0,
      f"depth6 {red_peak:.1f} dB, depth9 {red9:.1f} dB, off-peak (800 Hz) {red_off:.1f} dB")

# 4. level independence (soft) vs dependence (hard)
def red_at(level, mode):
    yy, _ = run(res * level, Params(depth=6, detail=7, mode=mode))
    return band_db(res * level, 3150) - band_db(yy, 3150)
soft = [red_at(l, "soft") for l in (1.0, 0.03)]
hard = [red_at(l, "hard") for l in (1.0, 0.03)]
check("soft level-independent", abs(soft[0] - soft[1]) < 1.5,
      f"0 dB:{soft[0]:.1f}  -30 dB:{soft[1]:.1f}")
check("hard level-dependent", hard[0] - hard[1] > 3,
      f"0 dB:{hard[0]:.1f}  -30 dB:{hard[1]:.1f}")

# 5. reaction time to a resonant burst (detector delay, audio path is 0)
burst = np.zeros(FS)
t = np.arange(FS // 2) / FS
burst[FS // 4: FS // 4 + FS // 2] = 0.3 * np.sin(2 * np.pi * 3150 * t)
bg = pink(FS) * 0.05
y, s = run(bg + burst, Params(depth=6, detail=7, attack=2))
gr = np.array(s.log_gr)
bi = np.argmin(np.abs(s.ff - 3150))
hop_ms = 256 / FS * 1000
onset = np.argmax(gr[:, bi] > 3.0) * hop_ms - 250
check("reaction (3 dB GR)", 0 < onset < 60, f"{onset:.1f} ms after onset")

# 6. flicker (musical-noise proxy) on plain pink noise: GR std over time
y, s = run(pink(FS * 3) * 0.1, Params(depth=5, detail=5))
gr = np.array(s.log_gr)[20:]
check("low flicker on noise", gr.std(axis=0).max() < 1.5 and gr.mean() < 2,
      f"max GR std {gr.std(axis=0).max():.2f} dB, mean GR {gr.mean():.2f} dB")

# 7. sidechain: key with tone at 1 kHz ducks 1 kHz in main noise
main = pink(FS * 3) * 0.1
key = 0.3 * np.sin(2 * np.pi * 1000 * np.arange(FS * 3) / FS)
y, _ = run(main, Params(depth=6, detail=6), sc=key)
r = band_db(main, 1000) - band_db(y, 1000)
check("sidechain duck", r > 3, f"1 kHz reduced {r:.1f} dB by key")

# 8. speed (numba, per channel)
x = pink(FS * 5)
t0 = time.time(); run(x, Params()); dt = time.time() - t0
print(f"[info] python+numba speed: {5 / dt:.1f}x realtime (C++ will be much faster)")

print("ALL PASS" if ok else "SOME FAILED")

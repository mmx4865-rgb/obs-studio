"""
Zero-latency dynamic resonance suppressor - algorithm prototype.

Audio path : cascade of time-domain TPT state-variable bell filters (one per
             band, fixed frequency and Q, only the gain moves). No FFT in the
             audio path, so the output has zero added latency.
Side path  : causal STFT analysis of the (key) signal. Every `hop` samples the
             analysis looks at the most recent `fft_size` samples, finds
             resonances and sets new target gains. Gains ramp linearly to the
             new target during the following hop.

The three "secret" parts are implemented as explicit, tunable stages:

  1. Adaptive threshold (soft mode)
     A robust spectral envelope (median + box smoothing on a fine log
     frequency grid) is the reference. Prominence = level - envelope in dB.
     Because both terms scale with the input, soft mode is level independent.
     Hard mode compares against a fixed dBFS threshold instead.

  2. Detail mapping
     One knob drives (a) envelope window width in octaves, (b) filter Q,
     (c) detection smoothing. See `DetailMap`.

  3. Artifact ("musical noise") control
     - recursive smoothing of the prominence (decision-directed style)
     - soft knee instead of a hard threshold
     - noise-floor gate so near-silence is not processed
     - cross-band smoothing of gain reduction
     - per-band attack/release, frequency dependent (faster at HF) + tilt
     - per-sample gain ramps inside the filter kernel
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

import numpy as np
from numba import njit
from scipy.ndimage import percentile_filter, uniform_filter1d


# --------------------------------------------------------------------------
# Audio path kernel
# --------------------------------------------------------------------------

@njit(cache=True, fastmath=False)
def _cascade_ramp(x, ic1, ic2, g, q, gdb0, gdb1, ramp_pos, ramp_len):
    """Run x through a cascade of TPT SVF bells (Simper topology).

    Band b has fixed g[b] = tan(pi*fc/fs) and Q q[b]. Its gain in dB moves
    linearly from gdb0[b] to gdb1[b] over ramp_len samples; ramp_pos is the
    ramp index of x[0]. A gain of 0 dB is an exact identity (m1 = 0).
    """
    n = x.shape[0]
    nb = g.shape[0]
    y = np.empty(n)
    for i in range(n):
        t = (ramp_pos + i + 1) / ramp_len
        if t > 1.0:
            t = 1.0
        v = x[i]
        for b in range(nb):
            gdb = gdb0[b] + (gdb1[b] - gdb0[b]) * t
            if gdb > -1e-4:
                # still must advance the state to keep it continuous
                A = 1.0
            else:
                A = 10.0 ** (gdb / 40.0)
            k = 1.0 / (q[b] * A)
            gb = g[b]
            a1 = 1.0 / (1.0 + gb * (gb + k))
            a2 = gb * a1
            a3 = gb * a2
            v3 = v - ic2[b]
            v1 = a1 * ic1[b] + a2 * v3
            v2 = ic2[b] + a2 * ic1[b] + a3 * v3
            ic1[b] = 2.0 * v1 - ic1[b]
            ic2[b] = 2.0 * v2 - ic2[b]
            v = v + k * (A * A - 1.0) * v1
        y[i] = v
    return y


def bell_response_db(freqs, fs, fc, q, gdb):
    """Magnitude (dB) of the cascade at `freqs` (analog prototype, bilinear
    prewarped - matches the TPT SVF bell). Used for display/metrics only."""
    w = np.tan(np.pi * np.asarray(freqs) / fs)[:, None]
    wc = np.tan(np.pi * fc / fs)[None, :]
    A = 10.0 ** (gdb[None, :] / 40.0)
    s = 1j * w / wc
    num = s * s + s * (A / q[None, :]) + 1.0
    den = s * s + s / (A * q[None, :]) + 1.0
    return 20.0 * np.log10(np.abs(np.prod(num / den, axis=1)))


# --------------------------------------------------------------------------
# Parameters
# --------------------------------------------------------------------------

@dataclass
class Params:
    mode: str = "soft"          # "soft" | "hard"
    depth: float = 5.0          # 0..10
    detail: float = 5.0         # 0..10
    attack: float = 4.0         # 0..10
    release: float = 4.0        # 0..10
    tilt_detail: tuple = (0.0, 0.0)   # (low, high) -1..1
    tilt_attack: tuple = (0.0, 0.0)
    tilt_release: tuple = (0.0, 0.0)
    max_cut_db: float = 40.0
    link: float = 1.0           # 0..1 stereo link
    mix: float = 1.0
    f_lo: float = 150.0         # processing range (low/high cut of depth curve)
    f_hi: float = 16000.0
    # depth curve: list of (freq, gain_db, width_oct) bells, "inverse EQ"
    curve: list = field(default_factory=list)
    noise_floor_db: float = -70.0
    delta: bool = False


class DetailMap:
    """Single detail knob -> internal values (geometric interpolation)."""

    @staticmethod
    def env_width_oct(d):     # wide reference = broad build-ups stick out
        return 2.0 ** np.interp(d, [0, 10], [math.log2(2.0), math.log2(0.5)])

    @staticmethod
    def filter_q(d):          # narrow, deep cuts at high detail
        return 2.0 ** np.interp(d, [0, 10], [math.log2(2.5), math.log2(16.0)])

    @staticmethod
    def detect_alpha(d):      # slower detection at high detail (fewer artifacts)
        return np.interp(d, [0, 10], [0.45, 0.8])


def _shelf_weight(f, corner, low=True, width_oct=0.6):
    """Smooth 0..1 shelf in log frequency."""
    x = np.log2(f / corner) / width_oct
    s = 1.0 / (1.0 + np.exp(4.0 * x))
    return s if low else 1.0 - s


def _tilt_factor(f, tilt):
    lo, hi = tilt
    return 4.0 ** (lo * _shelf_weight(f, 500.0, True) + hi * _shelf_weight(f, 2000.0, False))


# --------------------------------------------------------------------------
# Engine
# --------------------------------------------------------------------------

class Suppressor:
    def __init__(self, fs, channels=1, params: Params | None = None,
                 fft_size=2048, hop=256, bands_per_oct=12, fine_per_oct=24):
        self.fs = fs
        self.ch = channels
        self.p = params or Params()
        self.N = fft_size
        self.hop = hop
        self.win = np.hanning(fft_size)
        self.win_pow = np.sum(self.win ** 2)
        self.bin_f = np.fft.rfftfreq(fft_size, 1.0 / fs)

        # filter bands (audio path)
        f_top = min(18000.0, fs * 0.45)
        nb = int(np.floor(np.log2(f_top / 60.0) * bands_per_oct)) + 1
        self.fc = 60.0 * 2.0 ** (np.arange(nb) / bands_per_oct)
        self.spacing_oct = 1.0 / bands_per_oct
        # fine analysis grid
        nf = int(np.floor(np.log2(f_top / 50.0) * fine_per_oct)) + 1
        self.ff = 50.0 * 2.0 ** (np.arange(nf) / fine_per_oct)
        self.fine_per_oct = fine_per_oct
        self.Wfine = self._weights(self.ff, 1.0 / fine_per_oct)
        # map fine points -> band (max pooling region)
        self.band_of_fine = np.clip(
            np.round(np.log2(self.ff / 60.0) * bands_per_oct).astype(int), 0, nb - 1)

        self.reset()

    # ---- helpers -------------------------------------------------------
    def _weights(self, centers, width_oct):
        """Triangular log-frequency weights, at least ~1.5 bins wide."""
        W = np.zeros((len(centers), len(self.bin_f)))
        df = self.fs / self.N
        for i, c in enumerate(centers):
            half = max(c * (2 ** (width_oct / 2) - 1), 2.5 * df)
            w = 1.0 - np.abs(self.bin_f - c) / half
            w[w < 0] = 0
            if w.sum() == 0:
                w[np.argmin(np.abs(self.bin_f - c))] = 1
            W[i] = w / w.sum()
        return W

    def reset(self):
        nb = len(self.fc)
        self.ic1 = np.zeros((self.ch, nb))
        self.ic2 = np.zeros((self.ch, nb))
        self.gdb_prev = np.zeros((self.ch, nb))
        self.gdb_tgt = np.zeros((self.ch, nb))
        self.gr_state = np.zeros((self.ch, len(self.ff)))  # smoothed desired cut (dB)
        self.prom_state = np.zeros((self.ch, len(self.ff)))
        self.pow_state = None
        self.hist = np.zeros((self.ch, self.N))          # analysis history
        self.hist_sc = np.zeros((self.ch, self.N))
        self.ramp_pos = 0
        self.log_gr = []                                 # desired curve (fine grid)
        self.log_g = []                                  # fitted band cuts

    # ---- per-parameter derived values ----------------------------------
    def _derived(self):
        """Band Q (audio path) and fine-grid time constants / weights."""
        p = self.p
        key = (p.detail, p.tilt_detail, p.attack, p.release, p.tilt_attack,
               p.tilt_release, tuple(p.curve), p.f_lo, p.f_hi)
        if getattr(self, "_dkey", None) == key:
            return self._dval
        d_band = np.clip(p.detail * _tilt_factor(self.fc, p.tilt_detail), 0, 10)
        q = DetailMap.filter_q(d_band)
        f = self.ff
        atk_ms = 0.5 * 2.0 ** (0.8 * p.attack)
        rel_ms = 5.0 * 2.0 ** (0.65 * p.release)
        ffac = np.clip((f / 1000.0) ** -0.25, 0.5, 2.0)        # faster at HF
        atk = atk_ms * ffac * _tilt_factor(f, p.tilt_attack)
        rel = rel_ms * ffac * _tilt_factor(f, p.tilt_release)
        hop_s = self.hop / self.fs
        a_atk = np.exp(-hop_s / (atk / 1000.0))
        a_rel = np.exp(-hop_s / (rel / 1000.0))
        # depth curve ("inverse EQ") + processing range
        wdb = np.zeros_like(f)
        for (f0, gdb, wo) in p.curve:
            wdb += gdb * np.exp(-0.5 * (np.log2(f / f0) / (wo / 2.355)) ** 2)
        weight = 10.0 ** (wdb / 20.0)
        weight *= _shelf_weight(f, p.f_lo, low=False, width_oct=0.3)
        weight *= _shelf_weight(f, p.f_hi, low=True, width_oct=0.3)
        # fit matrix: desired cut D (fine grid) -> band cuts g, D ~= S g
        S = np.stack([-bell_response_db(f, self.fs, self.fc[b:b + 1], q[b:b + 1],
                                        -np.ones(1)) for b in range(len(self.fc))], axis=1)
        lam = 0.02
        M = np.linalg.solve(S.T @ S + lam * np.eye(S.shape[1]), S.T)
        self._dkey = key
        self._dval = (q, a_atk, a_rel, weight, S, M)
        return self._dval

    # ---- analysis ------------------------------------------------------
    def _analyze(self):
        p = self.p
        q, a_atk, a_rel, weight, S, M = self._derived()
        key = self.hist_sc if self._has_sc else self.hist
        spec = np.fft.rfft(key * self.win, axis=1)
        P = (np.abs(spec) ** 2) / self.win_pow * 2.0          # ~ power per bin
        Pf = P @ self.Wfine.T                                  # (ch, fine)
        # short power averaging: noise peaks are random, resonances persist
        if self.pow_state is None or self.pow_state.shape != Pf.shape:
            self.pow_state = Pf
        self.pow_state = 0.7 * self.pow_state + 0.3 * Pf
        Pf = self.pow_state
        # stereo link on power
        if self.ch > 1:
            Pf = p.link * Pf.mean(axis=0, keepdims=True) + (1 - p.link) * Pf
        L = 10 * np.log10(Pf + 1e-20)                          # dB on fine grid

        # 1. adaptive reference: robust envelope
        w_pts = max(3, int(round(DetailMap.env_width_oct(p.detail) * self.fine_per_oct)) | 1)
        # low percentile: a resonance occupying up to ~60% of the window
        # cannot pull the reference up (plain median breaks at 50%)
        E = percentile_filter(L, 35, size=(1, w_pts), mode="nearest")
        E = uniform_filter1d(E, size=max(3, w_pts // 2 | 1), axis=1, mode="nearest")
        prom = L - E

        # 3a. recursive smoothing of prominence (less frame-to-frame flicker)
        al = DetailMap.detect_alpha(p.detail) if p.mode == "soft" else 0.4
        rising = prom > self.prom_state
        al_eff = np.where(rising, al * 0.6, al)                 # follow onsets faster
        self.prom_state = al_eff * self.prom_state + (1 - al_eff) * prom
        prom_s = self.prom_state

        def softplus(x, k=2.0):
            return k * np.log1p(np.exp(np.clip(x / k, -50, 50)))

        if p.mode == "soft":
            thr = np.interp(p.depth, [0, 10], [10.0, 1.0])
            strength = np.interp(p.depth, [0, 5, 10], [0.2, 0.75, 1.0])
            D = strength * np.maximum(softplus(prom_s - thr) - softplus(-thr), 0.0)
        else:   # hard: fixed absolute threshold, only on resonant parts
            T = np.interp(p.depth, [0, 10], [-10.0, -70.0])
            reson = np.clip(prom_s / 6.0, 0, 1)
            D = 0.6 * np.maximum(softplus(L - T) - softplus(-20.0), 0.0) * reson

        # 3b. noise floor gate, depth curve, max cut
        D *= np.clip((L - p.noise_floor_db) / 10.0, 0, 1)
        D = np.minimum(D * weight, p.max_cut_db)
        if D.shape[0] == 1 and self.ch > 1:
            D = np.repeat(D, self.ch, axis=0)

        # 3c. attack / release on the desired curve (per fine point)
        a = np.where(D > self.gr_state, a_atk, a_rel)
        self.gr_state = a * self.gr_state + (1 - a) * D

        # 2b. fit band cuts so the filter cascade reproduces the curve
        Dt = self.gr_state
        g = np.clip(Dt @ M.T, 0.0, p.max_cut_db)
        for _ in range(3):
            g = np.clip(g + (Dt - g @ S.T) @ M.T, 0.0, p.max_cut_db)
        self.q = q
        self.gdb_prev = self.gdb_tgt.copy()
        self.gdb_tgt = -g
        self.log_gr.append(Dt[0].copy())
        self.log_g.append(g[0].copy())

    # ---- public API ----------------------------------------------------
    def process(self, x, sidechain=None):
        """x: (channels, n) float64. Any block size. Returns (channels, n)."""
        x = np.atleast_2d(np.asarray(x, dtype=np.float64))
        self._has_sc = sidechain is not None
        sc = None if sidechain is None else np.atleast_2d(np.asarray(sidechain, np.float64))
        if not hasattr(self, "q"):
            self.q = self._derived()[0]
        g = np.tan(np.pi * self.fc / self.fs)
        out = np.empty_like(x)
        n = x.shape[1]
        i = 0
        while i < n:
            take = min(self.hop - self.ramp_pos, n - i)
            seg = x[:, i:i + take]
            for c in range(self.ch):
                out[c, i:i + take] = _cascade_ramp(
                    seg[c], self.ic1[c], self.ic2[c], g, self.q,
                    self.gdb_prev[c], self.gdb_tgt[c], self.ramp_pos, self.hop)
            # feed analysis history (causal: only samples already played)
            self.hist = np.roll(self.hist, -take, axis=1)
            self.hist[:, -take:] = seg
            if sc is not None:
                self.hist_sc = np.roll(self.hist_sc, -take, axis=1)
                self.hist_sc[:, -take:] = sc[:, i:i + take]
            self.ramp_pos += take
            i += take
            if self.ramp_pos >= self.hop:
                self.ramp_pos = 0
                self._analyze()
        wet = self.p.mix * out + (1 - self.p.mix) * x
        return x - wet if self.p.delta else wet

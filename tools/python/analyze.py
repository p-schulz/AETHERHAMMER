#!/usr/bin/env python3
"""Offline analysis of AETHERHAMMER renders (numpy + scipy only).

Subcommands
  partials  WAV --midi N      partial frequencies, fitted f0 and B, cents error
                              against the stiff-string law, per-partial T60
  decay     WAV               broadband level curve and T60 (Schroeder)
  design    DUMP.txt          summary of an `aether-render --dump` table

Examples
  aether-render --scenario c4 --out c4.wav
  python3 tools/python/analyze.py partials c4.wav --midi 60 --start 0.3
  aether-render --dump > design.txt && python3 tools/python/analyze.py design design.txt
"""
import argparse
import sys

import numpy as np
from scipy.io import wavfile
from scipy.optimize import least_squares


def load_mono(path):
    fs, x = wavfile.read(path)
    x = x.astype(np.float64)
    if x.ndim == 2:
        x = x.mean(axis=1)
    return fs, x


def midi_hz(midi, a4=440.0):
    return a4 * 2.0 ** ((midi - 69) / 12.0)


def stiff_partial(f1, B, n):
    """Partial n of a stiff string whose partial 1 is f1 (same law as core/Design.cpp)."""
    return n * f1 * np.sqrt((1.0 + B * n * n) / (1.0 + B))


def spectrum(x, fs, start, length):
    """Hann-windowed, zero-padded magnitude spectrum in dB."""
    i0 = int(start * fs)
    seg = x[i0:i0 + int(length * fs)]
    win = np.hanning(len(seg))
    nfft = 1 << int(np.ceil(np.log2(len(seg) * 4)))
    mag = np.abs(np.fft.rfft(seg * win, nfft))
    return np.fft.rfftfreq(nfft, 1.0 / fs), 20 * np.log10(mag + 1e-20)


def pick_peak(freqs, db, f_expect, rel_bw):
    """Strongest bin within +-rel_bw of f_expect, refined by a parabolic fit."""
    lo, hi = np.searchsorted(freqs, [f_expect * (1 - rel_bw), f_expect * (1 + rel_bw)])
    if hi - lo < 3:
        return None, None
    k = lo + int(np.argmax(db[lo:hi]))
    if k <= 0 or k >= len(db) - 1:
        return None, None
    a, b, c = db[k - 1], db[k], db[k + 1]
    p = 0.5 * (a - c) / (a - 2 * b + c)
    df = freqs[1] - freqs[0]
    return freqs[k] + p * df, b - 0.25 * (a - c) * p


def partial_t60(x, fs, f, start, dur, bw=8.0):
    """T60 of one partial from a heterodyned, low-passed envelope (linear fit in dB)."""
    i0 = int(start * fs)
    seg = x[i0:i0 + int(dur * fs)]
    t = np.arange(len(seg)) / fs
    z = seg * np.exp(-2j * np.pi * f * t)
    hop = int(fs / (4 * bw))
    win = int(fs / bw)
    env = np.array([np.abs(z[i:i + win].mean()) for i in range(0, len(z) - win, hop)])
    if len(env) < 4:
        return float("nan")
    db = 20 * np.log10(env + 1e-20)
    tt = np.arange(len(env)) * hop / fs
    # only use the part above the noise floor
    ok = db > db.max() - 50
    if ok.sum() < 4:
        return float("nan")
    slope = np.polyfit(tt[ok], db[ok], 1)[0]
    return -60.0 / slope if slope < 0 else float("inf")


def cmd_partials(a):
    fs, x = load_mono(a.wav)
    f_nom = midi_hz(a.midi, a.a4)
    freqs, db = spectrum(x, fs, a.start, a.length)
    floor = db.max() - a.range_db
    found = []
    B_guess = 1e-4
    for n in range(1, a.max_partials + 1):
        f_exp = stiff_partial(f_nom, B_guess, n)
        if f_exp > min(a.fmax, 0.45 * fs):
            break
        f, level = pick_peak(freqs, db, f_exp, a.search / 1200 * np.log(2) + 0.5 / n * 0.02)
        if f is None or level < floor:
            continue
        found.append((n, f, level))
        if len(found) >= 3:  # refine the inharmonicity guess as partials come in
            ns = np.array([p[0] for p in found], float)
            fs_ = np.array([p[1] for p in found])
            B_guess = max(0.0, fit_f1_B(ns, fs_)[1])
    if len(found) < 2:
        print("fewer than two partials found")
        return 1
    ns = np.array([p[0] for p in found], float)
    fr = np.array([p[1] for p in found])
    f1, B = fit_f1_B(ns, fr)
    print(f"key MIDI {a.midi}: nominal {f_nom:.3f} Hz, fitted f1 {f1:.3f} Hz "
          f"({1200 * np.log2(f1 / f_nom):+.2f} c), B {B:.3e}")
    print("  n    f (Hz)    model (Hz)  err (c)  level (dB)  T60 (s)")
    for n, f, level in found:
        fm = stiff_partial(f1, B, n)
        t60 = partial_t60(x, fs, f, a.start, a.t60_window) if a.t60 else float("nan")
        print(f"{n:3d} {f:10.3f} {fm:12.3f} {1200 * np.log2(f / fm):+8.3f} {level - db.max():10.1f} {t60:8.2f}")
    err = np.array([1200 * np.log2(f / stiff_partial(f1, B, n)) for n, f, _ in found])
    print(f"max |err| {np.max(np.abs(err)):.3f} c, rms {np.sqrt(np.mean(err ** 2)):.3f} c over {len(found)} partials")
    return 0


def fit_f1_B(ns, fr):
    def res(p):
        return 1200 * np.log2(fr / stiff_partial(p[0], p[1], ns))
    r = least_squares(res, x0=[fr[0] / ns[0], 1e-4], bounds=([0, 0], [np.inf, 0.1]))
    return r.x[0], r.x[1]


def cmd_decay(a):
    fs, x = load_mono(a.wav)
    i0 = int(a.start * fs)
    e = x[i0:] ** 2
    edc = np.cumsum(e[::-1])[::-1]
    edc_db = 10 * np.log10(edc / edc[0] + 1e-30)
    t = np.arange(len(edc)) / fs
    # T20 / T30 style fits on the Schroeder curve
    for lo, hi, name in ((-5, -25, "T20"), (-5, -35, "T30")):
        sel = (edc_db <= lo) & (edc_db >= hi)
        if sel.sum() < 10:
            print(f"{name}: not enough dynamic range")
            continue
        slope = np.polyfit(t[sel], edc_db[sel], 1)[0]
        print(f"{name}: T60 = {-60 / slope:.2f} s")
    hop = int(0.1 * fs)
    print("  t (s)   level (dBFS rms, 100 ms)")
    for i in range(0, len(x) - hop, hop * 5):
        r = np.sqrt(np.mean(x[i:i + hop] ** 2))
        print(f"{i / fs:7.2f}  {20 * np.log10(r + 1e-20):8.1f}")
    return 0


def cmd_design(a):
    rows = []
    with open(a.dump) as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 11 and parts[0].isdigit():
                rows.append(parts)
    if not rows:
        print("no design rows found (expected `aether-render --dump` output)")
        return 1
    rms = np.array([float(r[10]) for r in rows])
    B = np.array([float(r[5]) for r in rows])
    print(f"{len(rows)} keys; B {B.min():.2e} .. {B.max():.2e}; dispersion fit rms "
          f"median {np.median(rms):.3f} c, worst {rms.max():.3f} c (key {int(rows[int(np.argmax(rms))][0])})")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    q = sub.add_parser("partials", help="partials, inharmonicity, per-partial T60")
    q.add_argument("wav")
    q.add_argument("--midi", type=int, required=True)
    q.add_argument("--a4", type=float, default=440.0)
    q.add_argument("--start", type=float, default=0.3, help="analysis start (s)")
    q.add_argument("--length", type=float, default=1.5, help="FFT window length (s)")
    q.add_argument("--max-partials", type=int, default=20)
    q.add_argument("--fmax", type=float, default=8000.0)
    q.add_argument("--range-db", type=float, default=80.0, help="ignore peaks this far below the maximum")
    q.add_argument("--search", type=float, default=60.0, help="search half-width (cents)")
    q.add_argument("--t60", action="store_true", help="also estimate per-partial T60")
    q.add_argument("--t60-window", type=float, default=3.0)
    q.set_defaults(func=cmd_partials)

    d = sub.add_parser("decay", help="broadband decay and Schroeder T60")
    d.add_argument("wav")
    d.add_argument("--start", type=float, default=0.2)
    d.set_defaults(func=cmd_decay)

    g = sub.add_parser("design", help="summarise an aether-render --dump table")
    g.add_argument("dump")
    g.set_defaults(func=cmd_design)

    a = p.parse_args(argv)
    return a.func(a)


if __name__ == "__main__":
    sys.exit(main())

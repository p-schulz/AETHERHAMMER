#!/usr/bin/env python3
"""Measure a reference piano from single-note recordings and fit the
AETHERHAMMER instrument description to it (numpy + scipy only).

Every quantity is measured twice with the same code: on the reference
recordings and on AETHERHAMMER renders of exactly the same notes (same key,
velocity, hold time). The instrument override is corrected by the ratio
reference / render, smoothed across keys. Estimator bias therefore cancels.
Later iterations divide the correction by the sensitivity measured in the
previous one (secant step), which absorbs interactions such as B changing
the stretch or the bridge sharing the decay with the string losses.

Measured per note
  f1, B         partial frequencies, stiff-string fit
  t60Early      decay of the fundamental 0.3-1.3 s after the onset (drives
                bridgeImpedance and t60Fund together: verticalLoss)
  t60Late, afterAmp
                decay of the fundamental from 2 s on and its level
                extrapolated to the onset (report only; see decay)
  t60High       decay at 3 kHz from a rate-vs-f^2 fit over the partials up to
                6 kHz (drives t60At4k)
  beatCents     beat rates of the partials (report only: in the model they
                come from bridge coupling as much as from unison detuning)
  strikeRatio   comb-filter notches in the initial partial levels
  damperT60     decay after the key is released (needs a release time while the
                note is still well above the noise: hold about 1 s)
  duplexRatio   strongest non-partial peak between 2.5 and 4.6 f1 (report only)

Subcommands
  scan      directory of samples -> manifest CSV (names like C4, Db5, A#0,
            dynamics pp..ff or Salamander v1..v16); check it by hand
  analyze   manifest -> measurements JSON (with a per-note table)
  fit       manifest (+ optional base instrument) -> instrument override JSON
  decay     held notes -> per-key bridge, string and horizontal-plane factors
            so that the fundamental's whole envelope (prompt sound and
            aftersound) follows the reference; run after fit
  hammers   velocity series -> per-key hammer stiffness, exponent and mass and
            the vel_curve parameter
  selftest  render a reference from a known instrument, fit it back

Manifest CSV columns: file, midi, vel (or dyn), start, release, end
(optional: section, sync, sync_end). calibration_midi.py writes a MIDI file
and the matching manifest; record it, then use --audio REC.wav --offset auto.
start/release/end are seconds in the file (start = rough onset, optional);
without release the damper is not measured. Files: WAV (any rate/width) or
AIFF; convert FLAC first (ffmpeg -i x.flac x.wav).

Examples
  python3 tools/python/measure.py scan samples/ --out notes.csv
  python3 tools/python/measure.py fit notes.csv --out strings.json
  python3 tools/python/measure.py decay notes.csv --instrument strings.json --out calibrated.json
  aether-render --instrument calibrated.json --scenario scale --out check.wav
"""
import argparse
import csv
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

import numpy as np
from scipy.io import wavfile
from scipy.optimize import least_squares
from scipy.ndimage import uniform_filter1d
from scipy.signal import butter, sosfiltfilt

FS = 48000
LN1000 = np.log(1000.0)
DYN_VEL = {"ppp": 20, "pp": 30, "p": 45, "mp": 60, "mf": 75, "f": 95, "ff": 112, "fff": 125}
NOTE_RE = re.compile(r"(?<![A-Za-z])([A-Ga-g])(#|s|b)?(-?[0-8])(?![0-9])")


# ---- audio ---------------------------------------------------------------

def _ext80(b):
    exp = ((b[0] & 0x7f) << 8) | b[1]
    mant = int.from_bytes(b[2:10], "big")
    return 0.0 if exp == 0 and mant == 0 else mant * 2.0 ** (exp - 16383 - 63)


def read_aiff(path):
    with open(path, "rb") as f:
        d = f.read()
    if d[:4] != b"FORM" or d[8:12] not in (b"AIFF", b"AIFC"):
        raise ValueError("not an AIFF file")
    p, ch, nfr, bits, fs, data, little = 12, 0, 0, 0, 0.0, None, False
    while p + 8 <= len(d):
        cid, ln = d[p:p + 4], struct.unpack(">I", d[p + 4:p + 8])[0]
        body = d[p + 8:p + 8 + ln]
        if cid == b"COMM":
            ch, nfr, bits = struct.unpack(">hIh", body[:8])
            fs = _ext80(body[8:18])
            if d[8:12] == b"AIFC":
                comp = body[18:22]
                if comp == b"sowt":
                    little = True
                elif comp not in (b"NONE", b"twos"):
                    raise ValueError(f"compressed AIFC ({comp!r}) is not supported")
        elif cid == b"SSND":
            off = struct.unpack(">I", body[:4])[0]
            data = body[8 + off:]
        p += 8 + ln + (ln & 1)
    if data is None or not ch:
        raise ValueError("AIFF without COMM/SSND")
    w = bits // 8
    raw = np.frombuffer(data[:nfr * ch * w], np.uint8).reshape(-1, w)
    if not little:
        raw = raw[:, ::-1]              # little-endian byte order per sample
    pad = np.zeros((len(raw), 4), np.uint8)
    pad[:, 4 - w:] = raw                # left-align into 32 bits (byte 3 = MSB)
    x = pad.view("<i4").reshape(-1).astype(np.float64) / 2.0 ** 31
    return int(round(fs)), x.reshape(-1, ch)


def load_audio(path):
    ext = os.path.splitext(path)[1].lower()
    if ext in (".aif", ".aiff", ".aifc"):
        fs, x = read_aiff(path)
    else:
        fs, x = wavfile.read(path)
        if np.issubdtype(x.dtype, np.integer):
            x = x.astype(np.float64) / float(np.iinfo(x.dtype).max)
        else:
            x = x.astype(np.float64)
    if x.ndim == 2:
        x = x.mean(axis=1)
    return fs, x


# ---- helpers -------------------------------------------------------------

def midi_hz(m, a4=440.0):
    return a4 * 2.0 ** ((m - 69) / 12.0)


def stiff(f1, B, n):
    return n * f1 * np.sqrt((1.0 + B * n * n) / (1.0 + B))


def parse_note(name):
    best = None
    for m in NOTE_RE.finditer(name):
        letter, acc, octv = m.group(1).upper(), m.group(2) or "", int(m.group(3))
        pc = {"C": 0, "D": 2, "E": 4, "F": 5, "G": 7, "A": 9, "B": 11}[letter]
        pc += 1 if acc in ("#", "s") else -1 if acc == "b" else 0
        midi = 12 * (octv + 1) + pc
        if 21 <= midi <= 108:
            best = midi
    return best


def parse_dyn(name):
    low = name.lower()
    m = re.search(r"(?<![a-z])v(\d{1,2})(?![0-9])", low)
    if m and 1 <= int(m.group(1)) <= 16:
        return int(round(127 * int(m.group(1)) / 16.0))
    for tok in re.split(r"[^a-z]+", low):
        if tok in DYN_VEL:
            return DYN_VEL[tok]
    return None


def env_db(x, fs, hop_s=0.005):
    hop = max(1, int(hop_s * fs))
    n = len(x) // hop
    return 10 * np.log10((x[:n * hop] ** 2).reshape(n, hop).mean(axis=1) + 1e-20), hop


def find_onset(x, fs, approx=None, tight=False):
    """Onset near approx. tight: approx is already accurate to a few ms
    (a synced manifest), so only the steepest rise within +-30 ms counts;
    this keeps a soft attack from losing against the previous note's tail."""
    e, hop = env_db(x, fs)
    if approx is not None:
        lo_s, hi_s = (0.03, 0.03) if tight else (0.1, 0.4)
        a = max(0, int((approx - lo_s) * fs / hop))
        b = min(len(e), int((approx + hi_s) * fs / hop))
    else:
        a, b = 0, len(e)
    seg = e[a:b]
    if len(seg) < 3:
        return approx or 0.0
    if tight:
        k = 1 + int(np.argmax(np.diff(seg)))
        return (a + k) * hop / fs
    first = np.argmax(seg > seg.max() - 30)
    lo, hi = max(1, first - 6), min(len(seg) - 1, first + 6)
    k = lo + int(np.argmax(np.diff(seg[lo - 1:hi + 1])))
    return (a + k) * hop / fs


def spectrum(x, fs, t0, length, pad=4):
    i0 = int(t0 * fs)
    seg = x[i0:i0 + int(length * fs)]
    if len(seg) < 64:
        return None, None
    nfft = 1 << int(np.ceil(np.log2(len(seg) * pad)))
    mag = np.abs(np.fft.rfft(seg * np.hanning(len(seg)), nfft))
    return np.fft.rfftfreq(nfft, 1.0 / fs), 20 * np.log10(mag + 1e-20)


def pick_peak(freqs, db, f_lo, f_hi):
    lo, hi = np.searchsorted(freqs, [f_lo, f_hi])
    if hi - lo < 3:
        return None, None
    k = lo + int(np.argmax(db[lo:hi]))
    if k <= lo or k >= hi - 1:
        return None, None
    a, b, c = db[k - 1], db[k], db[k + 1]
    den = a - 2 * b + c
    p = 0.5 * (a - c) / den if den != 0 else 0.0
    return freqs[k] + p * (freqs[1] - freqs[0]), b - 0.25 * (a - c) * p


def fit_f1_B(ns, fr, w):
    r = least_squares(lambda p: w * 1200 * np.log2(fr / stiff(p[0], p[1], ns)),
                      x0=[fr[0] / ns[0], 1e-4], bounds=([0, 0], [np.inf, 0.05]))
    return r.x[0], r.x[1]


def heterodyne_env(x, fs, f, t0, t1, bw):
    """Envelope (dB) of the component at f: complex demodulation and a
    zero-phase 4th-order Butterworth low-pass at bw/2. A boxcar average would
    let strong neighbouring partials leak in through its sidelobes."""
    i0, i1 = max(0, int(t0 * fs)), int(t1 * fs)
    seg = x[i0:i1]
    if len(seg) < int(4 * fs / bw):
        return None, None
    t = np.arange(len(seg)) / fs
    z = seg * np.exp(-2j * np.pi * f * t)
    sos = butter(4, 0.5 * bw, fs=fs, output="sos")
    e = np.abs(sosfiltfilt(sos, z.real) + 1j * sosfiltfilt(sos, z.imag)) * 2
    hop = max(1, int(0.005 * fs))
    idx = np.arange(0, len(seg), hop)
    return t0 + idx / fs, 20 * np.log10(e[idx] + 1e-20)


def two_stage(t, db, floor_db):
    """Early and late decay rates (dB/s) of an envelope, with the break time."""
    ok = db > floor_db + 10
    if ok.sum() < 20:
        return None
    last = len(ok) - 1 - np.argmax(ok[::-1])
    first_bad = np.argmax(~ok[:last + 1]) if (~ok[:last + 1]).any() else last + 1
    n = min(last + 1, first_bad)
    t, db = t[:n], db[:n]
    if len(t) < 20 or t[-1] - t[0] < 0.2:
        return None
    p1 = np.polyfit(t, db, 1)
    sse1 = ((np.polyval(p1, t) - db) ** 2).sum()
    best = None
    for j in range(int(0.08 * n), int(0.7 * n), max(1, n // 60)):
        if j < 8 or n - j < 12:
            continue
        pa, pb = np.polyfit(t[:j], db[:j], 1), np.polyfit(t[j:], db[j:], 1)
        sse = ((np.polyval(pa, t[:j]) - db[:j]) ** 2).sum() + ((np.polyval(pb, t[j:]) - db[j:]) ** 2).sum()
        if best is None or sse < best[0]:
            best = (sse, j, pa, pb)
    late, early, tb, used = -p1[0], -p1[0], None, (t, db - np.polyval(p1, t))
    if best and sse1 / max(best[0], 1e-9) > 2.0 and -best[2][0] > 1.3 * -best[3][0] and -best[3][0] > 0:
        early, late, tb = -best[2][0], -best[3][0], t[best[1]]
        j = best[1]
        used = (t[j:], db[j:] - np.polyval(best[3], t[j:]))
    return {"early": float(early), "late": float(late), "tb": tb, "span": float(t[-1] - t[0]),
            "range": float(db[0] - db[-1]), "resid": used}


def mean_rate(t, db, floor_db, t_from, range_db=30.0):
    """Single decay rate (dB/s) after t_from over the first range_db of decay
    (like T30), stopping earlier at the floor. Smooth in the model parameters
    (no break-point search), which is what the reference / render ratio
    needs; the range limit keeps leakage floors out of the fit."""
    ok = t >= t_from
    if ok.sum() < 20:
        return None
    tt, dd = t[ok], db[ok]
    k = max(3, int(0.1 / (tt[1] - tt[0])))
    sm = uniform_filter1d(dd, k, mode="nearest")
    start = np.median(dd[:k])
    below = (sm < start - range_db) | (sm < floor_db + 10)
    stop = int(np.argmax(below)) if below.any() else len(dd)
    if stop < 20 or tt[stop - 1] - tt[0] < 0.2 or start - sm[stop - 1] < 12:
        return None  # less than 12 dB of usable decay
    return float(-np.polyfit(tt[:stop], dd[:stop], 1)[0]), float(tt[stop - 1] - tt[0]), float(start - sm[stop - 1])


def beat_freq(t, resid):
    """Dominant slow modulation of a detrended dB envelope (Hz) or None."""
    if len(t) < 40:
        return None
    dt = t[1] - t[0]
    T = t[-1] - t[0]
    r = (resid - resid.mean()) * np.hanning(len(resid))
    nfft = 1 << int(np.ceil(np.log2(len(r) * 8)))
    P = np.abs(np.fft.rfft(r, nfft)) ** 2
    f = np.fft.rfftfreq(nfft, dt)
    sel = (f >= 2.0 / T) & (f <= 12.0)
    if sel.sum() < 4 or np.ptp(resid) < 1.5:
        return None
    k = np.argmax(np.where(sel, P, 0))
    if P[k] < 6 * np.median(P[sel]):
        return None
    return float(f[k])


# ---- per-note analysis ---------------------------------------------------

def analyze_note(x, fs, midi, start=None, release=None, end=None, a4=440.0, match=None,
                 tight=False):
    """Measures one note. With `match` (the reference's result for the same
    note), decay rates use the reference's partials and dB ranges, so that a
    noise floor in the reference does not bias the comparison."""
    t_on = find_onset(x, fs, start, tight and start is not None)
    t_end = min(len(x) / fs, end if end else len(x) / fs)
    t_stop = min(t_end, release) if release else t_end
    fnom = midi_hz(midi, a4)
    res = {"midi": midi, "onset": t_on, "release": release, "end": t_end}
    if t_stop - t_on < 0.3:
        res["error"] = "note shorter than 0.3 s"
        return res
    # partials and inharmonicity
    L = float(np.clip(30.0 / fnom, 0.3, 1.0))
    L = min(L, t_stop - t_on - 0.1)
    freqs, db = spectrum(x, fs, t_on + 0.05, L)
    floor = np.median(db[(freqs > 50) & (freqs < 0.45 * fs)])
    found, Bg = [], 2e-4
    fmax = min(9000.0, 0.45 * fs)
    for n in range(1, 41):
        fe = stiff(fnom if not found else f1g, Bg, n)
        if fe > fmax:
            break
        hw = min(0.35 * fnom, fe * 0.025)
        f, lv = pick_peak(freqs, db, fe - hw, fe + hw)
        if f is not None and lv > floor + 15 and lv > db.max() - 70:
            found.append((n, f, lv))
        if len(found) >= 3:
            ns_ = np.array([p[0] for p in found], float)
            f1g, Bg = fit_f1_B(ns_, np.array([p[1] for p in found]), np.ones(len(found)))
        elif found:
            f1g = found[0][1] / found[0][0]
        else:
            f1g = fnom
    if len(found) < 2 and not (len(found) == 1 and fnom > 1500):
        res["error"] = "fewer than two partials"
        return res
    ns = np.array([p[0] for p in found], float)
    fr = np.array([p[1] for p in found])
    if len(found) >= 3:
        f1, B = fit_f1_B(ns, fr, np.ones(len(found)))
    else:
        f1, B = fr[0] / ns[0], float("nan")
    res.update(f1=float(f1), cents=float(1200 * np.log2(f1 / fnom)), B=float(B), npartials=len(found))

    # per-partial envelopes
    bw = float(np.clip(0.3 * f1, 4.0, 40.0))
    parts = []
    # envelopes of the first 8 partials and of up to 8 partials in 1.5..6 kHz
    low = [p for p in found if p[0] <= 8]
    high = [p for p in found if p[0] > 8 and 1500 <= p[1] <= 6000]
    if len(high) > 8:
        high = [high[i] for i in np.linspace(0, len(high) - 1, 8).round().astype(int)]
    loudest = max(p[2] for p in found)
    envs = {}
    ref_parts = {p["n"]: p for p in match.get("partials", [])} if match else None
    for n, f, lv in low + high:
        if ref_parts is not None:
            if n not in ref_parts:
                continue
        elif lv < loudest - 55:
            continue  # too weak to give a decay
        fn = stiff(f1, B if B == B else 0.0, n)
        # noise floor in this band: before the onset if the file has room for
        # it, otherwise from the quietest part of the held note
        t_pre = t_on - 0.03
        tt, e = heterodyne_env(x, fs, fn, max(0.0, t_pre - 0.6), t_stop - 0.02, bw)
        if tt is None:
            continue
        pre = tt < t_pre
        if pre.sum() >= int(0.1 / 0.005):
            nf = float(np.median(e[pre]))
        else:
            nf = float(np.percentile(e, 2)) if t_stop == t_end else e.max() - 90
        held = tt >= t_on + 0.02
        tt, e = tt[held], e[held]
        if len(tt) < 20:
            continue
        floor = max(nf, e.max() - 90)
        fit = two_stage(tt, e, floor)
        p = {"n": int(n), "f": float(fn), "a0": float(np.mean(e[:4]))}
        envs[int(n)] = (tt, e, floor)
        # a rate needs the partial well above its noise floor
        if ref_parts is not None:
            rp = ref_parts[n]
            mr = mean_rate(tt, e, -400.0, t_on + 0.3, range_db=rp["rdb"]) if "rdb" in rp else None
        else:
            mr = mean_rate(tt, e, floor, t_on + 0.3, range_db=60.0) if np.mean(e[:4]) - floor > 25 else None
        if mr and mr[0] > 0:
            p["rate"], p["rspan"], p["rdb"] = mr
        if fit:
            p.update(early=fit["early"], late=fit["late"], tb=fit["tb"], span=fit["span"])
            if fit["span"] > 0.8:
                fb = beat_freq(*fit["resid"])
                if fb is not None:
                    p["beat"] = fb
        parts.append(p)
    res["partials"] = parts

    # losses: decay at the fundamental (lowest usable partial) and in the
    # 1.5..6 kHz band, both as T60 of the mean rate over the held part
    rated = [p for p in parts if "rate" in p]
    if rated:
        p0 = min(rated, key=lambda p: p["n"])
        if p0["n"] <= 3 and p0["f"] < 1500:
            res["t60Fund"] = float(60.0 / p0["rate"])
        # high band: rate = a + b f^2 over the rated partials up to 6 kHz,
        # evaluated at a fixed 3 kHz so that reference and render compare the
        # same frequency whatever partials qualify
        hp = [p for p in rated if p["f"] <= 6000]
        if any(p["n"] >= 2 and 1500 <= p["f"] for p in hp) and len(hp) >= 2:
            f2 = np.array([p["f"] ** 2 for p in hp])
            rt = np.array([p["rate"] for p in hp])
            b, a = np.polyfit(f2, rt, 1)
            r3 = a + b * 9e6
            if r3 > 0:
                res["t60High"] = float(60.0 / r3)
    # two-stage decay of the fundamental at fixed windows (smooth in the model
    # parameters, unlike a break-point search): early 0.3-1.3 s (vertical
    # plane: bridge and board drain), late from 2 s to the end of the hold
    # (aftersound), and the late line's level extrapolated back to the onset
    # against the initial level.
    if 1 in envs:
        tt, e, floor = envs[1]
        a0 = float(np.mean(e[:4]))
        if ref_parts is not None and 1 in ref_parts and "floorRel" in ref_parts[1]:
            floor = a0 + ref_parts[1]["floorRel"]   # the reference's floor, relative to its start
        sm = uniform_filter1d(e, 20, mode="nearest")
        w = (tt >= t_on + 0.3) & (tt <= t_on + 1.3) & (sm > floor + 10)
        if w.sum() > 100:
            r = -np.polyfit(tt[w], e[w], 1)[0]
            if r > 0:
                res["t60Early"] = float(60.0 / r)
        w = (tt >= t_on + 2.0) & (sm > floor + 10) & (sm > a0 - 50)
        if t_stop - t_on >= 3.5 and w.sum() > 200 and tt[w][-1] - tt[w][0] > 1.0:
            sl, ic = np.polyfit(tt[w] - t_on, e[w], 1)
            if -sl > 0:
                res["t60Late"] = float(60.0 / -sl)
                res["afterAmp"] = float(10 ** ((ic - a0) / 20))
        for p in parts:
            if p["n"] == 1:
                p["floorRel"] = float(floor - a0)

    # it only when at least two partials agree within 30 %
    bc = np.array([1200 * np.log2(1 + p["beat"] / p["f"]) for p in parts if "beat" in p])
    if len(bc) >= 2:
        med = np.median(bc)
        if (np.abs(bc - med) < 0.3 * med).sum() >= 2:
            res["beatCents"] = float(med)
    # strike point: |sin(pi n beta)| notches in the initial levels
    # (initial spectrum levels of all detected partials: the notched ones are
    # weak by definition)
    if len(found) >= 10:
        n = np.array([p[0] for p in found], float)
        a = np.array([p[2] for p in found])
        X0 = np.stack([np.ones_like(n), np.log(n), np.log(n) ** 2], axis=1)
        r0 = a - X0 @ np.linalg.lstsq(X0, a, rcond=None)[0]
        best = None
        # real strike points lie at 1/16-1/7 of the length; below 0.07 and
        # above 0.17 the comb fit finds half- and double-ratio aliases
        for beta in np.arange(0.07, 0.1701, 0.0005):
            comb = 20 * np.log10(np.abs(np.sin(np.pi * n * beta)) + 0.03)
            X = np.column_stack([X0, comb])
            coef = np.linalg.lstsq(X, a, rcond=None)[0]
            if coef[3] <= 0:
                continue
            r = a - X @ coef
            gain = 1 - (r ** 2).sum() / max((r0 ** 2).sum(), 1e-9)
            if best is None or gain > best[0]:
                best = (gain, beta)
        if best and best[0] > 0.25:
            res["strikeRatio"] = float(best[1])
            res["strikeFit"] = float(best[0])
    # duplex: strongest non-partial peak in [2.5, 4.6] f1
    if midi >= 51 and t_stop - t_on > 0.5:
        fq, dq = spectrum(x, fs, t_on + 0.02, min(0.5, t_stop - t_on - 0.05))
        sel = (fq > 2.5 * f1) & (fq < min(4.6 * f1, 0.45 * fs))
        if sel.any():
            mask = sel.copy()
            for k in range(1, 8):
                fk = stiff(f1, B if B == B else 0.0, k)
                mask &= np.abs(fq - fk) > 0.03 * fk
            if mask.any():
                k = np.argmax(np.where(mask, dq, -400))
                if dq[k] > np.median(dq[sel]) + 15 and dq[k] > dq.max() - 50:
                    res["duplexRatio"] = float(fq[k] / f1)
    # damper: broadband decay right after the release
    if release and t_end - release > 0.3:
        e, hop = env_db(x[int((release + 0.03) * fs):int(min(t_end, release + 0.4) * fs)], fs)
        pre, _ = env_db(x[max(0, int((t_on - 0.5) * fs)):int(max(0.0, t_on - 0.03) * fs)], fs)
        e = uniform_filter1d(e, 4, mode="nearest")
        floor = float(np.median(pre)) + 10 if len(pre) >= 20 else e.min() + 6
        tt = np.arange(len(e)) * hop / fs
        keep = np.cumprod(e > floor).astype(bool)  # until it first reaches the floor
        if keep.sum() > 15 and e[keep][0] - e[keep][-1] > 10:
            slope = -np.polyfit(tt[keep], e[keep], 1)[0]
            if slope > 0:
                res["damperT60"] = float(60.0 / slope)
    return res


def load_manifest(path, audio=None, offset=None, sections=None):
    """Reads a manifest. audio replaces the file column (one recording of
    calibration.mid); offset shifts all times (seconds, or "auto": find the
    sync notes named in the sync/sync_end columns); sections keeps only rows
    whose section column is listed."""
    base = os.path.dirname(os.path.abspath(path))
    audio = os.path.abspath(audio) if audio else None
    rows, sync = [], (None, None)
    keep = set(sections.split(",")) if sections else None
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            if keep is not None and (r.get("section") or "") not in keep:
                continue
            if r.get("sync"):
                sync = (float(r["sync"]), float(r["sync_end"]) if r.get("sync_end") else None)
            if audio:
                r["file"] = audio
            fn = r["file"].strip()
            if not os.path.isabs(fn):
                fn = os.path.join(base, fn)
            vel = r.get("vel") or ""
            if not vel.strip():
                vel = DYN_VEL.get((r.get("dyn") or "mf").strip().lower(), 75)
            num = lambda k: float(r[k]) if r.get(k) not in (None, "") else None
            rows.append({"file": fn, "midi": int(r["midi"]), "vel": int(float(vel)),
                         "start": num("start"), "release": num("release"), "end": num("end")})
    if offset is None:
        return rows
    a, b = 0.0, 1.0                              # recording time = a + b * MIDI time
    if offset == "auto":
        if sync[0] is None or not rows:
            sys.exit("--offset auto needs sync columns in the manifest (calibration_midi.py writes them)")
        fs, x = load_audio(rows[0]["file"])
        # first strong onset in the opening seconds: the sync note
        head = x[:int((sync[0] + 10.0) * fs)]
        t1 = find_onset(head, fs)
        a = t1 - sync[0]
        msg = f"sync: recording lags the MIDI by {a * 1000:+.1f} ms"
        if sync[1] is not None and (sync[1] + a + 1.0) * fs < len(x):
            t2 = find_onset(x, fs, sync[1] + a)
            b = (t2 - t1) / (sync[1] - sync[0])
            msg += f", clock ratio {b:.6f} ({(b - 1) * 1e6:+.0f} ppm)"
            if abs(b - 1) > 2e-3:
                print("  warning: the end sync is far off; check the recording, drift correction disabled")
                b = 1.0
            a = t1 - b * sync[0]
        print(msg)
    else:
        a = float(offset)
    for r in rows:
        for k in ("start", "release", "end"):
            if r[k] is not None:
                r[k] = a + b * r[k]
        r["tight"] = True
    return rows


def analyze_rows(rows, verbose=True, matches=None):
    cache, out = {}, []
    for i, r in enumerate(rows):
        if r["file"] not in cache:
            cache = {r["file"]: load_audio(r["file"])}
        fs, x = cache[r["file"]]
        m = analyze_note(x, fs, r["midi"], r["start"], r["release"], r["end"],
                         match=matches[i] if matches else None, tight=r.get("tight", False))
        m["vel"] = r["vel"]
        m.pop("partials_detail", None)
        out.append(m)
        if verbose:
            print_row(i, m)
    return out


def print_header():
    print(f"{'#':>3} {'midi':>4} {'vel':>3} {'cents':>7} {'B':>9} {'T60 f0':>7} {'T60 3k':>7} "
          f"{'beat c':>6} {'strike':>6} {'damper':>6} {'duplex':>6}")


def print_row(i, m):
    g = lambda k, f: (f % m[k]) if k in m and m[k] == m[k] else "-"
    if "error" in m:
        print(f"{i:3d} {m['midi']:4d} {m.get('vel', 0):3d}  {m['error']}")
        return
    print(f"{i:3d} {m['midi']:4d} {m.get('vel', 0):3d} {g('cents', '%+7.2f'):>7} {g('B', '%9.2e'):>9} "
          f"{g('t60Fund', '%7.2f'):>7} {g('t60High', '%7.2f'):>7} {g('beatCents', '%6.2f'):>6} "
          f"{g('strikeRatio', '%6.3f'):>6} {g('damperT60', '%6.3f'):>6} {g('duplexRatio', '%6.2f'):>6}")


# ---- rendering the same notes --------------------------------------------

def find_renderer(explicit):
    if explicit:
        return explicit
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.normpath(os.path.join(here, "..", ".."))
    for b in ("build/release", "build/plugin", "build/debug"):
        p = os.path.join(root, b, "tools/render/aether-render")
        if os.path.exists(p):
            return p
    return shutil.which("aether-render") or sys.exit("aether-render not found; build it or pass --renderer")


def render_rows(renderer, rows, ref, outdir, instrument=None, params=None):
    """Renders each manifest note as AETHERHAMMER would play it; returns sim rows."""
    lines, sim = [], []
    for i, (r, m) in enumerate(zip(rows, ref)):
        on = 0.1
        hold = (m["release"] - m["onset"]) if m.get("release") else (m["end"] - m["onset"])
        length = on + ((m["end"] - m["onset"]) if m.get("end") else hold) + 0.05
        wav = os.path.join(outdir, f"n{i:04d}.wav")
        lines.append(f"= {wav} {length:.4f}")
        lines.append(f"{on:.4f} on {r['midi']} {r['vel']}")
        if m.get("release"):
            lines.append(f"{on + hold:.4f} off {r['midi']} 64")
        sim.append({"file": wav, "midi": r["midi"], "vel": r["vel"], "start": on,
                    "release": on + hold if m.get("release") else None, "end": length})
    batch = os.path.join(outdir, "batch.txt")
    with open(batch, "w") as f:
        f.write("\n".join(lines) + "\n")
    cmd = [renderer, "--batch", batch, "--param", "room_on=0"]
    for k, v in (params or {}).items():
        cmd += ["--param", f"{k}={v}"]
    if instrument:
        cmd += ["--instrument", instrument]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"aether-render failed: {r.stderr.strip()}")
    return sim


# ---- curves and smoothing ------------------------------------------------

def curve_at(curve, k):
    """Evaluate an override curve the way core/src/InstrumentFile.cpp does."""
    if isinstance(curve, (int, float)):
        return float(curve)
    op, pts = next(iter(curve.items()))
    keys = [p[0] for p in pts]
    vals = [p[1] for p in pts]
    if k <= keys[0]:
        return vals[0]
    if k >= keys[-1]:
        return vals[-1]
    j = int(np.searchsorted(keys, k))
    t = (k - keys[j - 1]) / (keys[j] - keys[j - 1])
    log = op == "scale" or (op == "set" and min(vals) > 0)
    if log:
        return float(np.exp(np.log(vals[j - 1]) + t * (np.log(vals[j]) - np.log(vals[j - 1]))))
    return vals[j - 1] + t * (vals[j] - vals[j - 1])


def smooth(keys, vals, half, step=3):
    """Robust local average over keys; returns anchors [[key, value], ...]."""
    keys, vals = np.asarray(keys, float), np.asarray(vals, float)
    if len(vals) == 0:
        return []
    med = np.median(vals)
    mad = np.median(np.abs(vals - med)) + 1e-9
    ok = np.abs(vals - med) < 6 * 1.4826 * mad if len(vals) >= 5 else np.ones(len(vals), bool)
    keys, vals = keys[ok], vals[ok]
    if half <= 0:
        out = {}
        for k, v in zip(keys, vals):
            out.setdefault(int(k), []).append(v)
        return [[k, float(np.median(v))] for k, v in sorted(out.items())]
    grid = list(range(int(keys.min()), int(keys.max()) + 1, step))
    if grid[-1] != int(keys.max()):
        grid.append(int(keys.max()))
    anchors = []
    for g in grid:
        d = np.abs(keys - g) / half
        w = np.where(d < 1, (1 - d ** 3) ** 3, 0.0)
        if w.sum() > 0.5:
            anchors.append([g, float((w * vals).sum() / w.sum())])
    return anchors


# field -> (measurement key, combine, smoothing half-width in keys)
FIELDS = {
    "B": ("B", "ratio", 6),
    # early decay of the fundamental: the vertical plane's losses, bridge
    # (with the board) and string together (split in apply: COUPLED). The
    # late stage (aftersound) is left to the decay subcommand: its level and
    # rate depend on three fields at once, and a render without a late stage
    # gives nothing to take a ratio of.
    "verticalLoss": ("t60Early", "ratio", 6),
    "t60At4k": ("t60High", "ratio", 9),
    "damperT60": ("damperT60", "ratio", 9),
    "strikeRatio": ("strikeRatio", "ratio", 9),
    "tuneCents": ("cents", "diff", 0),
}


# Fields whose correction outside the measured keys is the median over the
# measured keys, not the outermost key's: the strike point varies smoothly
# along the keyboard, and its per-key measure (comb notches in the partial
# levels) can lock onto the radiation's colouring of single partials. Held at
# the edge, one such key set the strike point of the whole treble.
HOLD_MEDIAN = {"strikeRatio"}


def corrections(ref, sim, state, fields=FIELDS):
    """Per-field anchors of the next correction, and a report.

    The measured quantity rarely moves 1:1 with the description value (the
    late decay depends on string losses and on the bridge, for example).
    After the first step, the sensitivity d log(measured) / d log(value) of
    each field is estimated from the previous step (median over keys, held
    within [0.2, 2]) and the correction is divided by it: a secant step.
    `state` carries the previous measurements and corrections between calls.
    """
    out, report = {}, {}
    d = [r["cents"] - s["cents"] for r, s in zip(ref, sim)
         if "cents" in r and "cents" in s and 36 <= r["midi"] - 21 <= 60]
    a4_offset = float(np.median(d)) if d else 0.0
    report["a4Offset"] = a4_offset
    for field, (mk, mode, half) in fields.items():
        meas, target = {}, {}
        for r, sm in zip(ref, sim):
            a, b = r.get(mk), sm.get(mk)
            if a is None or b is None or not (a == a and b == b):
                continue
            if field == "damperT60" and r["midi"] - 21 >= 70:
                continue  # damperless treble in the render
            if mode == "ratio":
                if a <= 0 or b <= 0:
                    continue
                a, b = np.log(a), np.log(b)
            else:
                a = a - a4_offset
            k = r["midi"] - 21
            meas.setdefault(k, []).append(b)
            target.setdefault(k, []).append(a)
        if not meas:
            continue
        keys = sorted(meas)
        m = {k: float(np.median(meas[k])) for k in keys}
        t = {k: float(np.median(target[k])) for k in keys}
        sens = 1.0
        prev = state.get(field)
        if prev and mode == "ratio":
            ss = [(m[k] - prev["m"][k]) / prev["c"][k] for k in keys
                  if k in prev["m"] and abs(prev["c"].get(k, 0.0)) > 0.02]
            if len(ss) >= 3:
                sens = float(np.clip(np.median(ss), 0.2, 2.0))
        raw = [float(np.clip((t[k] - m[k]) / sens, -0.5, 0.5)) if mode == "ratio" else t[k] - m[k] for k in keys]
        anchors = smooth(keys, raw, half)
        if field in HOLD_MEDIAN and anchors:
            med = float(np.median(raw))
            if anchors[0][0] > 0:
                anchors = [[0, med], [max(0, anchors[0][0] - 1), med]] + anchors
            if anchors[-1][0] < 87:
                anchors = anchors + [[min(87, anchors[-1][0] + 1), med], [87, med]]
            anchors = [a for i, a in enumerate(anchors) if i == 0 or a[0] != anchors[i - 1][0]]
        applied = {k: curve_at({"add": anchors}, k) if anchors else 0.0 for k in keys}
        state[field] = {"m": m, "c": applied}
        if mode == "ratio":
            anchors = [[k, float(np.exp(v))] for k, v in anchors]
        out[field] = (mode, anchors)
        resid = np.median([t[k] - m[k] for k in keys])
        report[field] = {"keys": len(keys), "median": float(np.exp(resid)) if mode == "ratio" else float(resid),
                         "sensitivity": sens}
    return out, report


# pseudo-fields that move several description fields by the same ratio
# (each by ratio ** share)
COUPLED = {"verticalLoss": (("bridgeImpedance", 0.5), ("t60Fund", 0.5))}


def apply_corrections(doc, corr):
    """Fold corrections into an override document (scale curves multiply, add curves add)."""
    corr = dict(corr)
    for pseudo, parts in COUPLED.items():
        if pseudo in corr:
            mode, anchors = corr.pop(pseudo)
            for f, share in parts:
                part = [[k, float(v ** share)] for k, v in anchors]
                if f in corr:   # two pseudo-fields move it: combine the curves
                    prev = {"scale": corr[f][1]}
                    keys = sorted({a[0] for a in part} | {a[0] for a in corr[f][1]})
                    part = [[k, curve_at(prev, k) * curve_at({"scale": part}, k)] for k in keys]
                corr[f] = (mode, part)
    doc = json.loads(json.dumps(doc or {}))
    keys = doc.setdefault("keys", {})
    for field, (mode, anchors) in corr.items():
        if not anchors:
            continue
        old = keys.get(field)
        new_pts = sorted(set([a[0] for a in anchors] + ([p[0] for p in next(iter(old.values()))]
                                                         if isinstance(old, dict) else [])))
        corr_curve = {"scale" if mode == "ratio" else "add": anchors}
        if mode == "ratio":
            if old is None:
                keys[field] = {"scale": [[k, curve_at(corr_curve, k)] for k in new_pts]}
            else:
                op = "set" if isinstance(old, (int, float)) else next(iter(old))
                keys[field] = {op: [[k, curve_at(old, k) * curve_at(corr_curve, k)] for k in new_pts]}
        else:
            if old is None:
                keys[field] = {"add": [[k, curve_at(corr_curve, k)] for k in new_pts]}
            else:
                op = "set" if isinstance(old, (int, float)) else next(iter(old))
                keys[field] = {op: [[k, curve_at(old, k) + curve_at(corr_curve, k)] for k in new_pts]}
        for p in keys[field][next(iter(keys[field]))]:
            p[1] = float(f"{p[1]:.6g}")
    return doc


# ---- hammers ---------------------------------------------------------------
#
# The velocity section of the calibration MIDI plays a few keys at 8 velocities
# each. Per key, the hammer's stiffness (forceAt1mm, as a factor), exponent
# (p, as an offset) and mass (as a factor) are fitted so that the render
# reproduces how the fundamental's level and the attack's brightness change
# with velocity, and the shape of the attack's partial spectrum: the
# strongest partial in each third octave from f0 to 12.7 kHz in the first
# 100 ms, with the mean level removed. The velocity curve parameter is shared
# by all keys. Absolute level is left out: it also depends on microphones and
# radiation. The partial spectrum is what a too stiff hammer changes most
# (the attack sounds plucked, like a harpsichord); level and brightness
# shapes alone leave the stiffness free by a factor of 30. Where the
# reference has nothing above its noise floor, only a render that is louder
# counts. Bands below 250 Hz are shown but not fitted: there the board's
# modal low band sets the level.
#
# Where the fundamental is at 250 Hz or above, the absolute brightness (the
# partials above the fundamental against the fundamental) is fitted as well.
# One band of the envelope cannot hold the fundamental: with the median
# removed and the error clipped, a treble key whose fundamental sits 20 dB
# under its partials costs little, and stiffness and exponent alone cannot
# lower partial 2 without widening the dynamics. In the treble the contact
# time decides it (partial 2 falls into the pulse's first spectral zero once
# the contact lasts about a period), and the contact time scales with the
# hammer's mass: hence mass as the third parameter.

ENV_BANDS = 31.5 * 2.0 ** (np.arange(27) / 3.0)   # third octaves, 31.5 Hz .. 12.7 kHz


def brightness(x, fs, fn, t0, length):
    """Energy from max(1.5 f0, 300 Hz) to 12 kHz against the energy below
    that edge (down to 0.8 f0), in [t0, t0 + length] (dB)."""
    f, db = spectrum(x, fs, t0, length)
    if f is None:
        return np.nan
    pw = 10 ** (db / 10)
    edge = max(1.5 * fn, 300.0)                     # bass: the lowest partials together
    hi = pw[(f >= edge) & (f <= min(12000.0, 0.45 * fs))].sum()
    lo = pw[(f >= 0.8 * fn) & (f < edge)].sum()
    return float(10 * np.log10((hi + 1e-30) / (lo + 1e-30)))


def partial_envelope(x, fs, f0, B, t0, length=0.1):
    """Strongest partial per third octave (ENV_BANDS) in [t0, t0 + length]
    (dB; nan where no partial f0 n sqrt((1 + B n^2) / (1 + B)) falls in the band)."""
    out = np.full(len(ENV_BANDS), np.nan)
    f, db = spectrum(x, fs, t0, length)
    if f is None:
        return out
    fmax = min(13000.0, 0.45 * fs)
    fn = stiff(f0, B, np.arange(1, int(fmax / f0) + 2))
    fn = fn[fn < fmax]
    mask = np.zeros(len(f), bool)
    pad = 2 * (f[1] - f[0])
    lo = np.searchsorted(f, fn * 0.97 - pad)
    hi = np.searchsorted(f, fn * 1.03 + pad)
    for a, b in zip(lo, hi):
        mask[a:b] = True
    for i, c in enumerate(ENV_BANDS):
        sel = mask & (f >= c * 2 ** (-1 / 6)) & (f < c * 2 ** (1 / 6))
        if sel.any():
            out[i] = db[sel].max()
    return out


def attack_features(x, fs, midi, t_on, f0=None, B=0.0):
    """Level of the fundamental 50-350 ms after the onset (dB), attack
    brightness (first 100 ms, dB), then the partial envelope of the first
    100 ms (ENV_BANDS; f0 and B locate the partials, default: equal temperament)."""
    fn = midi_hz(midi)
    f, db = spectrum(x, fs, t_on + 0.05, 0.3)
    if f is None:
        return np.full(2 + len(ENV_BANDS), np.nan)
    sel = (f > fn * 0.95) & (f < fn * 1.06)          # stretch tuning reaches +40 cents
    level = float(db[sel].max())
    bright = brightness(x, fs, fn, t_on, 0.1)
    env = partial_envelope(x, fs, f0 or fn, B, t_on)
    return np.concatenate([[level, bright], env])


def velocity_groups(rows):
    """{midi: [(vel, row index), ...]} for keys played at 4 or more velocities."""
    g = {}
    for i, r in enumerate(rows):
        g.setdefault(r["midi"], []).append((r["vel"], i))
    return {k: sorted(v) for k, v in g.items() if len({a for a, _ in v}) >= 4}


HAMMER_PRIOR = 0.02   # cost per squared log2 stiffness or mass factor (keeps them off the bounds)
HAMMER_MASS = (-1.0, 1.5)   # bounds of the log2 mass factor
ENV_FLOOR = 60.0      # dB below the reference's strongest partial: its noise floor
ENV_CLIP = 15.0       # dB; one band cannot dominate
ENV_LO = 250.0        # Hz; below, the board's low band sets the level, not the hammer


def envelope_cost(re, se):
    """Mean squared shape error of the partial envelopes (units of 4 dB),
    over velocities; the median difference is removed per velocity."""
    cs = []
    for r, s in zip(re, se):
        ok = ~(np.isnan(r) | np.isnan(s)) & (ENV_BANDS >= ENV_LO)
        if ok.sum() < 2:
            continue
        d = s[ok] - r[ok]
        d = d - np.median(d)
        d = np.where(r[ok] < r[ok].max() - ENV_FLOOR, np.maximum(d, 0.0), d)
        cs.append(np.mean((np.clip(d, -ENV_CLIP, ENV_CLIP) / 4.0) ** 2))
    return float(np.mean(cs)) if cs else 0.0


def hammer_cost(ref, sim, w_bright, w_env=1.0, w_abs=0.0):
    """Per-key cost: shape of level and brightness over velocity (means
    removed), the shape of the attack's partial envelope and, for keys whose
    fundamental is at ENV_LO or above, the absolute brightness."""
    out = {}
    for k in ref:
        rl, rb = ref[k][:, 0], ref[k][:, 1]
        sl, sb = sim[k][:, 0], sim[k][:, 1]
        ok = ~(np.isnan(rl) | np.isnan(sl))
        if ok.sum() < 3:
            out[k] = np.inf
            continue
        dl = (sl[ok] - sl[ok].mean()) - (rl[ok] - rl[ok].mean())
        db = (sb[ok] - sb[ok].mean()) - (rb[ok] - rb[ok].mean())
        c = np.mean((dl / 2.0) ** 2) + w_bright * np.mean((db / 3.0) ** 2)
        if w_env:
            c += w_env * envelope_cost(ref[k][:, 2:], sim[k][:, 2:])
        okb = ~(np.isnan(rb) | np.isnan(sb))
        if w_abs and midi_hz(k) >= ENV_LO and okb.any():
            c += w_abs * np.mean((np.clip(sb[okb] - rb[okb], -ENV_CLIP, ENV_CLIP) / 3.0) ** 2)
        out[k] = float(c)
    return out


def hammer_doc(base, state):
    """base override with per-key hammer factors folded in."""
    keys = sorted(state)
    corr = {"hammer.forceAt1mm": ("ratio", [[k - 21, float(2.0 ** state[k][0])] for k in keys]),
            "hammer.p": ("diff", [[k - 21, float(state[k][1])] for k in keys])}
    if any(len(state[k]) > 2 and state[k][2] != 0.0 for k in keys):
        corr["hammer.mass"] = ("ratio", [[k - 21, float(2.0 ** state[k][2])] for k in keys])
    return apply_corrections(base, corr)


def render_hammers(renderer, groups, doc, gamma, workdir, tag, partials=None):
    inst = os.path.join(workdir, f"{tag}.json")
    with open(inst, "w") as f:
        json.dump(doc, f)
    lines, files = [], {}
    for k, vs in groups.items():
        for v, _ in vs:
            wav = os.path.join(workdir, f"{tag}_{k}_{v}.wav")
            lines += [f"= {wav} 0.9", f"0.1 on {k} {v}", f"0.8 off {k} 64"]
            files[(k, v)] = wav
    batch = os.path.join(workdir, f"{tag}.txt")
    with open(batch, "w") as f:
        f.write("\n".join(lines) + "\n")
    r = subprocess.run([renderer, "--batch", batch, "--instrument", inst, "--param", "room_on=0",
                        "--param", f"vel_curve={gamma:.4f}"], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"aether-render failed: {r.stderr.strip()}")
    feats = {}
    for k, vs in groups.items():
        a = []
        for v, _ in vs:
            fs, x = load_audio(files[(k, v)])
            a.append(attack_features(x, fs, k, find_onset(x, fs, 0.1), *(partials or {}).get(k, (None, 0.0))))
            os.remove(files[(k, v)])
        feats[k] = np.array(a)
    return feats


def fit_hammers(groups, ref, renderer, base, workdir, w_bright=0.5, sweeps=8, gamma0=1.0, verbose=True,
                w_env=1.0, partials=None, fit_gamma=True, w_abs=0.0, fit_mass=True):
    """Lockstep pattern search: every key moves its own (log2 stiffness factor,
    exponent offset, log2 mass factor); each render evaluates one trial point
    for all keys at once. The velocity curve is tried after each sweep. A weak
    prior pulls the stiffness and mass factors towards 1 (stiffness, exponent
    and mass partly trade off)."""
    state = {k: [0.0, 0.0, 0.0] for k in groups}
    step = {k: [1.0, 0.4, 0.5 if fit_mass else 0.0] for k in groups}
    p0 = {k: curve_at({"set": [[0, 2.4], [39, 2.8], [87, 3.2]]}, k - 21) for k in groups}
    gamma, n = gamma0, [0]

    def run(st, g):
        n[0] += 1
        sim = render_hammers(renderer, groups, hammer_doc(base, st), g, workdir, f"h{n[0]:03d}", partials)
        c = hammer_cost(ref, sim, w_bright, w_env, w_abs)
        return {k: c[k] + HAMMER_PRIOR * (st[k][0] ** 2 + st[k][2] ** 2) for k in c}, sim

    cost, sim = run(state, gamma)
    if verbose:
        print(f"start: cost {sum(cost.values()):.2f}  " + "  ".join(f"{k}:{c:.1f}" for k, c in cost.items()))
    for sweep in range(sweeps):
        moved = set()
        for d in range(6 if fit_mass else 4):
            trial = {}
            for k in groups:
                u, dp, um = state[k]
                su, sp, sm = step[k]
                u, dp, um = [(u + su, dp, um), (u - su, dp, um), (u, dp + sp, um), (u, dp - sp, um),
                             (u, dp, um + sm), (u, dp, um - sm)][d]
                u = float(np.clip(u, -2.0, 5.0))
                dp = float(np.clip(dp, 1.6 - p0[k], 4.5 - p0[k]))
                um = float(np.clip(um, *HAMMER_MASS))
                trial[k] = [u, dp, um]
            c, s_ = run(trial, gamma)
            for k in groups:
                if c[k] < cost[k]:
                    state[k], cost[k], sim[k] = trial[k], c[k], s_[k]
                    moved.add(k)
        for k in groups:
            if k not in moved:
                step[k] = [s / 2 for s in step[k]]
        best_g = None
        for g in ((gamma * 0.85, gamma / 0.85) if fit_gamma else ()):
            g = float(np.clip(g, 0.3, 3.0))
            c, s_ = run(state, g)
            if sum(c.values()) < sum(cost.values()) - 1e-9 and (best_g is None or sum(c.values()) < best_g[1]):
                best_g = (g, sum(c.values()), c, s_)
        if best_g:
            gamma, cost, sim = best_g[0], best_g[2], best_g[3]
        if verbose:
            print(f"sweep {sweep + 1}: cost {sum(cost.values()):.2f}, vel_curve {gamma:.3f}  "
                  + "  ".join(f"{k}:{c:.1f}" for k, c in cost.items()))
    return state, gamma, cost, sim


def print_hammer_table(groups, ref, sim, state):
    print(f"\n{'key':>4}   attack's partial envelope, render - reference (dB, median removed, mean over velocities)")
    print("  Hz   " + " ".join(f"{c:5.0f}" if c < 1000 else f"{c / 1000:4.1f}k" for c in ENV_BANDS))
    for k, vs in groups.items():
        d = sim[k][:, 2:] - ref[k][:, 2:]
        d = d - np.nanmedian(d, axis=1, keepdims=True)
        m = np.array([np.nanmean(c) if np.isfinite(c).any() else np.nan for c in d.T])
        print(f"{k:4d}   " + " ".join("     " if np.isnan(v) else f"{v:+5.0f}" for v in m))
    print(f"{'key':>4}   attack brightness, dB (reference / render; includes microphone and radiation colour)")
    for k, vs in groups.items():
        print(f"{k:4d}   " + " ".join(f"{a:+5.1f}/{b:+5.1f}" for a, b in zip(ref[k][:, 1], sim[k][:, 1])))
    print(f"\n{'key':>4} {'stiff x':>7} {'p +':>5} {'mass x':>6}   level over velocity, dB from the mean "
          "(reference / render)")
    for k, vs in groups.items():
        rl, sl = ref[k][:, 0], sim[k][:, 0]
        print(f"{k:4d} {2 ** state[k][0]:7.2f} {state[k][1]:+5.2f} {2 ** state[k][2]:6.2f}   "
              + " ".join(f"{a - np.nanmean(rl):+5.1f}/{b - np.nanmean(sl):+5.1f}" for a, b in zip(rl, sl)))
    print(f"{'':26s}   brightness over velocity, dB from the mean (reference / render)")
    for k, vs in groups.items():
        rb, sb = ref[k][:, 1], sim[k][:, 1]
        print(f"{k:4d} {'':20s}   " + " ".join(f"{a - np.nanmean(rb):+5.1f}/{b - np.nanmean(sb):+5.1f}"
                                             for a, b in zip(rb, sb)))


# ---- decay -----------------------------------------------------------------
#
# The ring section holds each key for several seconds. A piano's fundamental
# decays in two stages: fast while the vertical plane drains into the bridge,
# then slowly (aftersound) from the horizontal plane and from the unison's
# antisymmetric motion, which hardly moves the bridge. Per key, four factors
# are fitted so that the render's envelope of the fundamental follows the
# reference over the whole hold: bridgeImpedance (the early drain), hHammer
# (the horizontal plane's share of the blow: the aftersound's level),
# hBridgeRatio (the horizontal plane's own bridge drain) and t60Fund (the
# string's internal loss, the only drain of the antisymmetric motion). The
# ratio step of fit cannot do this: early and late decay each depend on all
# four, and where the render has no late stage there is nothing to measure.
# Neighbouring keys may need different factors (the beat pattern of each
# chorus depends on its own detuning), but not wildly different ones: a weak
# penalty on the log2 steps between neighbouring fitted keys keeps a key from
# chasing its beat phase with implausible values.

# field, first step and bounds of its log2 factor
DECAY_FIELDS = (("bridgeImpedance", 0.5, -2.5, 2.5),
                ("hHammer", 1.0, -4.0, 4.0),
                ("hBridgeRatio", 1.0, -3.0, 3.0),
                ("t60Fund", 1.0, -4.0, 2.0))
DECAY_FRAMES = (0.25, 0.1)     # frame length (s); the short one for fast treble decays
DECAY_SMOOTHNESS = 0.05        # penalty per squared log2 step to a neighbouring key


def decay_features(x, fs, midi, t_on, hold, frame=None):
    """Envelope of the fundamental in frames (mean energy, dB against the peak
    of the first 150 ms) from one frame after the onset to the end of the
    hold, the noise floor at that frequency before the onset on the same
    scale, and the frame length: 0.25 s, or 0.1 s if the longer frames leave
    fewer than 8 usable ones (frame given: use it)."""
    fn = midi_hz(midi)
    f, db = spectrum(x, fs, t_on + 0.3, min(1.0, hold - 0.4))
    if f is None:
        return None
    sel = (f > fn * 0.95) & (f < fn * 1.06)          # stretch tuning reaches +40 cents
    f1 = float(f[sel][np.argmax(db[sel])])
    tt, e = heterodyne_env(x, fs, f1, max(0.0, t_on - 0.6), t_on + hold, float(np.clip(0.3 * f1, 4.0, 40.0)))
    if tt is None:
        return None
    peak = e[(tt >= t_on) & (tt < t_on + 0.15)].max()
    pre = tt < t_on - 0.03
    floor = float(np.median(e[pre])) - peak if pre.sum() >= 20 else -200.0
    p = 10 ** ((e - peak) / 10)
    for fr in ((frame,) if frame else DECAY_FRAMES):
        env = []
        for c in np.arange(fr, hold - fr / 2, fr):
            w = (tt >= t_on + c - fr / 2) & (tt < t_on + c + fr / 2)
            env.append(10 * np.log10(p[w].mean() + 1e-30))
        env = np.array(env)
        if frame or usable_frames(env, floor).sum() >= 8:
            break
    return env, floor, fr


def usable_frames(env, floor):
    """Frames where the reference is 10 dB above its floor and within 60 dB of
    its peak, up to the first frame that is not."""
    return np.cumprod((env > floor + 10) & (env > -60)).astype(bool)


def decay_cost(ref, sim):
    """Per-key mean square of the envelope difference in units of 2 dB over
    the reference's usable frames."""
    out = {}
    for k, (re_, floor, _) in ref.items():
        if sim.get(k) is None:
            out[k] = np.inf
            continue
        se = sim[k][0]
        n = min(len(re_), len(se))
        ok = usable_frames(re_[:n], floor)
        if ok.sum() < 4:
            out[k] = np.inf
            continue
        d = np.maximum(se[:n][ok], floor) - re_[:n][ok]
        out[k] = float(np.mean((d / 2.0) ** 2))
    return out


def decay_doc(base, state):
    """base override with the per-key decay factors folded in."""
    keys = sorted(state)
    return apply_corrections(base, {f: ("ratio", [[k - 21, float(2.0 ** state[k][i])] for k in keys])
                                    for i, (f, *_) in enumerate(DECAY_FIELDS)})


def run_batches(renderer, chunks, inst, params, workdir, tag):
    """Renders batch files in parallel processes (one per chunk of lines)."""
    procs = []
    for j, lines in enumerate(chunks):
        if not lines:
            continue
        batch = os.path.join(workdir, f"{tag}_{j}.txt")
        with open(batch, "w") as f:
            f.write("\n".join(lines) + "\n")
        cmd = [renderer, "--batch", batch, "--instrument", inst, "--param", "room_on=0"]
        for k, v in (params or {}).items():
            cmd += ["--param", f"{k}={v}"]
        procs.append(subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True))
    for pr in procs:
        err = pr.communicate()[1]
        if pr.returncode:
            sys.exit(f"aether-render failed: {err.strip()}")


def render_decays(renderer, notes, doc, workdir, tag, params=None, jobs=None, frames=None):
    """notes: {midi: (vel, hold)} -> {midi: decay_features of the render}
    (frames: {midi: frame length}, normally the reference's)."""
    inst = os.path.join(workdir, f"{tag}.json")
    with open(inst, "w") as f:
        json.dump(doc, f)
    jobs = jobs or os.cpu_count() or 1
    chunks, files = [[] for _ in range(jobs)], {}
    # longest first, dealt round-robin: the chunks take about the same time
    for j, (k, (v, hold)) in enumerate(sorted(notes.items(), key=lambda kv: -kv[1][1])):
        wav = os.path.join(workdir, f"{tag}_{k}.wav")
        chunks[j % jobs] += [f"= {wav} {0.1 + hold + 0.05:.3f}", f"0.1 on {k} {v}"]
        files[k] = wav
    run_batches(renderer, chunks, inst, params, workdir, tag)
    out = {}
    for k, (v, hold) in notes.items():
        fs, x = load_audio(files[k])
        out[k] = decay_features(x, fs, k, find_onset(x, fs, 0.1), hold, (frames or {}).get(k))
        os.remove(files[k])
    return out


def decay_penalty(state, keys, k, x):
    """Smoothness penalty of key k at factors x against its fitted neighbours."""
    j = keys.index(k)
    nb = [keys[i] for i in (j - 1, j + 1) if 0 <= i < len(keys)]
    return DECAY_SMOOTHNESS * sum((a - b) ** 2 for n in nb for a, b in zip(x, state[n])) / max(1, len(nb))


def fit_decays(notes, ref, renderer, base, workdir, sweeps=8, params=None, verbose=True):
    """Lockstep pattern search, as in fit_hammers: every key moves its own
    log2 factors, one render per trial direction for all keys at once."""
    nf = len(DECAY_FIELDS)
    # keys whose reference decays too fast for 4 frames are left out: they
    # take the factors of the nearest fitted key
    fitted = sorted(k for k in ref if usable_frames(*ref[k][:2]).sum() >= 4)
    state = {k: [0.0] * nf for k in fitted}
    step = {k: [d[1] for d in DECAY_FIELDS] for k in fitted}
    frames = {k: ref[k][2] for k in ref}
    n = [0]

    def run(st):
        n[0] += 1
        sim = render_decays(renderer, {k: notes[k] for k in st}, decay_doc(base, st), workdir,
                            f"d{n[0]:03d}", params, frames=frames)
        return decay_cost(ref, sim), sim

    def total(env_cost, st):
        return {k: env_cost[k] + decay_penalty(st, fitted, k, st[k]) for k in fitted}

    def show(label, env_cost):
        print(f"{label}: envelope {sum(env_cost[k] for k in fitted):.1f}, penalty "
              f"{sum(decay_penalty(state, fitted, k, state[k]) for k in fitted):.1f}  "
              + "  ".join(f"{k}:{env_cost[k]:.1f}" for k in fitted), flush=True)

    env, sim = run(state)
    cost = total(env, state)
    if verbose:
        show("start", env)
    for sweep in range(sweeps):
        moved = set()
        for d in range(2 * nf):
            i, sign = d // 2, (1, -1)[d % 2]
            trial = {}
            for k in fitted:
                t = list(state[k])
                t[i] = float(np.clip(t[i] + sign * step[k][i], DECAY_FIELDS[i][2], DECAY_FIELDS[i][3]))
                trial[k] = t
            c, s_ = run(trial)
            for k in fitted:
                ck = c[k] + decay_penalty(state, fitted, k, trial[k])
                if ck < cost[k]:
                    state[k], env[k], sim[k] = trial[k], c[k], s_[k]
                    moved.add(k)
            cost = total(env, state)     # neighbours may have moved
        for k in fitted:
            if k not in moved:
                step[k] = [s / 2 for s in step[k]]
        if verbose:
            show(f"sweep {sweep + 1}", env)
    return state, env, sim


def smooth_decays(state, half=4):
    """Robust local average of each log2 factor across keys."""
    keys = sorted(state)
    out = {k: list(state[k]) for k in keys}
    for i in range(len(DECAY_FIELDS)):
        anchors = smooth(keys, [state[k][i] for k in keys], half, step=1)
        for k in keys:
            out[k][i] = curve_at({"add": anchors}, k) if anchors else state[k][i]
    return out


def print_decay_table(ref, sim, state):
    times = [0.5, 1, 2, 3, 4, 6, 8]
    print(f"\n{'key':>4} " + " ".join(f"{f[:8]:>8}" for f, *_ in DECAY_FIELDS)
          + "   fundamental, dB at " + " ".join(f"{t:g}" for t in times) + " s (reference / render)")
    for k in sorted(state):
        re_, floor, fr = ref[k]
        se = sim[k][0] if sim.get(k) is not None else np.full(len(re_), np.nan)
        cells = []
        for t in times:
            j = int(round(t / fr)) - 1
            if j < min(len(re_), len(se)) and re_[j] > floor + 10:
                cells.append(f"{re_[j]:5.1f}/{se[j]:5.1f}")
        print(f"{k:4d} " + " ".join(f"{2 ** v:8.3f}" for v in state[k]) + "   " + " ".join(cells))


# ---- subcommands ---------------------------------------------------------

def cmd_scan(args):
    files = []
    for root, _, names in os.walk(args.dir):
        for n in sorted(names):
            if os.path.splitext(n)[1].lower() in (".wav", ".aif", ".aiff", ".aifc"):
                files.append(os.path.join(root, n))
    rows = []
    for fpath in files:
        name = os.path.basename(fpath)
        midi, vel = parse_note(name), parse_dyn(name)
        if "rel" in name.lower() and args.skip_release:
            continue
        fs, x = load_audio(fpath)
        e, hop = env_db(x, fs, 0.01)
        thr = e.max() - args.gap_db
        # segments: runs above the threshold separated by >= 0.3 s below it
        active = e > thr
        segs, i = [], 0
        while i < len(active):
            if active[i]:
                j = i
                quiet = 0
                while j < len(active) and quiet < int(0.3 / 0.01):
                    quiet = quiet + 1 if not active[j] else 0
                    j += 1
                segs.append((i * hop / fs, (j - quiet) * hop / fs))
                i = j
            else:
                i += 1
        segs = [s for s in segs if s[1] - s[0] > 0.3]
        for k, (a, b) in enumerate(segs):
            m = midi
            if len(segs) > 1 or m is None:
                m = estimate_pitch(x, fs, a, b) or m
            if m is None:
                print(f"  {name}: no pitch, skipped")
                continue
            end = segs[k + 1][0] - 0.05 if k + 1 < len(segs) else len(x) / fs
            rows.append({"file": os.path.relpath(fpath, os.path.dirname(os.path.abspath(args.out))),
                         "midi": m, "vel": vel or "", "dyn": "" if vel else "mf",
                         "start": f"{max(0.0, a - 0.05):.3f}", "release": "", "end": f"{end:.3f}"})
    with open(args.out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["file", "midi", "vel", "dyn", "start", "release", "end"])
        w.writeheader()
        w.writerows(rows)
    print(f"{len(rows)} notes from {len(files)} files -> {args.out}; check midi, vel and release by hand")


def estimate_pitch(x, fs, a, b):
    freqs, db = spectrum(x, fs, a + 0.05, min(0.6, b - a - 0.05))
    if freqs is None:
        return None
    db = db - np.median(db)
    best = None
    for m in range(21, 109):
        f0 = midi_hz(m)
        s = 0.0
        for n in range(1, 9):
            fn = stiff(f0, 3e-4, n)
            if fn > 0.45 * fs:
                break
            _, lv = pick_peak(freqs, db, fn * 0.98, fn * 1.02)
            s += max(lv or 0.0, 0.0) / n ** 0.5
        if best is None or s > best[0]:
            best = (s, m)
    return best[1] if best else None


def cmd_analyze(args):
    rows = load_manifest(args.manifest, args.audio, args.offset, args.sections)
    print_header()
    res = analyze_rows(rows)
    if args.out:
        with open(args.out, "w") as f:
            json.dump(res, f, indent=1, default=float)


def fit(rows, ref, renderer, base_doc, iterations, params, workdir, verbose=True, fields=FIELDS):
    doc = json.loads(json.dumps(base_doc or {}))
    history, state = [], {}
    for it in range(iterations):
        inst = os.path.join(workdir, f"instrument_{it}.json")
        with open(inst, "w") as f:
            json.dump(doc, f, indent=1)
        simdir = os.path.join(workdir, f"sim_{it}")
        os.makedirs(simdir, exist_ok=True)
        sim_rows = render_rows(renderer, rows, ref, simdir, inst, params)
        sim = analyze_rows(sim_rows, verbose=False, matches=ref)
        corr, rep = corrections(ref, sim, state, fields)
        if verbose:
            print(f"\niteration {it + 1}: reference / render before this step")
            for k, v in rep.items():
                if k == "a4Offset":
                    print(f"  global pitch offset {v:+.2f} cents (A4 = {440 * 2 ** (v / 1200):.2f} Hz)")
                else:
                    unit = " cents" if FIELDS[k][1] == "diff" else "x"
                    print(f"  {k:12s} {v['keys']:3d} keys, median {v['median']:.3f}{unit}, "
                          f"sensitivity {v['sensitivity']:.2f}")
        missing = [f for f in fields if f not in rep]
        if verbose and missing:
            print(f"  not measured (kept as they are): {', '.join(missing)}")
        history.append(rep)
        doc = apply_corrections(doc, corr)
    return doc, history


def cmd_fit(args):
    rows = load_manifest(args.manifest, args.audio, args.offset, args.sections)
    print("reference:")
    print_header()
    ref = analyze_rows(rows)
    base = {}
    if args.instrument:
        with open(args.instrument) as f:
            base = json.load(f)
    work = os.path.abspath(args.workdir or tempfile.mkdtemp(prefix="aether-measure-"))
    try:
        fields = FIELDS
        if args.fields:
            names = args.fields.split(",")
            bad = [f for f in names if f not in FIELDS]
            if bad:
                sys.exit(f"unknown fields {', '.join(bad)}; choose from {', '.join(FIELDS)}")
            fields = {f: FIELDS[f] for f in names}
        doc, hist = fit(rows, ref, find_renderer(args.renderer), base, args.iterations, {}, work, fields=fields)
        doc.setdefault("name", "Fitted to " + os.path.basename(args.manifest))
        doc["source"] = f"measure.py fit, {len(rows)} notes, {args.iterations} iterations"
        a4 = 440 * 2 ** (hist[0].get("a4Offset", 0.0) / 1200)
        with open(args.out, "w") as f:
            json.dump(doc, f, indent=1)
        print(f"\nwrote {args.out}; reference A4 = {a4:.2f} Hz (set the tuning_a4 parameter)")
    finally:
        if not args.workdir:
            shutil.rmtree(work, ignore_errors=True)


def cmd_hammers(args):
    rows = load_manifest(args.manifest, args.audio, args.offset, args.sections or "velocity")
    groups = velocity_groups(rows)
    if not groups:
        sys.exit("no key is played at 4 or more velocities in these rows")
    base = {}
    if args.instrument:
        with open(args.instrument) as f:
            base = json.load(f)
    renderer = find_renderer(args.renderer)
    work = os.path.abspath(args.workdir or tempfile.mkdtemp(prefix="aether-hammers-"))
    os.makedirs(work, exist_ok=True)
    # partial frequencies of the model (fitted to the reference before)
    inst, dump = os.path.join(work, "base.json"), os.path.join(work, "dump.json")
    with open(inst, "w") as f:
        json.dump(base, f)
    subprocess.run([renderer, "--instrument", inst, "--dump-json", dump], check=True, capture_output=True)
    with open(dump) as f:
        partials = {e["midi"]: (e["f0"], e["B"]) for e in json.load(f)["keys"] if e["midi"] in groups}
    cache, ref = {}, {}
    for k, vs in groups.items():
        a = []
        for v, i in vs:
            r = rows[i]
            if r["file"] not in cache:
                cache = {r["file"]: load_audio(r["file"])}
            fs, x = cache[r["file"]]
            a.append(attack_features(x, fs, k, find_onset(x, fs, r["start"], r.get("tight", False)), *partials[k]))
        ref[k] = np.array(a)
    print(f"{len(groups)} keys: " + ", ".join(f"{k} ({len(v)} velocities)" for k, v in groups.items()))
    try:
        state, gamma, cost, sim = fit_hammers(groups, ref, renderer, base, work,
                                              args.bright_weight, args.sweeps, args.vel_curve,
                                              w_env=args.env_weight, partials=partials,
                                              fit_gamma=not args.keep_vel_curve, w_abs=args.abs_weight,
                                              fit_mass=not args.keep_mass)
        print_hammer_table(groups, ref, sim, state)
        doc = hammer_doc(base, state)
        doc.setdefault("name", "Fitted to " + os.path.basename(args.manifest))
        doc["comment"] = (f"hammers fitted with vel_curve = {gamma:.3f}; set that parameter. "
                          + doc.get("comment", ""))
        with open(args.out, "w") as f:
            json.dump(doc, f, indent=1)
        print(f"\nwrote {args.out}; set the vel_curve parameter to {gamma:.3f}")
    finally:
        if not args.workdir:
            shutil.rmtree(work, ignore_errors=True)


def decay_reference(rows):
    """{midi: (vel, hold)} and {midi: decay_features} of the held notes
    (1.5 s or longer, first row per key)."""
    notes, ref, cache = {}, {}, {}
    for r in rows:
        if r["file"] not in cache:
            cache = {r["file"]: load_audio(r["file"])}
        fs, x = cache[r["file"]]
        t_on = find_onset(x, fs, r["start"], r.get("tight", False))
        stop = r["release"] if r.get("release") else r["end"]
        hold = stop - t_on - 0.05
        if hold < 1.5 or r["midi"] in ref:
            continue
        f = decay_features(x, fs, r["midi"], t_on, hold)
        if f is None:
            continue
        notes[r["midi"]], ref[r["midi"]] = (r["vel"], hold), f
    return notes, ref


def decay_fit(rows, renderer, base, work, sweeps, smooth_keys, verbose=True):
    """decay_reference + fit_decays + smoothing; returns (doc, cost, ref, sim)."""
    notes, ref = decay_reference(rows)
    if not ref:
        sys.exit("no held notes (1.5 s or longer) in these rows")
    if verbose:
        print(f"{len(ref)} keys: " + ", ".join(f"{k} ({notes[k][1]:.1f} s)" for k in sorted(ref)))
    state, cost, sim = fit_decays(notes, ref, renderer, base, work, sweeps, verbose=verbose)
    if smooth_keys > 0:
        state = smooth_decays(state, smooth_keys)
        sim = render_decays(renderer, notes, decay_doc(base, state), work, "smoothed",
                            frames={k: ref[k][2] for k in ref})
        cost = decay_cost(ref, sim)
        if verbose:
            print(f"smoothed over +-{smooth_keys} keys: cost "
                  f"{sum(c for c in cost.values() if np.isfinite(c)):.1f}")
    if verbose:
        print_decay_table(ref, sim, state)
    return decay_doc(base, state), cost, ref, sim


def cmd_decay(args):
    rows = load_manifest(args.manifest, args.audio, args.offset, args.sections or "ring")
    base = {}
    if args.instrument:
        with open(args.instrument) as f:
            base = json.load(f)
    work = os.path.abspath(args.workdir or tempfile.mkdtemp(prefix="aether-decay-"))
    os.makedirs(work, exist_ok=True)
    try:
        doc, cost, ref, sim = decay_fit(rows, find_renderer(args.renderer), base, work, args.sweeps, args.smooth)
        doc.setdefault("name", "Fitted to " + os.path.basename(args.manifest))
        with open(args.out, "w") as f:
            json.dump(doc, f, indent=1)
        print(f"\nwrote {args.out}")
    finally:
        if not args.workdir:
            shutil.rmtree(work, ignore_errors=True)


def cmd_selftest(args):
    renderer = find_renderer(args.renderer)
    work = os.path.abspath(args.workdir or tempfile.mkdtemp(prefix="aether-measure-selftest-"))
    os.makedirs(work, exist_ok=True)
    truth = {"keys": {
        "B": {"scale": [[0, 1.3], [87, 0.8]]},
        "t60Fund": {"scale": [[0, 0.7], [87, 1.4]]},
        "bridgeImpedance": {"scale": [[0, 1.5], [87, 0.8]]},
        "hBridgeRatio": {"scale": [[0, 0.6], [87, 1.5]]},
        "hHammer": {"scale": [[0, 1.6], [87, 1.0]]},
        "t60At4k": {"scale": [[0, 1.5], [87, 1.0]]},
        "damperT60": {"scale": [[0, 1.6], [87, 1.6]]},
        "strikeRatio": {"scale": [[0, 0.85], [87, 0.85]]},
        "tuneCents": {"add": [[0, -6], [40, 2], [87, 8]]},
    }}
    tpath = os.path.join(work, "truth.json")
    with open(tpath, "w") as f:
        json.dump(truth, f, indent=1)
    # reference "recordings": AETHERHAMMER with the true instrument
    keys = list(range(2, 88, args.step))
    refdir = os.path.join(work, "ref")
    os.makedirs(refdir, exist_ok=True)
    rows, fake = [], []
    # per key: a long note left to ring (decays) and a short one released
    # after 1 s (damper), as a calibration session would record them
    for k in keys:
        ring = float(np.interp(k, [0, 40, 87], [9.0, 5.0, 2.5]))
        rows.append({"file": None, "midi": k + 21, "vel": 80, "start": 0.1, "release": None, "end": ring + 0.1})
        fake.append({"onset": 0.1, "release": None, "end": ring + 0.1})
        rows.append({"file": None, "midi": k + 21, "vel": 80, "start": 0.1, "release": 1.1, "end": 1.8})
        fake.append({"onset": 0.1, "release": 1.1, "end": 1.8})
    ref_rows = render_rows(renderer, rows, fake, refdir, tpath)
    for r, rr in zip(rows, ref_rows):
        r["file"] = rr["file"]
    if args.noise_db is not None:
        # make the reference look like a recording: 0.4 s pre-roll, 44.1 kHz,
        # 16 bit, white noise at noise_db below the loudest note's peak
        from scipy.signal import resample_poly
        rng = np.random.default_rng(11)
        peak = max(np.abs(load_audio(r["file"])[1]).max() for r in rows)
        for r in rows:
            fs0, x = load_audio(r["file"])
            y = resample_poly(np.concatenate([np.zeros(int(0.4 * fs0)), x]), 147, 160) / peak * 0.7
            y += 0.7 * 10 ** (args.noise_db / 20) * rng.standard_normal(len(y))
            r["file"] = r["file"][:-4] + "_rec.wav"
            wavfile.write(r["file"], 44100, (np.clip(y, -1, 1) * 32767).astype(np.int16))
            r["start"], r["end"] = None, r["end"] + 0.4
            if r["release"] is not None:
                r["release"] += 0.4
    with open(os.path.join(work, "manifest.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["file", "midi", "vel", "start", "release", "end"])
        w.writeheader()
        for r in rows:
            w.writerow({k: ("" if r[k] is None else r[k]) for k in w.fieldnames})
    print("reference (rendered with the true instrument):")
    print_header()
    ref = analyze_rows(rows)
    doc, hist = fit(rows, ref, renderer, {}, args.iterations, {}, work)
    a4_offset = hist[0].get("a4Offset", 0.0)  # fit moves the common pitch offset to tuning_a4
    dcost = None
    if args.decay_sweeps > 0:
        print("\ndecay of the fundamental:")
        ddir = os.path.join(work, "decay")
        os.makedirs(ddir, exist_ok=True)
        doc, dcost, _, _ = decay_fit(rows, renderer, doc, ddir, args.decay_sweeps, 0)
    with open(os.path.join(work, "fitted.json"), "w") as f:
        json.dump(doc, f, indent=1)

    # compare effective per-key values of truth and fit
    def dump(inst):
        p = os.path.join(work, "dump.json")
        subprocess.run([renderer, "--instrument", inst, "--dump-json", p], check=True, capture_output=True)
        with open(p) as f:
            return json.load(f)["keys"]
    dt, df = dump(tpath), dump(os.path.join(work, "fitted.json"))
    lo, hi = min(keys), max(keys)
    checks = {"B": ("nominalB", "rel", 0.05),
              "t60At4k": ("t60At4k", "rel", 0.25), "damperT60": ("damperT60", "rel", 0.15),
              "strikeRatio": ("strikeRatio", "rel", 0.12), "tuneCents": ("tuneCents", "abs", 1.0)}
    print(f"\nrecovery over keys {lo}..{hi} (fitted vs. true; worst keys in brackets):")
    ok = True
    for name, (fld, kind, tol) in checks.items():
        errs = []
        for k in range(lo, hi + 1):
            if name == "t60At4k" and dt[k]["f0"] >= 2000:
                continue  # no partial between f0 and 4 kHz: t60Fund and t60At4k are one loss there
            a, b = df[k][fld], dt[k][fld]
            if name == "tuneCents":
                a += a4_offset
            errs.append(abs(a / b - 1) if kind == "rel" else abs(a - b))
        errs = np.array(errs)
        med, p90 = float(np.median(errs)), float(np.percentile(errs, 90))
        good = med < tol
        ok &= good
        unit = "%" if kind == "rel" else " c"
        scale = 100 if kind == "rel" else 1
        worst = np.argsort(errs)[-3:][::-1] + lo   # (t60At4k: the skipped keys are the top ones)
        print(f"  {name:12s} median {scale * med:6.2f}{unit}  p90 {scale * p90:6.2f}{unit}  "
              f"(limit {scale * tol:.0f}{unit}) {'ok' if good else 'FAIL'}  [{', '.join(str(k) for k in worst)}]")
    # The losses of the two planes are not separable field by field (the
    # bridge, the string and the horizontal plane share the envelope of the
    # fundamental); check that the fitted instrument reproduces it instead.
    if dcost is not None:
        rms = np.array([2.0 * np.sqrt(c) for c in dcost.values() if np.isfinite(c)])
        good = len(rms) >= 5 and float(np.median(rms)) < 1.0
        ok &= good
        print(f"  {'envelope':12s} median {np.median(rms):6.2f} dB  p90 {np.percentile(rms, 90):6.2f} dB  "
              f"(RMS over the hold, limit 1 dB, {len(rms)} keys) {'ok' if good else 'FAIL'}")
    print("selftest " + ("passed" if ok else "FAILED") + f" (files in {work})")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--renderer", help="path to aether-render")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("scan", help="build a manifest from a directory of samples")
    p.add_argument("dir")
    p.add_argument("--out", required=True)
    p.add_argument("--gap-db", type=float, default=45.0, help="silence threshold below the file peak")
    p.add_argument("--skip-release", action="store_true", default=True, help="skip files named *rel* (default)")
    p.set_defaults(fn=cmd_scan)
    def rec_args(p):
        p.add_argument("--audio", help="one recording for all rows (replaces the file column)")
        p.add_argument("--offset", help="shift all manifest times: seconds, or 'auto' (sync notes)")
        p.add_argument("--sections", help="comma-separated sections to use (default: all)")

    p = sub.add_parser("analyze", help="measure the notes of a manifest")
    p.add_argument("manifest")
    rec_args(p)
    p.add_argument("--out", help="measurements as JSON")
    p.set_defaults(fn=cmd_analyze)
    p = sub.add_parser("fit", help="fit an instrument override to the notes of a manifest")
    p.add_argument("manifest")
    rec_args(p)
    p.add_argument("--out", required=True, help="instrument override JSON to write")
    p.add_argument("--instrument", help="start from this override instead of the built-in grand")
    p.add_argument("--iterations", type=int, default=3)
    p.add_argument("--fields", help="comma-separated fields to fit (default: all of " + ", ".join(FIELDS) + ")")
    p.add_argument("--workdir", help="keep renders and intermediate files here")
    p.set_defaults(fn=cmd_fit)
    p = sub.add_parser("hammers", help="fit hammer stiffness, exponent, mass and velocity curve to a velocity series")
    p.add_argument("manifest")
    rec_args(p)
    p.add_argument("--out", required=True, help="instrument override JSON to write")
    p.add_argument("--instrument", help="start from this override (normally the result of fit)")
    p.add_argument("--sweeps", type=int, default=8)
    p.add_argument("--vel-curve", type=float, default=1.0, help="start value of the vel_curve parameter")
    p.add_argument("--keep-vel-curve", action="store_true", help="hold vel_curve at --vel-curve")
    p.add_argument("--bright-weight", type=float, default=0.5, help="weight of brightness against level")
    p.add_argument("--env-weight", type=float, default=0.5,
                   help="weight of the attack's partial envelope (0: shapes over velocity only)")
    p.add_argument("--abs-weight", type=float, default=0.5,
                   help="weight of the absolute attack brightness, keys from 250 Hz up (0: off)")
    p.add_argument("--keep-mass", action="store_true", help="fit stiffness and exponent only")
    p.add_argument("--workdir", help="keep intermediate files here")
    p.set_defaults(fn=cmd_hammers)
    p = sub.add_parser("decay", help="fit the two-stage decay of the fundamental to held notes")
    p.add_argument("manifest")
    rec_args(p)
    p.add_argument("--out", required=True, help="instrument override JSON to write")
    p.add_argument("--instrument", help="start from this override (normally the result of fit)")
    p.add_argument("--sweeps", type=int, default=8)
    p.add_argument("--smooth", type=int, default=0, help="smooth the factors over +-N keys (default 0: off)")
    p.add_argument("--workdir", help="keep intermediate files here")
    p.set_defaults(fn=cmd_decay)
    p = sub.add_parser("selftest", help="fit back a known instrument from AETHERHAMMER renders")
    p.add_argument("--workdir")
    p.add_argument("--step", type=int, default=3, help="key spacing of the reference notes")
    p.add_argument("--noise-db", type=float, help="degrade the reference: 44.1 kHz/16 bit, noise this far below peak")
    p.add_argument("--iterations", type=int, default=3)
    p.add_argument("--decay-sweeps", type=int, default=4, help="sweeps of the decay fit after fit (0: skip it)")
    p.set_defaults(fn=cmd_selftest)
    args = ap.parse_args()
    sys.exit(args.fn(args) or 0)


if __name__ == "__main__":
    main()

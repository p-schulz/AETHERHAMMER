#!/usr/bin/env python3
"""Compare AETHERHAMMER against a reference recording of the same MIDI and tune
macro parameters to it (numpy + scipy only).

The reference is a recording of a real piano playing exactly the notes in the
MIDI file (a Disklavier recording such as MAESTRO is ideal). The MIDI is
rendered with aether-render, the recording is aligned to it, and both are
reduced to features that do not depend on phase or on the exact instrument:

  ltas        long-term spectrum in third-octave bands (tone colour, mic, lid)
  spectro     band-energy distance frame by frame (overall similarity)
  vel_slope   attack level vs. MIDI velocity, per register (velocity curve)
  brightness  attack spectral centroid / f0, per register and velocity
              (hammer felt, intonation)
  decay       decay rate of the strongest low partial of held notes, per
              register (string losses, unison coupling)
  free_decay  broadband decay right after all dampers fall (room, dampers)

Each feature is computed on notes and gaps found from the MIDI events, never
on the waveform itself. Two recordings of different pianos are never equal;
the cost only says which parameter set is closer.

Subcommands
  render    MIDI -> WAV with aether-render (and the event list)
  compare   REF.wav + MIDI: feature table and cost for one parameter set
  tune      REF.wav + MIDI + config.json: minimise the cost (Nelder-Mead,
            or Powell with "method": "powell"). Besides macro parameters,
            a config may tune instrument file fields of the case and board
            sections ("case.radLpHz", "board.modalMass"), set on top of
            --instrument for every render
  eq        fit the instrument file's radiation EQ (case.eqDb, octave
            peaking filters 31.25 Hz .. 8 kHz, and case.eqHpHz, a 4th-order
            high-pass) to the long-term spectrum of one or more windows
  selftest  render a synthetic reference with known parameters, tune back
            (--quick: a render compared with itself must cost 0)

Examples
  python3 tools/python/refcompare.py compare --ref take.wav --midi take.mid --start 10 --end 70
  python3 tools/python/refcompare.py tune --ref take.wav --midi take.mid --config tools/python/tune_example.json
  python3 tools/python/refcompare.py selftest
"""
import argparse
import csv
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from math import gcd

import numpy as np
from scipy.io import wavfile
from scipy.optimize import least_squares, minimize
from scipy.signal import butter, resample_poly, sosfilt, welch

FS = 48000
FINE_LTAS = False              # eq: also a Welch long-term spectrum with 1.5 Hz bins
NFFT = 4096
HOP = 480                      # 10 ms frames
FMAX = 12000.0
REGISTERS = (("bass", 21, 48), ("mid", 48, 72), ("treble", 72, 109))
THIRD_OCT = 1000.0 * 2.0 ** (np.arange(-14, 11) / 3.0)   # 40 Hz .. 10 kHz

# Feature scales: a difference of this size counts as 1 in the cost.
SCALE = {"ltas": 2.0, "spectro": 3.0, "vel_slope": 1.0, "brightness": 0.25, "decay": 0.25, "free_decay": 0.25}


# ---- audio and events ------------------------------------------------------

def load_audio(path):
    fs, x = wavfile.read(path)
    if np.issubdtype(x.dtype, np.integer):
        x = x.astype(np.float64) / float(np.iinfo(x.dtype).max)
    else:
        x = x.astype(np.float64)
    if x.ndim == 2:
        x = x.mean(axis=1)
    if fs != FS:
        g = gcd(int(fs), FS)
        x = resample_poly(x, FS // g, int(fs) // g)
    return x


def read_events(path):
    ev = []
    with open(path) as f:
        for line in f:
            p = line.split()
            if len(p) >= 4:
                ev.append((float(p[0]), p[1], int(p[2]), int(p[3])))
    return ev


def midi_hz(m, a4=440.0):
    return a4 * 2.0 ** ((m - 69) / 12.0)


def notes_and_gaps(events):
    """Notes (onset, pitch, velocity, damped-at) and silent gaps (all dampers down)."""
    sustain = False
    held = {}            # pitch -> list of (onset, vel)
    ringing = {}         # pitch -> list of note dicts not yet damped (pedal)
    notes, onsets, damp_times = [], [], []
    for t, typ, a, b in events:
        if typ == "on":
            n = {"t": t, "pitch": a, "vel": b, "damped": None}
            held.setdefault(a, []).append(n)
            notes.append(n)
            onsets.append(t)
        elif typ == "off" and held.get(a):
            n = held[a].pop(0)
            if sustain:
                ringing.setdefault(a, []).append(n)
            else:
                n["damped"] = t
                damp_times.append(t)
        elif typ == "cc" and a == 64:
            down = b >= 64
            if sustain and not down:
                for lst in ringing.values():
                    for n in lst:
                        if n["damped"] is None:
                            n["damped"] = t
                            damp_times.append(t)
                ringing = {}
            sustain = down
    end = max([e[0] for e in events] + [0.0]) + 4.0
    for n in notes:
        if n["damped"] is None:
            n["damped"] = end
    onsets = np.array(sorted(onsets))
    # gaps: moments where the last sounding note is damped and nothing starts for 0.6 s
    gaps = []
    for t in sorted(set(damp_times)):
        sounding = any(n["t"] < t and n["damped"] > t + 1e-6 for n in notes)
        if sounding:
            continue
        nxt = onsets[onsets > t]
        if len(nxt) == 0 or nxt[0] - t >= 0.6:
            gaps.append(t)
    return notes, onsets, gaps


# ---- analysis --------------------------------------------------------------

def stft_power(x):
    nb = int(FMAX / FS * NFFT) + 1
    win = np.hanning(NFFT).astype(np.float32)
    nfr = max(0, 1 + (len(x) - NFFT) // HOP)
    P = np.empty((nfr, nb), np.float32)
    xs = x.astype(np.float32)
    for c in range(0, nfr, 2048):
        idx = np.arange(c, min(nfr, c + 2048))[:, None] * HOP + np.arange(NFFT)[None, :]
        P[c:c + idx.shape[0]] = np.abs(np.fft.rfft(xs[idx] * win, axis=1)[:, :nb]) ** 2
    return P


def band_matrix():
    f = np.arange(int(FMAX / FS * NFFT) + 1) * FS / NFFT
    M = np.zeros((len(THIRD_OCT), len(f)), np.float32)
    for i, fc in enumerate(THIRD_OCT):
        M[i, (f >= fc * 2 ** (-1 / 6)) & (f < fc * 2 ** (1 / 6))] = 1.0
    return M


BANDS = band_matrix()


def onset_env(P):
    L = np.log10(P @ BANDS.T + 1e-12)
    d = np.maximum(0.0, np.diff(L, axis=0)).sum(axis=1)
    return np.concatenate([[0.0], d])


def fine_onset_env(x, hop=48):
    """Rectified log-energy rise above 1 kHz on a 1 ms grid (attack transients)."""
    y = sosfilt(butter(4, 1000.0, "highpass", fs=FS, output="sos"), x)
    n = len(y) // hop
    e = np.log10((y[:n * hop] ** 2).reshape(n, hop).sum(axis=1) + 1e-12)
    return np.concatenate([[0.0], np.maximum(0.0, np.diff(e))])


def xcorr_peak(a, b, lags):
    """Correlation of a against b delayed by each lag (frames); peak lag with parabolic refinement."""
    a, b = a - a.mean(), b - b.mean()
    n = 1 << int(np.ceil(np.log2(len(a) + len(b))))
    c = np.fft.irfft(np.fft.rfft(a, n) * np.conj(np.fft.rfft(b, n)), n)
    vals = c[lags % n]
    k = int(np.argmax(vals))
    y0, y1, y2 = c[(lags[k] - 1) % n], c[lags[k] % n], c[(lags[k] + 1) % n]
    den = y0 - 2 * y1 + y2
    frac = 0.5 * (y0 - y2) / den if den != 0 else 0.0
    return lags[k] + frac, vals[k] / (np.sqrt((a * a).sum() * (b * b).sum()) + 1e-30)


def align(ref, sim, max_lag_s):
    """Lag (s) of the reference against the rendered MIDI: 10 ms onset
    envelopes over the whole search range, then 1 ms high-band onsets
    within +-25 ms of that."""
    L = int(max_lag_s * FS / HOP)
    coarse, quality = xcorr_peak(onset_env(stft_power(ref)), onset_env(stft_power(sim)), np.arange(-L, L + 1))
    c0 = int(round(coarse * HOP / 48))
    fine, _ = xcorr_peak(fine_onset_env(ref), fine_onset_env(sim), np.arange(c0 - 25, c0 + 26))
    return fine * 48 / FS, quality


def features(x, notes, onsets, gaps, t0, t1, match=None):
    """Features of a signal x whose time 0 is MIDI time 0, inside [t0, t1).
    match: the reference's features; free decays then use the reference's fit
    lengths, which stop 10 dB above its noise floor."""
    P = stft_power(x)
    fr = lambda t: max(0, int(round((t * FS - NFFT / 2) / HOP)))   # frame centred at t
    f_bin = np.arange(P.shape[1]) * FS / NFFT
    a, b = max(0, fr(t0)), min(P.shape[0], fr(t1))
    B = P[a:b] @ BANDS.T
    F = {"level": 10 * np.log10(B.sum(axis=1).mean() + 1e-30)}
    # noise floor per band (quietest frames) removed, so that a recording's
    # hiss does not read as treble energy in quiet passages
    # Bands less than 3 dB above that floor hold no measurable signal; the
    # reference's choice is used for the simulation too.
    Bm = B.mean(axis=0)
    nb = np.percentile(B, 2, axis=0)
    ltas = 10 * np.log10(np.maximum(Bm - nb, 0.01 * Bm) + 1e-30)
    F["ltas_ok"] = match["ltas_ok"] if match is not None else Bm > 2.0 * nb + 1e-30
    ltas[~F["ltas_ok"]] = np.nan
    F["ltas"] = ltas - np.nanmean(ltas)
    if FINE_LTAS:
        seg = x[int(t0 * FS):int(t1 * FS)].astype(np.float64)
        fw, Pw = welch(seg, FS, nperseg=32768, noverlap=16384)
        lf = np.array([10 * np.log10(Pw[(fw >= fc * 2 ** (-1 / 6)) & (fw < fc * 2 ** (1 / 6))].mean() + 1e-30)
                       for fc in THIRD_OCT])
        lf[~F["ltas_ok"]] = np.nan
        F["ltas_fine"] = lf - np.nanmean(lf)
    F["bands_db"] = 10 * np.log10(B + 1e-20)

    att = []
    for n in notes:
        t = n["t"]
        if not (t0 + 0.1 <= t < t1 - 0.5):
            continue
        near = onsets[(onsets > t - 0.04) & (onsets < t + 0.12)]
        if len(near) != 1:
            continue
        # frames are 85 ms long: "pre" frames end before t, "post" frames start after it
        pre = P[fr(t - 0.15):fr(t - 0.05)].mean(axis=0)
        post = P[fr(t + 0.045):fr(t + 0.145)].mean(axis=0)
        d = np.maximum(0.0, post - pre)
        f0 = midi_hz(n["pitch"])
        sel = f_bin >= 0.8 * f0
        e = d[sel].sum()
        # an attack less than 6 dB above what was there before (a noise
        # floor, a ringing tail) gives no usable level or brightness
        ok = match["att_ok"].get(t, False) if match is not None else e > 3.0 * pre[sel].sum()
        F.setdefault("att_ok", {})[t] = bool(ok)
        if e <= 0 or not ok:
            continue
        att.append((n["pitch"], n["vel"], 10 * np.log10(e), (d[sel] * f_bin[sel]).sum() / e / f0))
    F["attacks"] = np.array(att).reshape(-1, 4)
    F.setdefault("att_ok", {})

    dec = []
    for n in notes:
        t = n["t"]
        later = onsets[onsets > t + 0.01]
        stop = min(n["damped"], later[0] if len(later) else 1e9, t1)
        if t < t0 + 0.1 or stop - t < 0.7:
            continue
        f0 = midi_hz(n["pitch"])
        seg = P[fr(t + 0.15):fr(stop - 0.02)]
        best = None
        for k in (1, 2, 3):
            sel = (f_bin > k * f0 * 0.97) & (f_bin < k * f0 * 1.03 + 2 * FS / NFFT)
            if sel.any():
                env = seg[:, sel].sum(axis=1)
                if best is None or env[:5].mean() > best[:5].mean():
                    best = env
        if best is None or len(best) < 40:
            continue
        db = 10 * np.log10(best + 1e-30)
        keep = db > db[:5].mean() - 30
        tt = np.arange(len(db))[keep] * HOP / FS
        if len(tt) < 30:
            continue
        slope = -np.polyfit(tt, db[keep], 1)[0]
        if slope > 0:
            dec.append((n["pitch"], slope))
    F["decays"] = np.array(dec).reshape(-1, 2)

    fd, F["free_n"] = [], {}
    floor = 10 * np.log10(np.percentile(B.sum(axis=1), 2) + 1e-30)
    for g in gaps:
        if not (t0 <= g < t1 - 0.5):
            continue
        env = 10 * np.log10(B[max(0, fr(g + 0.05) - a):max(0, fr(g + 0.45) - a)].sum(axis=1) + 1e-30)
        if match is not None:
            n = match["free_n"].get(g, 0)
        else:
            low = np.nonzero(env < floor + 10)[0]
            n = int(low[0]) if len(low) else len(env)
        F["free_n"][g] = n
        if n >= 10 and len(env) >= n:
            fd.append(-np.polyfit(np.arange(n) * HOP / FS, env[:n], 1)[0])
    F["free_decays"] = np.array(fd)
    return F


def summarise(F):
    """Per-register statistics that the cost compares."""
    S = {"ltas": F["ltas"]}
    A, D = F["attacks"], F["decays"]
    for name, lo, hi in REGISTERS:
        r = A[(A[:, 0] >= lo) & (A[:, 0] < hi)]
        S[f"vel_slope.{name}"] = np.polyfit(r[:, 1], r[:, 2], 1)[0] * 10 if len(r) >= 6 and np.ptp(r[:, 1]) >= 20 else np.nan
        for vn, vlo, vhi in (("soft", 0, 64), ("loud", 64, 128)):
            q = r[(r[:, 1] >= vlo) & (r[:, 1] < vhi)]
            S[f"brightness.{name}.{vn}"] = np.median(q[:, 3]) if len(q) >= 3 else np.nan
        d = D[(D[:, 0] >= lo) & (D[:, 0] < hi)]
        S[f"decay.{name}"] = np.median(d[:, 1]) if len(d) >= 3 else np.nan
    S["free_decay"] = np.median(F["free_decays"]) if len(F["free_decays"]) >= 2 else np.nan
    S["counts"] = {"attacks": int(len(A)), "decays": int(len(D)), "gaps": int(len(F["free_decays"]))}
    return S


def compare(Fr, Fs, weights):
    """Cost terms of a simulation against the reference (dimensionless)."""
    Sr, Ss = summarise(Fr), summarise(Fs)
    terms, rows = {}, []
    w = lambda k: weights.get(k, 1.0)
    d = Ss["ltas"] - Sr["ltas"]
    d = d[~np.isnan(d)]
    d -= d.mean()
    terms["ltas"] = w("ltas") * np.sqrt(np.mean(d * d)) / SCALE["ltas"]
    # frame-by-frame band distance after removing the overall level offset
    br, bs = Fr["bands_db"], Fs["bands_db"]
    m = min(len(br), len(bs))
    br, bs = br[:m], bs[:m]
    bs = bs - (Fs["level"] - Fr["level"])
    floor = max(br.max(), bs.max()) - 70
    act = (br > floor) | (bs > floor)
    terms["spectro"] = w("spectro") * (np.abs(np.maximum(br, floor) - np.maximum(bs, floor))[act].mean()
                                       if act.any() else 0.0) / SCALE["spectro"]
    for key in Sr:
        if key in ("ltas", "counts"):
            continue
        a, b = Sr[key], Ss[key]
        group = key.split(".")[0]
        if np.isnan(a) or np.isnan(b):
            rows.append((key, a, b, np.nan))
            continue
        diff = (b - a) if group == "vel_slope" else np.log2(max(b, 1e-9) / max(a, 1e-9))
        rows.append((key, a, b, diff))
        terms[group] = terms.get(group, 0.0) + w(group) * abs(diff) / SCALE[group]
    return terms, rows, Sr, Ss


def print_report(terms, rows, Sr, Ss, Fr, Fs):
    print(f"level: reference {Fr['level']:+.1f} dB, simulation {Fs['level']:+.1f} dB "
          f"(offset removed for all spectral features)")
    print(f"material: reference {Sr['counts']}, simulation {Ss['counts']}")
    print("\nthird-octave LTAS, simulation minus reference (dB, mean removed; -- = below the reference's noise):")
    d = Ss["ltas"] - Sr["ltas"]
    d -= np.nanmean(d)
    print("  " + "  ".join(f"{f:>5.0f}" for f in THIRD_OCT))
    print("  " + "  ".join("   --" if np.isnan(v) else f"{v:>+5.1f}" for v in d))
    print(f"\n{'feature':28s} {'reference':>10s} {'simulation':>10s} {'diff':>8s}")
    for k, a, b, df in rows:
        unit = "dB/10vel" if k.startswith("vel_slope") else ""
        dtxt = "    n/a" if np.isnan(df) else (f"{df:+7.2f}" + ("" if unit else " oct"))
        print(f"{k:28s} {a:10.3f} {b:10.3f} {dtxt}")
    print("\ncost terms: " + ", ".join(f"{k} {v:.3f}" for k, v in terms.items())
          + f"  ->  total {sum(terms.values()):.3f}")


# ---- rendering -------------------------------------------------------------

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


INSTRUMENT = None   # instrument override file for every render (--instrument)


INSTRUMENT_SECTIONS = ("case.", "board.")   # parameter prefixes that are instrument file fields


def instrument_doc(fields):
    """The --instrument document with case/board fields replaced
    ({"case.radLpHz": 6000} sets case.radLpHz)."""
    doc = {}
    if INSTRUMENT:
        with open(INSTRUMENT) as f:
            doc = json.load(f)
    for k, v in fields.items():
        section, name = k.split(".", 1)
        doc.setdefault(section, {})[name] = v
    return doc


def render(renderer, midi, out_wav, params, seconds=None, events_out=None):
    src = "--score" if midi.endswith(".txt") else "--midi"
    cmd = [renderer, src, midi, "--out", out_wav]
    fields = {k: v for k, v in params.items() if k.startswith(INSTRUMENT_SECTIONS)}
    if fields:
        inst = out_wav + ".instrument.json"
        with open(inst, "w") as f:
            json.dump(instrument_doc(fields), f)
        cmd += ["--instrument", inst]
    elif INSTRUMENT:
        cmd += ["--instrument", INSTRUMENT]
    for k, v in params.items():
        if k not in fields:
            cmd += ["--param", f"{k}={v:.6g}"]
    if seconds:
        cmd += ["--seconds", f"{seconds:.3f}"]
    if events_out:
        cmd += ["--events-out", events_out]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"aether-render failed: {r.stderr.strip()}")


PREROLL = 3.0   # s of score kept before a trimmed window


def trim_events(events, cut):
    """Events from `cut` on, shifted to start at 0. Controllers keep their last
    value and keys held across the cut are held silently, so the window starts
    with the right pedal and damper state."""
    cc, held, out = {}, {}, []
    for t, typ, a, b in events:
        if t >= cut:
            out.append((t - cut, typ, a, b))
        elif typ == "cc":
            cc[a] = b
        elif typ in ("on", "silent"):
            held[a] = True
        elif typ == "off":
            held.pop(a, None)
    head = [(0.0, "cc", a, b) for a, b in sorted(cc.items())]
    head += [(0.0, "silent", a, 0) for a in sorted(held)]
    return head + out


def write_events(path, events):
    with open(path, "w") as f:
        for t, typ, a, b in events:
            f.write(f"{t:.6f} {typ} {a} {b}\n")


def parse_params(items):
    out = {}
    for it in items or []:
        k, v = it.split("=", 1)
        out[k] = float(v)
    return out


class Session:
    """Reference, MIDI and alignment shared by compare and tune."""

    def __init__(self, args, init_params):
        self.renderer = find_renderer(args.renderer)
        self.tmp = tempfile.mkdtemp(prefix="aether-ref-")
        self.midi = args.midi
        ev_path = os.path.join(self.tmp, "events.txt")
        sim0 = os.path.join(self.tmp, "init.wav")
        # A window that starts late renders only from PREROLL before it: the
        # score is trimmed (pedals and held keys carried over) and every time
        # below counts from the cut.
        self.cut = max(0.0, (args.start or 0.0) - PREROLL)
        if self.cut > 0:
            render(self.renderer, self.midi, sim0, init_params, events_out=ev_path, seconds=0.05)
            self.midi = os.path.join(self.tmp, "window.txt")
            write_events(self.midi, trim_events(read_events(ev_path), self.cut))
            print(f"window: rendering MIDI time {self.cut:.1f} s on ({PREROLL:.0f} s before --start)")
        render(self.renderer, self.midi, sim0, init_params, events_out=ev_path,
               seconds=args.end - self.cut + 0.5 if args.end else None)
        self.events = read_events(ev_path)
        self.notes, self.onsets, self.gaps = notes_and_gaps(self.events)
        end_midi = max(e[0] for e in self.events)
        self.t0 = (args.start or 0.0) - self.cut
        self.t1 = args.end - self.cut if args.end else end_midi + 2.0
        self.seconds = self.t1 + 0.5
        ref = load_audio(args.ref)
        ref = ref[int(round(self.cut * FS)):]
        x0 = load_audio(sim0)
        if args.lag is not None:
            self.lag, q = args.lag, float("nan")
        else:
            self.lag, q = align(ref, x0, args.max_lag)
        print(f"alignment: reference lags MIDI by {self.lag * 1000:+.1f} ms (onset correlation {q:.2f})")
        if q == q and q < 0.3:
            print("  warning: weak alignment; check that the recording plays this MIDI, or pass --lag")
        sh = int(round(self.lag * FS))
        ref = ref[sh:] if sh >= 0 else np.concatenate([np.zeros(-sh), ref])
        self.Fr = features(ref, self.notes, self.onsets, self.gaps, self.t0, self.t1)
        self.Fs0 = features(x0, self.notes, self.onsets, self.gaps, self.t0, self.t1, self.Fr)

    def evaluate(self, params, weights):
        wav = os.path.join(self.tmp, "eval.wav")
        render(self.renderer, self.midi, wav, params, seconds=self.seconds)
        Fs = features(load_audio(wav), self.notes, self.onsets, self.gaps, self.t0, self.t1, self.Fr)
        return compare(self.Fr, Fs, weights), Fs

    def close(self):
        shutil.rmtree(self.tmp, ignore_errors=True)


# ---- radiation EQ ----------------------------------------------------------
# Mirrors designEq() in core/src/OutputDesign.cpp.

EQ_HZ = 31.25 * 2.0 ** np.arange(9)
EQ_Q = 1.0 / (2.0 * np.sinh(np.log(2.0) / 2.0))
ENGINE_FS = 48000.0
BAND_F = np.arange(BANDS.shape[1]) * FS / NFFT


def eq_power(gains, hp_hz, f=BAND_F, fs=ENGINE_FS):
    """|H(f)|^2 of the radiation EQ."""
    zi = np.exp(-2j * np.pi * f / fs)
    H = np.ones(len(f), complex)

    def sec(b, a):
        return (b[0] + b[1] * zi + b[2] * zi * zi) / (a[0] + a[1] * zi + a[2] * zi * zi)

    for g, fc in zip(gains, EQ_HZ):
        g = float(np.clip(g, -24.0, 24.0))
        if fc >= 0.45 * fs:      # (the engine also skips gains below 0.001 dB; a 0 dB section is unity)
            continue
        A, w = 10 ** (g / 40), 2 * np.pi * fc / fs
        al, c = np.sin(w) / (2 * EQ_Q), np.cos(w)
        H *= sec((1 + al * A, -2 * c, 1 - al * A), (1 + al / A, -2 * c, 1 - al / A))
    if hp_hz > 0:
        w = 2 * np.pi * min(hp_hz, 0.45 * fs) / fs
        c = np.cos(w)
        for q in (0.54119610014619698, 1.3065629648763766):
            al = np.sin(w) / (2 * q)
            H *= sec(((1 + c) / 2, -(1 + c), (1 + c) / 2), (1 + al, -2 * c, 1 - al))
    return np.abs(H) ** 2


EQ_FINE = [np.geomspace(fc * 2 ** (-1 / 6), fc * 2 ** (1 / 6), 64) for fc in THIRD_OCT]


def eq_band_db(gains, hp_hz):
    """Power gain of the EQ per third-octave band (dB, flat spectrum inside a
    band). Compared against the fine long-term spectrum (ltas_fine), not the
    frame analysis, whose lowest bands hold one 11.7 Hz bin each and collect
    the stronger partials above them through the window's main lobe."""
    return np.array([10 * np.log10(eq_power(gains, hp_hz, f).mean()) for f in EQ_FINE])


def fit_eq(diffs, ref_ltas, g0, hp0, fit_hp, reg):
    """Gains (and high-pass corner) that flatten the LTAS differences.
    diffs: per window, simulation minus reference per band (NaN = no data),
    measured with the EQ (g0, hp0) in place. The EQ is linear and sits on the
    output, so another EQ changes each band by the difference of the two
    band gains. Each window counts equally; a weak prior keeps the gains near
    0 dB, and the reference's power-weighted mean gain is held at 0 dB so the
    output level stays."""
    E0 = eq_band_db(g0, hp0)
    pw = np.nan_to_num(10 ** (ref_ltas / 10))
    pw /= pw.sum()

    def resid(x):
        g, hp = x[:9], (x[9] if fit_hp else hp0)
        dE = eq_band_db(g, hp) - E0
        r = []
        for d in diffs:
            ok = ~np.isnan(d)
            e = d[ok] + dE[ok]
            r.append((e - e.mean()) / np.sqrt(ok.sum()))
        E = eq_band_db(g, hp)
        r.append([3.0 * 10 * np.log10(np.sum(pw * 10 ** (E / 10)))])
        r.append(reg * np.asarray(g) / 6.0)
        return np.concatenate(r)

    x0 = list(g0) + ([hp0 if hp0 > 0 else 40.0] if fit_hp else [])
    lo = [-15.0] * 9 + ([20.0] if fit_hp else [])
    hi = [15.0] * 9 + ([150.0] if fit_hp else [])
    x0 = np.clip(x0, lo, hi)
    res = least_squares(resid, x0, bounds=(lo, hi), diff_step=1e-3)
    return list(res.x[:9]), (float(res.x[9]) if fit_hp else hp0)


def cmd_eq(args):
    global FINE_LTAS
    FINE_LTAS = True
    params = parse_params(args.param)
    doc = instrument_doc({})
    case = doc.get("case", {})
    g = list(case.get("eqDb", [0.0] * 9))
    hp = float(case.get("eqHpHz", 0.0))
    windows = args.window or [f"{args.start or 0.0}:{args.end}"]
    sessions = []
    try:
        hist = []
        for it in range(args.iterations + 1):
            fields = {"case.eqDb": [round(v, 3) for v in g]}
            if hp > 0:
                fields["case.eqHpHz"] = round(hp, 2)
            p = dict(params, **fields)
            diffs, ltas_terms, refs = [], [], []
            for i, w in enumerate(windows):
                a, b = (float(v) for v in w.split(":"))
                if it == 0:
                    ns = argparse.Namespace(**vars(args))
                    ns.start, ns.end = a, b
                    print(f"-- window {a:.1f}-{b:.1f} s")
                    sessions.append(Session(ns, p))
                    Fs = sessions[i].Fs0
                else:
                    _, Fs = sessions[i].evaluate(p, {})
                terms, _, Sr, Ss = compare(sessions[i].Fr, Fs, {})
                diffs.append(Fs["ltas_fine"] - sessions[i].Fr["ltas_fine"])
                refs.append(sessions[i].Fr["ltas_fine"])
                ltas_terms.append(terms["ltas"])
            hist.append((list(g), hp, ltas_terms))
            print(f"\niteration {it}: eqDb [{', '.join(f'{v:+.1f}' for v in g)}], eqHpHz {hp:.1f}"
                  " (fine long-term spectrum, simulation minus reference, dB; ltas = refcompare's cost term)")
            print("  bands " + " ".join(f"{f:6.0f}" for f in THIRD_OCT))
            for w, d, t in zip(windows, diffs, ltas_terms):
                dd = d - np.nanmean(d)
                print(f"  {w:>13s} " + " ".join("    --" if np.isnan(v) else f"{v:+6.1f}" for v in dd) + f"   ltas {t:.3f}")
            if it == args.iterations:
                break
            ref = np.nanmean(np.vstack(refs), axis=0)
            g, hp = fit_eq(diffs, ref, g, hp, args.hp or hp > 0, args.reg)
        best = min(range(len(hist)), key=lambda i: np.mean(hist[i][2]))
        g, hp, terms = hist[best]
        print(f"\nbest: iteration {best}, ltas {', '.join(f'{t:.3f}' for t in terms)}")
        print(f"  eqDb [{', '.join(f'{v:+.2f}' for v in g)}], eqHpHz {hp:.1f}")
        if args.instrument_out:
            out = instrument_doc({"case.eqDb": [round(v, 2) for v in g], **({"case.eqHpHz": round(hp, 1)} if hp > 0 else {})})
            with open(args.instrument_out, "w") as f:
                json.dump(out, f, indent=1)
            print(f"wrote {args.instrument_out}")
    finally:
        for s_ in sessions:
            s_.close()


# ---- subcommands -----------------------------------------------------------

def cmd_render(args):
    render(find_renderer(args.renderer), args.midi, args.out, parse_params(args.param), events_out=args.events_out)
    print(f"wrote {args.out}")


def cmd_compare(args):
    params = parse_params(args.param)
    s = Session(args, params)
    try:
        terms, rows, Sr, Ss = compare(s.Fr, s.Fs0, {})
        print_report(terms, rows, Sr, Ss, s.Fr, s.Fs0)
        if args.json:
            with open(args.json, "w") as f:
                json.dump({"params": params, "lag": s.lag, "terms": terms,
                           "features": {k: [a, b] for k, a, b, _ in rows}}, f, indent=1, default=float)
    finally:
        s.close()


def tune(args, cfg):
    spec = cfg["params"]                      # symbol -> [lo, hi] or [lo, hi, start]
    fixed = {k: float(v) for k, v in cfg.get("fixed", {}).items()}
    weights = cfg.get("weights", {})
    names = list(spec)
    lo = np.array([spec[k][0] for k in names], float)
    hi = np.array([spec[k][1] for k in names], float)
    start = np.array([spec[k][2] if len(spec[k]) > 2 else 0.5 * (spec[k][0] + spec[k][1]) for k in names], float)
    to_params = lambda u: {**fixed, **{k: float(v) for k, v in zip(names, lo + np.clip(u, 0, 1) * (hi - lo))}}
    s = Session(args, to_params((start - lo) / (hi - lo)))
    log = open(args.log, "w", newline="") if args.log else None
    wr = csv.writer(log) if log else None
    if wr:
        wr.writerow(["eval", "cost"] + names)
    best = {"cost": np.inf, "params": None, "terms": None}
    count = [0]
    t_start = time.time()

    def f(u):
        p = to_params(u)
        (terms, _, _, _), _ = s.evaluate(p, weights)
        c = float(sum(terms.values()))
        count[0] += 1
        if wr:
            wr.writerow([count[0], f"{c:.5f}"] + [f"{p[k]:.5g}" for k in names])
            log.flush()
        mark = ""
        if c < best["cost"]:
            best.update(cost=c, params=p, terms=terms)
            mark = " *"
        print(f"  eval {count[0]:3d}  cost {c:7.3f}  " + " ".join(f"{k}={p[k]:.3g}" for k in names) + mark,
              flush=True)
        return c

    try:
        u0 = (start - lo) / (hi - lo)
        method = cfg.get("method", "nelder-mead").lower()
        maxfev = int(cfg.get("maxfev", 80))
        bounds = [(0.0, 1.0)] * len(names)
        if method == "powell":
            minimize(f, u0, method="Powell", bounds=bounds, options={"maxfev": maxfev, "xtol": 0.01, "ftol": 1e-3})
        else:
            # coarse initial simplex: steps of 25 % of each range, towards the
            # roomier side of the start point
            simplex = [u0]
            for i in range(len(names)):
                v = u0.copy()
                v[i] += 0.25 if u0[i] <= 0.5 else -0.25
                simplex.append(v)
            minimize(f, u0, method="Nelder-Mead", bounds=bounds,
                     options={"maxfev": maxfev, "initial_simplex": np.array(simplex), "xatol": 0.01, "fatol": 0.01})
        print(f"\n{count[0]} evaluations in {time.time() - t_start:.0f} s; best cost {best['cost']:.3f}")
        (terms, rows, Sr, Ss), Fs = s.evaluate(best["params"], weights)
        print_report(terms, rows, Sr, Ss, s.Fr, Fs)
        macro = {k: v for k, v in best["params"].items() if not k.startswith(INSTRUMENT_SECTIONS)}
        fields = {k: v for k, v in best["params"].items() if k.startswith(INSTRUMENT_SECTIONS)}
        print("\nbest parameters:\n  " + " ".join(f"--param {k}={v:.4g}" for k, v in macro.items()))
        if fields:
            print("  instrument fields: " + " ".join(f"{k}={v:.4g}" for k, v in fields.items()))
            if getattr(args, "instrument_out", None):
                with open(args.instrument_out, "w") as fo:
                    json.dump(instrument_doc(fields), fo, indent=1)
                print(f"  wrote {args.instrument_out} (--instrument with these fields)")
        if args.out:
            with open(args.out, "w") as fo:
                json.dump({"params": best["params"], "cost": best["cost"], "terms": best["terms"],
                           "lag": s.lag, "window": [s.t0, s.t1]}, fo, indent=1, default=float)
        return best
    finally:
        if log:
            log.close()
        s.close()


def cmd_tune(args):
    with open(args.config) as f:
        cfg = json.load(f)
    tune(args, cfg)


def write_midi(path, notes, ccs, tpq=480, tempo_us=500000):
    """Minimal format-0 writer: notes (t, dur, pitch, vel), ccs (t, num, val), times in seconds."""
    ev = []
    for t, d, p, v in notes:
        ev.append((t, 1, bytes([0x90, p, v])))
        ev.append((t + d, 0, bytes([0x80, p, 64])))
    for t, num, val in ccs:
        ev.append((t, 2, bytes([0xb0, num, val])))
    ev.sort(key=lambda e: (e[0], e[1]))
    sec_per_tick = tempo_us * 1e-6 / tpq
    data, last = bytearray(b"\x00\xff\x51\x03" + tempo_us.to_bytes(3, "big")), 0
    for t, _, msg in ev:
        tick = int(round(t / sec_per_tick))
        dt, last = tick - last, tick
        vl = [dt & 0x7f]
        dt >>= 7
        while dt:
            vl.insert(0, 0x80 | (dt & 0x7f))
            dt >>= 7
        data += bytes(vl) + msg
    data += b"\x00\xff\x2f\x00"
    with open(path, "wb") as f:
        f.write(b"MThd" + (6).to_bytes(4, "big") + (0).to_bytes(2, "big") + (1).to_bytes(2, "big")
                + tpq.to_bytes(2, "big") + b"MTrk" + len(data).to_bytes(4, "big") + data)


def selftest_midi(path, seconds=40.0, seed=7):
    """Isolated notes over the keyboard and velocity range, some held, pedalled phrases, and pauses."""
    rng = np.random.default_rng(seed)
    notes, ccs, t = [], [], 0.5
    while t < seconds:
        kind = rng.random()
        if kind < 0.55:        # isolated note, short or held
            p, v = int(rng.integers(28, 100)), int(rng.integers(25, 120))
            d = 1.2 if rng.random() < 0.5 else 0.3
            notes.append((t, d, p, v))
            t += d + (0.9 if rng.random() < 0.3 else 0.2)
        elif kind < 0.8:       # chord
            root, v = int(rng.integers(36, 72)), int(rng.integers(40, 110))
            for iv in (0, 4, 7, 12):
                notes.append((t, 0.6, root + iv, v))
            t += 1.6
        else:                  # pedalled arpeggio, then dampers fall
            ccs.append((t - 0.05, 64, 127))
            root = int(rng.integers(36, 60))
            for i, iv in enumerate((0, 7, 12, 16, 19, 24)):
                notes.append((t + 0.15 * i, 0.12, root + iv, int(rng.integers(50, 100))))
            ccs.append((t + 1.6, 64, 0))
            t += 2.6
    write_midi(path, notes, ccs)


def cmd_selftest(args):
    work = args.workdir or tempfile.mkdtemp(prefix="aether-selftest-")
    os.makedirs(work, exist_ok=True)
    midi, ref = os.path.join(work, "selftest.mid"), os.path.join(work, "reference.wav")
    selftest_midi(midi, seconds=15.0 if args.quick else 40.0)
    if args.quick:
        # pipeline check: a render compared with itself must cost nothing
        render(find_renderer(args.renderer), midi, ref, {})
        cargs = argparse.Namespace(renderer=args.renderer, midi=midi, ref=ref, start=None, end=None, lag=None,
                                   max_lag=1.0)
        s = Session(cargs, {})
        try:
            terms, rows, Sr, Ss = compare(s.Fr, s.Fs0, {})
            total = float(sum(terms.values()))
            print(f"self comparison: lag {s.lag * 1000:+.2f} ms, cost {total:.4f}, material {Sr['counts']}")
            ok = abs(s.lag) < 0.002 and total < 0.01 and Sr["counts"]["attacks"] >= 5
        finally:
            s.close()
        print("quick selftest " + ("passed" if ok else "FAILED"))
        return 0 if ok else 1
    truth = {"vel_curve": 1.6, "inton_mid": 0.5, "board_level": 1.4}
    print(f"reference: {truth} -> {ref}")
    render(find_renderer(args.renderer), midi, ref, truth)
    cfg = {"params": {"vel_curve": [0.6, 2.4, 1.0], "inton_mid": [-1.0, 1.0, 0.0], "board_level": [0.5, 2.0, 1.0]},
           "maxfev": args.maxfev}
    targs = argparse.Namespace(renderer=args.renderer, midi=midi, ref=ref, start=None, end=None, lag=None,
                               max_lag=1.0, log=os.path.join(work, "tune.csv"), out=os.path.join(work, "best.json"))
    best = tune(targs, cfg)
    ok = True
    print("\nrecovery:")
    for k, v in truth.items():
        lo, hi = cfg["params"][k][:2]
        err = abs(best["params"][k] - v) / (hi - lo)
        ok &= err < 0.1
        print(f"  {k:12s} true {v:6.3f}  found {best['params'][k]:6.3f}  ({100 * err:4.1f} % of range)")
    print("selftest " + ("passed" if ok else "FAILED") + f" (files in {work})")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--renderer", help="path to aether-render (default: build/*/tools/render/aether-render)")
    ap.add_argument("--instrument", help="instrument override file for all renders (from measure.py fit)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p):
        p.add_argument("--ref", required=True, help="reference recording (WAV, any rate, mono or stereo)")
        p.add_argument("--midi", required=True, help="the MIDI file the reference plays")
        p.add_argument("--start", type=float, help="analysis window start, MIDI time in s")
        p.add_argument("--end", type=float, help="analysis window end, MIDI time in s (also limits rendering)")
        p.add_argument("--lag", type=float, help="known reference lag in s (skips the alignment search)")
        p.add_argument("--max-lag", type=float, default=5.0, help="alignment search range in s (default 5)")

    p = sub.add_parser("render", help="render a MIDI file")
    p.add_argument("--midi", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--param", action="append", help="symbol=value (repeatable)")
    p.add_argument("--events-out")
    p.set_defaults(fn=cmd_render)

    p = sub.add_parser("compare", help="feature comparison for one parameter set")
    common(p)
    p.add_argument("--param", action="append", help="symbol=value (repeatable)")
    p.add_argument("--json", help="write the comparison as JSON")
    p.set_defaults(fn=cmd_compare)

    p = sub.add_parser("tune", help="minimise the cost over the parameters in a config file")
    common(p)
    p.add_argument("--config", required=True, help="JSON: params {symbol: [lo, hi(, start)]}, fixed, weights, maxfev, method")
    p.add_argument("--log", help="CSV log of every evaluation")
    p.add_argument("--out", help="JSON with the best parameters")
    p.add_argument("--instrument-out", help="instrument override file with the best case/board fields")
    p.set_defaults(fn=cmd_tune)

    p = sub.add_parser("eq", help="fit the radiation EQ (case.eqDb, case.eqHpHz) to the long-term spectrum")
    common(p)
    p.add_argument("--window", action="append",
                   help="START:END in MIDI seconds (repeatable; default --start:--end); each window counts equally")
    p.add_argument("--param", action="append", help="symbol=value (repeatable)")
    p.add_argument("--hp", action="store_true", help="also fit the high-pass corner case.eqHpHz")
    p.add_argument("--iterations", type=int, default=2, help="fit-and-render rounds (default 2)")
    p.add_argument("--reg", type=float, default=0.3, help="weight of the prior that keeps gains near 0 dB")
    p.add_argument("--instrument-out", help="instrument override file with the fitted EQ")
    p.set_defaults(fn=cmd_eq)

    p = sub.add_parser("selftest", help="tune back known parameters from a synthetic reference")
    p.add_argument("--workdir")
    p.add_argument("--maxfev", type=int, default=60)
    p.add_argument("--quick", action="store_true", help="only check that a render matches itself (CI)")
    p.set_defaults(fn=cmd_selftest)

    args = ap.parse_args()
    global INSTRUMENT
    INSTRUMENT = os.path.abspath(args.instrument) if args.instrument else None
    sys.exit(args.fn(args) or 0)


if __name__ == "__main__":
    main()

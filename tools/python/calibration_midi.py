#!/usr/bin/env python3
"""Calibration MIDI for recording a reference piano (no dependencies).

Writes three files:
  calibration.mid           what the reference instrument plays
  calibration_manifest.csv  every measurable note with its times, for
                            measure.py (file column: calibration.wav)
  calibration_sections.json section windows and sync times, for
                            refcompare.py --start/--end

Sections (times in the printed table):
  sync       one staccato note at the start and one at the end, used to find
             the recording's offset (and clock drift, if any)
  ring       every 2nd key at mf, held until it has decayed far enough
             (10 s bass, 3 s treble): tuning, inharmonicity, string losses
  damper     every 3rd key at mf, released after 1 s: damper decay
  velocity   8 keys x 8 velocities (16..127), 1.5 s each: hammer, velocity
             curve, brightness
  repetition one key at rising repetition rates (action)
  pedal      pedalled chord, sympathetic ring, free decay after the dampers
             fall; the same chord with and without una corda
  music      a short original chorale, scales, arpeggios and a final chord
             with pedal: material for refcompare.py

Record it dry: no reverb, no room or ambience microphones, no limiter or
compression, no trimming of the start. 44.1 or 48 kHz, 24 bit, WAV.

Example
  python3 tools/python/calibration_midi.py --out-dir calibration/
"""
import argparse
import csv
import json
import os

TPQ = 960
TEMPO_US = 500000            # 120 bpm: 1 tick = 1/1920 s
SEC_PER_TICK = TEMPO_US * 1e-6 / TPQ


class Song:
    def __init__(self):
        self.ev = []          # (time, order, bytes)
        self.notes = []       # manifest rows
        self.sections = []
        self.t = 0.0

    def note(self, t, midi, vel, dur, section=None, end=None):
        self.ev.append((t, 1, bytes([0x90, midi, vel])))
        self.ev.append((t + dur, 0, bytes([0x80, midi, 64])))
        if section:
            self.notes.append({"midi": midi, "vel": vel, "start": t, "release": t + dur,
                               "end": end if end is not None else t + dur + 0.5, "section": section})

    def cc(self, t, num, val):
        self.ev.append((t, 2, bytes([0xB0, num, val])))

    def marker(self, t, text):
        b = text.encode("ascii")
        self.ev.append((t, -1, bytes([0xFF, 0x06, len(b)]) + b))

    def section(self, name, t0, t1, about):
        self.sections.append({"name": name, "start": round(t0, 3), "end": round(t1, 3), "about": about})
        self.marker(t0, name)

    def write(self, path):
        def vlq(v):
            out = [v & 0x7F]
            v >>= 7
            while v:
                out.insert(0, 0x80 | (v & 0x7F))
                v >>= 7
            return bytes(out)
        name = b"AETHERHAMMER calibration"
        data = bytearray(b"\x00\xff\x03" + bytes([len(name)]) + name)
        data += b"\x00\xff\x51\x03" + TEMPO_US.to_bytes(3, "big")
        data += b"\x00\xff\x58\x04\x04\x02\x18\x08"            # 4/4
        last = 0
        for t, _, msg in sorted(self.ev, key=lambda e: (e[0], e[1])):
            tick = int(round(t / SEC_PER_TICK))
            data += vlq(tick - last) + msg
            last = tick
        data += b"\x00\xff\x2f\x00"
        with open(path, "wb") as f:
            f.write(b"MThd" + (6).to_bytes(4, "big") + (0).to_bytes(2, "big") + (1).to_bytes(2, "big")
                    + TPQ.to_bytes(2, "big") + b"MTrk" + len(data).to_bytes(4, "big") + bytes(data))


def interp(k, xs, ys):
    for i in range(1, len(xs)):
        if k <= xs[i]:
            a = (k - xs[i - 1]) / (xs[i] - xs[i - 1])
            return ys[i - 1] + a * (ys[i] - ys[i - 1])
    return ys[-1]


def build():
    s = Song()
    SYNC = (72, 100, 0.15)                     # C5, staccato
    t = 1.0
    s.section("sync", t, t + 2.0, "staccato C5 for the offset")
    s.note(t, *SYNC)
    sync_start = t
    t += 2.5

    # ring: every 2nd key, held long enough for the aftersound
    t0 = t
    keys = list(range(0, 88, 2)) + [87]
    for k in keys:
        hold = interp(k, [0, 40, 87], [10.0, 6.0, 3.0])
        gap = 1.2 if k < 66 else 2.5           # damperless treble rings on
        s.note(t, 21 + k, 80, hold, "ring", end=t + hold + gap - 0.05)
        t += hold + gap
    s.section("ring", t0, t, "every 2nd key, mf, held: tuning, B, string losses")

    # damper: released after 1 s
    t0 = t
    for k in range(1, 88, 3):
        gap = 1.5 if k < 66 else 3.0
        s.note(t, 21 + k, 80, 1.0, "damper", end=t + 1.0 + gap - 0.05)
        t += 1.0 + gap
    s.section("damper", t0, t, "every 3rd key, mf, released after 1 s: dampers")

    # velocity ladders
    t0 = t
    for k in (3, 15, 27, 39, 51, 63, 75, 84):
        for v in (16, 32, 48, 64, 80, 96, 112, 127):
            gap = 1.0 if k < 66 else 2.5
            s.note(t, 21 + k, v, 1.5, "velocity", end=t + 1.5 + gap - 0.05)
            t += 1.5 + gap
        t += 1.0
    s.section("velocity", t0, t, "8 keys x 8 velocities: hammers, velocity curve")

    # repetition: C4 at rising rates
    t0 = t
    for period, n in ((0.5, 6), (0.25, 8), (0.125, 12), (0.08, 12)):
        for i in range(n):
            s.note(t + i * period, 60, 70, period * 0.6)
        t += n * period + 1.0
    t += 1.0
    s.section("repetition", t0, t, "C4 repeated at 2, 4, 8, 12 notes per second")

    # pedal: chord with pedal, free decay; una corda comparison
    t0 = t
    s.cc(t - 0.1, 64, 127)
    for m in (36, 48, 55, 60, 64):
        s.note(t, m, 90, 0.3)
    s.cc(t + 6.0, 64, 0)
    t += 9.0
    for soft in (0, 127):
        s.cc(t - 0.2, 67, soft)
        for m in (48, 55, 60, 64, 67):
            s.note(t, m, 70, 2.0)
        t += 4.5
    s.cc(t - 2.0, 67, 0)
    s.section("pedal", t0, t, "pedalled chord, free decay; una corda off/on")

    # music: an original chorale, scales, arpeggios, final chord
    t0 = t
    beat = 0.75
    chords = [  # (bass, tenor, alto, soprano), C major
        (36, 55, 64, 72), (45, 57, 64, 72), (41, 57, 65, 69), (43, 55, 62, 71),
        (36, 55, 64, 72), (40, 55, 64, 67), (45, 57, 60, 69), (38, 57, 65, 69),
        (43, 55, 62, 67), (43, 53, 62, 71), (36, 52, 60, 72), (36, 55, 64, 76),
    ]
    for i, ch in enumerate(chords):
        v = int(50 + 50 * min(i, 7) / 7) if i < 10 else 70
        s.cc(t + 0.05, 64, 0)
        s.cc(t + 0.12, 64, 127)                # legato pedal change
        for j, m in enumerate(ch):
            s.note(t, m, max(20, v - (0 if j in (0, 3) else 12)), beat * 2 * 0.95)
        t += beat * 2
    s.cc(t, 64, 0)
    t += 1.5
    # two-octave C major scales, both hands, up and down
    up = [0, 2, 4, 5, 7, 9, 11]
    run = [48 + 12 * (i // 7) + up[i % 7] for i in range(15)]
    run = run + run[-2::-1]
    for i, m in enumerate(run):
        v = 60 + int(30 * (1 - abs(i - 14) / 14))
        s.note(t + i * 0.125, m, v, 0.12)
        s.note(t + i * 0.125, m + 12, v, 0.12)
    t += len(run) * 0.125 + 1.5
    # pedalled arpeggios over three octaves
    for root, vel in ((36, 60), (41, 75), (43, 90), (36, 105)):
        s.cc(t - 0.05, 64, 127)
        figure = [root, root + 7, root + 12, root + 16, root + 19, root + 24, root + 28, root + 31, root + 36]
        for i, m in enumerate(figure + figure[-2::-1]):
            s.note(t + i * 0.1, m, vel, 0.1)
        t += 17 * 0.1 + 0.6
        s.cc(t - 0.1, 64, 0)
    t += 1.0
    # final chord, pedal held, then the dampers fall
    s.cc(t - 0.1, 64, 127)
    for m in (24, 36, 48, 55, 60, 64, 67, 72, 76, 84):
        s.note(t, m, 110, 1.0)
    s.cc(t + 7.0, 64, 0)
    t += 10.0
    s.section("music", t0, t, "chorale, scales, arpeggios, final chord: refcompare.py material")

    s.section("sync_end", t, t + 2.0, "staccato C5 for drift")
    s.note(t, *SYNC)
    sync_end = t
    t += 3.0
    s.cc(t, 64, 0)                             # a last event marks the end
    return s, sync_start, sync_end, t


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default=".")
    ap.add_argument("--audio-name", default="calibration.wav", help="file name the manifest refers to")
    a = ap.parse_args()
    os.makedirs(a.out_dir, exist_ok=True)
    s, sync0, sync1, total = build()
    mid = os.path.join(a.out_dir, "calibration.mid")
    s.write(mid)
    with open(os.path.join(a.out_dir, "calibration_manifest.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["file", "midi", "vel", "start", "release", "end", "section",
                                          "sync", "sync_end"])
        w.writeheader()
        for n in s.notes:
            w.writerow({"file": a.audio_name, "midi": n["midi"], "vel": n["vel"], "start": f"{n['start']:.4f}",
                        "release": f"{n['release']:.4f}", "end": f"{n['end']:.4f}", "section": n["section"],
                        "sync": f"{sync0:.4f}", "sync_end": f"{sync1:.4f}"})
    with open(os.path.join(a.out_dir, "calibration_sections.json"), "w") as f:
        json.dump({"midi": "calibration.mid", "audio": a.audio_name, "sync": sync0, "sync_end": sync1,
                   "length": round(total, 3), "sections": s.sections}, f, indent=1)
    print(f"{mid}: {total / 60:.1f} min, {sum(1 for e in s.ev if e[2][0] == 0x90)} notes, "
          f"{len(s.notes)} in the manifest")
    for sec in s.sections:
        print(f"  {sec['start']:7.1f} - {sec['end']:7.1f} s  {sec['name']:10s} {sec['about']}")


if __name__ == "__main__":
    main()

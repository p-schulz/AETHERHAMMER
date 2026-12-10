#!/usr/bin/env python3
"""Writes docs/architecture.svg: the signal path of the model and where its
values come from. Plain SVG, no dependencies; run it after editing the boxes.

    python3 docs/make_architecture_svg.py
"""
import os
from xml.sax.saxutils import escape

W = 1280
FONT = "Helvetica, Arial, sans-serif"
LINE = 16          # line height of body text
PAD = 12

# fill / stroke per group
C = {
    "event": ("#f1f3f5", "#868e96"),
    "string": ("#fff4e6", "#e8590c"),
    "board": ("#ebfbee", "#2f9e44"),
    "rad": ("#e7f5ff", "#1c7ed6"),
    "out": ("#f3f0ff", "#7048e8"),
    "conf": ("#f8f9fa", "#495057"),
    "cal": ("#fff9db", "#f08c00"),
}

out = []


def box(x, y, w, title, lines, kind, h=None):
    fill, stroke = C[kind]
    if h is None:
        h = PAD + 18 + LINE * len(lines) + PAD - 4
    out.append(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="8" fill="{fill}" stroke="{stroke}" stroke-width="1.6"/>')
    out.append(f'<text x="{x + PAD}" y="{y + PAD + 13}" class="t">{escape(title)}</text>')
    for i, l in enumerate(lines):
        out.append(f'<text x="{x + PAD}" y="{y + PAD + 18 + 13 + i * LINE}" class="b">{escape(l)}</text>')
    return (x, y, w, h)


def arrow(x1, y1, x2, y2, label=None, dx=0, dy=-6, color="#495057", dash=False, anchor="middle"):
    d = ' stroke-dasharray="5 4"' if dash else ""
    out.append(f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{color}" stroke-width="1.8"{d} marker-end="url(#ah)"/>')
    if label:
        out.append(f'<text x="{(x1 + x2) / 2 + dx}" y="{(y1 + y2) / 2 + dy}" class="l" text-anchor="{anchor}">{escape(label)}</text>')


def path(d, label=None, lx=0, ly=0, color="#495057", dash=False, anchor="middle"):
    da = ' stroke-dasharray="5 4"' if dash else ""
    out.append(f'<path d="{d}" fill="none" stroke="{color}" stroke-width="1.8"{da} marker-end="url(#ah)"/>')
    if label:
        out.append(f'<text x="{lx}" y="{ly}" class="l" text-anchor="{anchor}">{escape(label)}</text>')


def section(y, title, sub):
    out.append(f'<text x="30" y="{y}" class="s">{escape(title)}</text>')
    out.append(f'<text x="30" y="{y + 18}" class="b g">{escape(sub)}</text>')


def mid(b, side):
    x, y, w, h = b
    return {"l": (x, y + h / 2), "r": (x + w, y + h / 2), "t": (x + w / 2, y), "b": (x + w / 2, y + h)}[side]


# ---- title -------------------------------------------------------------------
out.append(f'<text x="30" y="40" class="h">AETHERHAMMER: how a key press becomes sound</text>')
out.append(f'<text x="30" y="62" class="b g">One coupled physical model, computed in sub-blocks of 8 samples. Nothing is sampled; beats, '
           f'inharmonicity, two-stage decay and sympathetic resonance come out of the model.</text>')

# ---- A: signal path --------------------------------------------------------------
section(100, "Signal path (audio thread)", "solid arrows: audio-rate signals; the board feeds back into every string")

y1 = 136
ev = box(30, y1, 140, "Keys and pedals", ["MIDI note on / off,", "velocity, release", "velocity, sustain,", "una corda"], "event")
ham = box(215, y1, 215, "Hammer, one per key", ["Stulov felt: nonlinear,", "hysteretic; mass, stiffness,", "exponent per key; solved",
                                                 "implicitly with the string;", "velocity curve: MIDI → m/s"], "string")
st = box(475, y1, 340, "Strings: 88 choruses, 230 strings", [
    "A0–B5: digital waveguides (fractional delay,",
    "loss filter, 2–8 dispersion allpasses)",
    "C6–C8: modal, up to 24 modes per string",
    "1–3 strings per key, detuned unisons",
    "two planes: vertical drives the bridge,",
    "horizontal gives the aftersound",
    "dampers, half pedal, duplex rear segments",
    "optional worker threads (same output)"], "string")
bd = box(905, y1, 345, "Bridge and soundboard", [
    "4 bridge zones; orthotropic plate modes",
    "(low band); every sub-block the strings",
    "see the board's predicted response",
    "→ two-stage decay of unisons, coupling",
    "between keys, sympathetic resonance",
    "(undamped strings wake when the board",
    "drives them)"], "board")
arrow(*mid(ev, "r"), *mid(ham, "l"))
arrow(*mid(ham, "r"), *mid(st, "l"), "felt", dy=-8)
sx, sy, sw, sh = st
bx, by, bw, bh = bd
arrow(sx + sw, sy + 50, bx, by + 50, "bridge force", dy=-8)
arrow(bx, by + bh - 30, sx + sw, sy + bh - 30, "board velocity", dy=18)

y2 = 330
noi = box(30, y2, 260, "Action noises", ["finger on key, key bed, back check,", "pedal thump and rumble,", "damper kick and friction",
                                         "→ into case, board or strings"], "event")
path(f"M 100 {ev[1] + ev[3]} L 100 {y2}", "trigger", 108, ev[1] + ev[3] + 40, color="#868e96", dash=True, anchor="start")
low = box(320, y2, 210, "Board low band", ["plate modes radiate from the", "4 zones (monopole and", "dipole weights); board level"], "rad")
bass = box(550, y2, 200, "Bass path", ["each zone's bridge force,", "radHpHz … 250 Hz"], "rad")
bank = box(770, y2, 300, "Radiation bank, 250 Hz–16 kHz", ["32/48/64 resonators (by quality) colour",
                                                           "single partials; flat per third octave;",
                                                           "envelope: high-pass radHpHz,", "low-pass radLpHz / radLpOrder"], "rad")
case = box(1090, y2, 160, "Case and rim", ["6 resonant modes,", "driven by the board", "and action noises"], "rad")
# board -> the radiation paths
ry = y2 - 13                              # routing level between the rows (below the strings box)
path(f"M {bx + 40} {by + bh} L {bx + 40} {ry} L 425 {ry} L 425 {y2}")
path(f"M {bx + 40} {ry} L 650 {ry} L 650 {y2}")
path(f"M {bx + 40} {ry} L {bx + 40} {y2}")
out.append(f'<text x="{bx + 48}" y="{by + bh + 17}" class="l">zone forces and velocities</text>')
path(f"M {bx + 265} {by + bh} L {bx + 265} {y2}")

# sources bar
ysrc = 470
out.append(f'<rect x="320" y="{ysrc}" width="930" height="34" rx="8" fill="#e7f5ff" stroke="#1c7ed6" stroke-width="1.6"/>')
out.append(f'<text x="785" y="{ysrc + 22}" class="t" text-anchor="middle">4 radiating zone sources + 1 case source (positions on the instrument)</text>')
for b in (low, bass, bank, case):
    arrow(*mid(b, "b"), mid(b, "b")[0], ysrc)

y3 = 548
lid = box(320, y3, 340, "Lid and microphones", ["lid closed / half / open: mirror plane with",
                                                "rim diffraction and transmission; floor image;",
                                                "4 presets: Player, AB close, ORTF, Hall far;",
                                                "per-path delay and 1/r, directivity"], "out")
room = box(690, y3, 260, "Room", ["first-order wall reflections,", "8/16-line feedback delay network:", "reverb time, room size"], "out")
ster = box(980, y3, 270, "Stereo out", ["mic pan, M/S width,", "radiation EQ (instrument file),", "output gain → L / R"], "out")
arrow(490, ysrc + 34, 490, y3)
arrow(*mid(lid, "r"), *mid(room, "l"))
arrow(*mid(room, "r"), *mid(ster, "l"))

# ---- B: where the values come from -----------------------------------------------
yB = 700
section(yB, "Where the values come from", "dashed arrows: data, not audio")
yb = yB + 40
CW = 300
gr = box(30, yb, CW, "Built-in concert grand", ["anchor curves over the 88 keys", "(core/src/Instrument.cpp): scale, hammers,",
                                                 "losses, dampers, board, case, radiation"], "conf", h=96)
ins = box(30, yb + 122, CW, "Instrument calibration (JSON)", ["calibrated_grand.json, compiled into the",
                                                               "plugin and used by default; another file or",
                                                               "builtin via device.conf (instrument = …)"], "conf", h=96)
dev = box(370, yb, CW, "Device settings (device.conf)", ["per machine, not in the project: quality",
                                                          "ceiling, sub-block, modal split, worker",
                                                          "threads, instrument file"], "conf", h=96)
par = box(370, yb + 122, CW, "28 macro parameters", ["host-automatable, saved with the project;",
                                                      "defaults and program \u201cCalibrated Grand\u201d:",
                                                      "the values the calibration was fitted with"], "conf", h=96)
des = box(720, yb + 20, 260, "Coefficient design", ["control thread: string tables, dispersion", "fits, modal sets, board modes, bank,",
                                                     "mic paths, room; redone when a rebuild", "parameter changes, handed to the",
                                                     "audio thread without locks"], "conf", h=132)
bus_y = yb + 109                          # row gap: all four sources join here
gx1, gx2 = 350, 695                       # column gaps
for b in (gr, ins):
    yy = mid(b, "r")[1]
    path(f"M {b[0] + CW} {yy} L {gx1} {yy} L {gx1} {bus_y}", dash=True)
    out[-1] = out[-1].replace(' marker-end="url(#ah)"', "")
for b in (dev, par):
    yy = mid(b, "r")[1]
    path(f"M {b[0] + CW} {yy} L {gx2} {yy} L {gx2} {bus_y}", dash=True)
    out[-1] = out[-1].replace(' marker-end="url(#ah)"', "")
path(f"M {gx1} {bus_y} L {des[0]} {bus_y}", dash=True)
path(f"M {des[0] + 130} {des[1]} L {des[0] + 130} {room[1] + room[3]}", "coefficient sets", des[0] + 138, yB - 30,
     dash=True, anchor="start")

cal = box(1010, yb, 240, "Calibration (tools/python)", ["record calibration/calibration.mid", "on the reference piano, then:",
                                                        "measure.py: tuning, B, losses,", "dampers, decay, hammers",
                                                        "refcompare.py: microphones,", "room, radiation corners, EQ"], "cal", h=150)
cb = cal[1] + cal[3]
r2b = yb + 122 + 96
path(f"M {cal[0] + 150} {cb} L {cal[0] + 150} {r2b + 18} L {mid(par, 'b')[0]} {r2b + 18} L {mid(par, 'b')[0]} {r2b}",
     None, color="#f08c00", dash=True)
path(f"M {cal[0] + 60} {cb} L {cal[0] + 60} {r2b + 40} L {mid(ins, 'b')[0]} {r2b + 40} L {mid(ins, 'b')[0]} {r2b}",
     None, color="#f08c00", dash=True)
out.append(f'<text x="{cal[0] + 50}" y="{r2b + 13}" class="l" text-anchor="end">fitted parameter values (plugin defaults)</text>')
out.append(f'<text x="{cal[0] + 50}" y="{r2b + 35}" class="l" text-anchor="end">fitted instrument file</text>')

H = r2b + 58
svg = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" font-family="{FONT}">',
       "<defs><marker id=\"ah\" viewBox=\"0 0 10 10\" refX=\"9\" refY=\"5\" markerWidth=\"7\" markerHeight=\"7\" orient=\"auto-start-reverse\">"
       "<path d=\"M 0 0 L 10 5 L 0 10 z\" fill=\"#495057\"/></marker>"
       "<style>.h{font-size:22px;font-weight:700;fill:#212529}.s{font-size:16px;font-weight:700;fill:#212529}"
       ".t{font-size:13.5px;font-weight:700;fill:#212529}.b{font-size:12.5px;fill:#343a40}.g{fill:#6c757d}"
       ".l{font-size:11.5px;fill:#495057;font-style:italic}</style></defs>",
       f'<rect x="0" y="0" width="{W}" height="{H}" fill="#ffffff"/>'] + out + ["</svg>"]
path_out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "architecture.svg")
with open(path_out, "w") as f:
    f.write("\n".join(svg) + "\n")
print(f"wrote {path_out} ({W} x {H})")

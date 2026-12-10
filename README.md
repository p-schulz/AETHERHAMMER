# AETHERHAMMER

Virtual piano using physical modelling. Every sound comes from one coupled model:

- felt hammers,
- strings,
- the bridge,
- the soundboard.

Beats, inharmonicity, two-stage decay and sympathetic resonance emerge from the model. None of them is a post effect.

The first target is the Phosphor Machine host on a uConsole (Raspberry Pi CM4, Debian arm64). The plugin ships as VST3, with LV2, CLAP and a JACK standalone built from the same code.

## Status

| Area | State |
| --- | --- |
| Scale design (Mensur) | Concert grand, 88 keys:<br>• 8 single, 18 double and 62 triple choruses<br>• wound bass strings<br>• stretched tuning from partial matching |
| Hammer | Stulov felt model (nonlinear, hysteretic), solved implicitly with the string. Mass, stiffness and exponent vary per key. |
| Strings, A0–B5 | Digital waveguide:<br>• fractional delay with a Thiran allpass<br>• one-pole loss filter<br>• dispersion from 2–8 fitted biquad allpasses |
| Strings, C6–C8 | Modal (up to 24 modes per string), coupled to the bridge through its velocity |
| Unisons | Seeded detuning plus a shared bridge junction per chorus. This gives Weinreich two-stage decay. |
| Polarisations | Two planes per string. The vertical plane drives the bridge. The horizontal plane gets a share of the blow (`hHammer`) and is detuned by `hDetuneCents`. It drains through its own, stiffer bridge admittance (`hBridgeRatio`) and reaches the board only through bridge rocking (`hProjection`). This gives single strings an aftersound and adds to the unisons' two-stage decay. |
| Soundboard | Orthotropic plate modes (low band) with 4 bridge zones, feeding back to all strings. Radiation band: a parallel resonator bank (32/48/64 sections by quality, 250 Hz–16 kHz) driven by the resistive bridge velocity of each zone, with a 60 Hz high-pass and 7 kHz low-pass envelope; below the bank, each zone radiates its bridge velocity directly from 60 to 250 Hz. The bank's per-section input weights are scaled at design time until every zone's third-octave power (bass path included) follows the envelope, so its random layout colours single partials but leaves no broadband ripple (rms 0.1–0.6 dB from 250 Hz to 8 kHz at every quality; up to ±9 dB before). An optional radiation EQ from the instrument file (octave bands 31 Hz–8 kHz, 4th-order high-pass) filters the output. Knock: from C5 up, part of the hammer's contact force reaches the board directly (`boardKnock`). |
| Bridge bus | Hybrid: strings see the board's exact zero-input response over each sub-block plus the delayed in-block residual. At 8 samples the error against a sample-exact reference is −33 dB (plain delay: −19 dB). |
| Duplex scale | Rear string segment with 2 modes per key from C♯3 (key 30) up; length ratio 3.0–4.0 with ±1.2 % scatter, T60 0.8 → 0.3 s. Driven by the string's share of the bridge velocity. |
| Action noises | Finger on key, key bed, back check, pedal thump and rumble, damper kick on lift (staggered by key) and damper friction on landing. Noises go into the case, the board or the strings, never straight to the output. |
| Output chain | 4 board zones plus a case source with 6 modes. Lid (closed / half / open) as a mirror plane with rim diffraction and transmission, floor image, 4 microphone presets (Player, AB close, ORTF, Hall far), 3rd-order Lagrange path delays, first-order wall images and an 8/16-line Jot FDN with the level set from the diffuse-field ratio. |
| Dampers and pedal | Continuous half pedal, release velocity controls damper speed, damperless treble, silently held keys |
| Sympathetic resonance | Strings sleep and wake on energy thresholds. An undamped string wakes when the board drives it. |
| Plugin | DPF wrapper:<br>• 28 parameters, all implemented<br>• 5 programs<br>• versioned JSON state<br>• background coefficient design<br>• device config file |
| Threads | Optional worker threads for the string update (`workers` in `device.conf`, default 0). Output is the same, bit for bit, for any number of workers. See [Performance](#performance). |

Programs:

| Program | Lid | Microphones | Room |
| --- | --- | --- | --- |
| Concert Open | open | ORTF, 3 m | on, size 0.7, T 2.2 s |
| Grand Half | half | ORTF, 3 m | on |
| Grand Closed | closed | ORTF, 2.5 m | on, size 0.3, T 1.0 s |
| Studio Close | open | AB close, 1 m, width 0.9 | off |
| Eco Pi | open | ORTF, 3 m | off, quality Eco |

Lid, microphone and room parameters trigger a redesign of the output chain only (5–8 ms; up to about 25 ms for a 6 s reverb). The audio thread crossfades to the new chain over 60 ms.

## Download

[Releases](https://github.com/p-schulz/AETHERHAMMER/releases) carry the LV2 and VST3 plugins for Linux x86_64 and aarch64 (uConsole, Raspberry Pi 4/5; tuned for Cortex-A72). Unzip LV2 into `~/.lv2/` and VST3 into `~/.vst3/`. They need glibc 2.36 or newer (Debian 12, Raspberry Pi OS bookworm, Ubuntu 23.04 and newer); libstdc++ is linked in.

Releases also carry `calibrated_grand.json` (the same file as `instruments/calibrated_grand.json`): the built-in grand fitted to a recording of `calibration/calibration.mid` (strings, decay, hammers and radiation; see [Open items](#open-items), item 3). Save it, for example, as `~/.config/aetherhammer/calibrated_grand.json` and point `instrument =` in [`device.conf`](#device-configuration) at it. It was fitted with Velocity Curve 0.85, Mic Preset ORTF, Mic Distance 1.53 m, Soundboard 1.01, Lid Open, Room on, Reverb Time 0.65 s and Room Size 0.20. Its `comment` field lists these; an instrument file cannot set plugin parameters, so set them in the host.

The `release` workflow builds them in Debian 12 and attaches `instruments/*.json` when a tag `v*` is pushed (`git tag v0.1.1 && git push origin v0.1.1`), or by hand for an existing tag. Built on Ubuntu 24.04, as in CI, the plugins would need glibc 2.38 and GCC 13's libstdc++, which Raspberry Pi OS does not have.

## Build

Requirements: CMake ≥ 3.22, Ninja, GCC 12+ (C++20). The core has no dependencies.

```bash
git submodule update --init --recursive
```

```bash
cmake --preset release && cmake --build build/release
```

```bash
ctest --test-dir build/release -LE long
```

| Preset | Contents |
| --- | --- |
| `release` / `debug` | Core library, tests, `aether-render`, `aether-bench` |
| `plugin` | All of the above plus VST3, LV2, CLAP, the JACK standalone and the CLAP smoke test (`build/plugin/bin/`) |
| `uconsole` | Cross build for aarch64 with `-mcpu=cortex-a72` (needs `g++-aarch64-linux-gnu`). If `qemu-user` is installed, ctest runs the aarch64 binaries under emulation. Set `AETHER_SYSROOT` for a Debian sysroot. |

Install for Phosphor by copying `build/uconsole/bin/aetherhammer.vst3` to `~/.vst3/`. LV2 bundles go to `~/.lv2/`, CLAP files to `~/.clap/`.

### Device configuration

Quality ceiling and engine layout are device settings, not project settings. A project saved on a laptop at quality High therefore plays on the uConsole at that device's ceiling. The project keeps the requested value.

The file is `~/.config/aetherhammer/device.conf` (or `$XDG_CONFIG_HOME/aetherhammer/device.conf`):

```
max_quality = standard   # eco | standard | high
sub_block = 8            # bridge bus delay in samples (1..32)
modal_from_key = 64      # first key (0 = A0) using modal strings
workers = 0              # extra threads for the string update (0..7; same output)
worker_spin_us = 300     # idle workers spin this long before they sleep
instrument = ~/.config/aetherhammer/grand.json   # optional instrument override file
```

## Tools

| Tool | Purpose |
| --- | --- |
| `aether-render` | Offline rendering to float WAV.<br>• `--scenario c4\|scale\|chord\|pedal\|repetition\|velocities\|sympathetic`<br>• `--score file.txt` (lines `t on|off|cc|silent a [b]`)<br>• `--midi file.mid` (Standard MIDI File, all channels, CC 64/66/67), `--events-out` writes the score<br>• `--param symbol=value`, `--rigid` (no soundboard)<br>• `--instrument file.json` instrument override file<br>• `--batch file.txt` many independent notes with one design<br>• `--dump` prints the per-key design table, `--dump-json` the per-key model values |
| `aether-bench` | Realtime load for idle, typical and worst-case (pedal, 10-key ff clusters) at all three quality levels.<br>Reports mean load, p99 and max block time, ns per sample, and cycles per sample with `--cpu-ghz`.<br>`--workers N` uses worker threads (load is then the audio thread's wall time), `--realtime` paces blocks like a host does, `--worker-spin-us` sets the workers' spin time.<br>`AETHER_BENCH_MAXAT=1` also prints when the slowest block occurred. |
| `aether-clap-smoke` | Minimal CLAP host. It checks background design, note playback, a rebuild during playback, and state round-trip. |
| `tools/python/refcompare.py` | Compares a render against a recording of the same MIDI and tunes parameters to it. See [Calibration against recordings](#calibration-against-recordings). |
| `tools/python/measure.py` | Measures a piano from single-note recordings and fits the instrument description to it. See [Instrument description](#instrument-description). |
| `tools/python/calibration_midi.py` | Writes the calibration MIDI file, its note manifest and section list. See [Calibration recording](#calibration-recording). |
| `tools/python/analyze.py` | `partials`: fits f0 and B, reports cents error and T60 per partial.<br>`decay`: Schroeder T20 and T30.<br>`design`: summarises a `--dump` table.<br>Needs NumPy and SciPy. |

Example:

```bash
./build/release/tools/render/aether-render --scenario c4 --out c4.wav
```

```bash
python3 tools/python/analyze.py partials c4.wav --midi 60 --t60
```

## Calibration against recordings

`tools/python/refcompare.py` renders a MIDI file, aligns a recording of the same performance to it and compares the two on features, not on waveforms. Two different pianos never match sample by sample; features say which parameter set is closer.

| Feature | Measured on | Mostly moved by |
| --- | --- | --- |
| `ltas` | Third-octave long-term spectrum, mean removed | mic distance, lid, board level |
| `spectro` | Third-octave band energies frame by frame, level offset removed | everything |
| `vel_slope` | Attack level against MIDI velocity, per register (isolated onsets only) | `vel_curve` |
| `brightness` | Attack spectral centroid / f0, per register, soft and loud | `inton_*`, `strike_point` |
| `decay` | Decay rate of the strongest of partials 1–3 on held notes with no new onset for 0.7 s | string losses (not a macro parameter yet) |
| `free_decay` | Broadband decay in the 0.4 s after the last damper falls | `reverb_time`, `room_size` |

Notes, onsets and damper times come from the MIDI events, so polyphony only hides material, it does not corrupt it. Features with too few samples are reported as `n/a` and left out of the cost.

```bash
python3 tools/python/refcompare.py compare --ref take.wav --midi take.mid --start 0 --end 90
```

```bash
python3 tools/python/refcompare.py tune --ref take.wav --midi take.mid --end 90 --config tools/python/tune_room.json --log room.csv --out room.json
```

```bash
python3 tools/python/refcompare.py tune --ref take.wav --midi take.mid --end 90 --config tools/python/tune_instrument.json --log inst.csv --out inst.json
```

Tune in two stages. `tune_room.json` fits microphones, room and board level first. Copy its result into `fixed` of `tune_instrument.json`, which then fits velocity curve, intonation, strike point and duplex. Otherwise the optimiser uses the hammers to fix room colour.

`eq` fits the instrument file's radiation EQ (`case.eqDb`, nine octave-wide peaking filters at 31.25 Hz × 2^i; `case.eqHpHz` with `--hp`, a 4th-order high-pass) to the long-term spectrum of one or more `--window START:END`, each counted equally. Each round renders every window and solves for the gains against the EQ's analytic response. The EQ is linear and filters the output, so that response predicts the change exactly. It is compared against a Welch spectrum with 1.5 Hz bins: the frame analysis's lowest third octaves hold one 11.7 Hz bin each and mostly collect the stronger partials above them. A weak prior keeps gains near 0 dB, and the reference's power-weighted mean gain stays at 0 dB, so the level does not change.

```bash
python3 tools/python/refcompare.py --instrument grand.json eq --ref take.wav --midi calibration/calibration.mid --window 3.5:346.9 --window 652.3:697.2 --param vel_curve=0.85 --instrument-out grand_eq.json
```

Besides the macro parameters, a config can tune fields of the instrument file's `case` and `board` sections: name them `case.<field>` or `board.<field>` (for example `case.radLpHz`, `board.modalMass`). Each render then gets a copy of `--instrument` with those fields replaced. `tune --instrument-out file.json` writes the best fields on top of `--instrument`; the macro parameters go to `--out` as before. `tune_mic_room.json` uses this for the radiation envelope's corners (`case.radHpHz`, `case.radLpHz`, `case.radLpOrder`) together with microphones and room.

The optimiser is bounded Nelder–Mead over normalised parameter ranges, starting from a simplex with steps of 25 % of each range (`"method": "powell"` is available). Powell did worse in the self-test: `vel_curve` and `board_level` partly compensate `inton_mid`, and it spent its budget on fine line searches. Each evaluation re-renders the window, so cost per step is the design time (about 3 s when a rebuild parameter changes) plus the render. 90 s of music gives roughly 15 s per step; 150 steps take 30–40 minutes.

`selftest` renders a 40 s synthetic reference with `vel_curve` 1.6, `inton_mid` 0.5 and `board_level` 1.4, then tunes from the defaults. After 60 evaluations (8 minutes) it finds 1.586, 0.478 and 1.398, at most 1.1 % of the range off. This only shows that the features and the optimiser can identify these parameters; it says nothing about a real piano. `selftest --quick` (in CI) checks that a render compared with itself costs 0. Alignment finds a 1.234 s offset in a 44.1 kHz, 16-bit, noisy copy to within 0.1 ms.

Recommended reference: [MAESTRO](https://magenta.tensorflow.org/datasets/maestro) (Yamaha Disklavier, MIDI and audio aligned to about 3 ms, CC BY-NC-SA 4.0). Its velocities are the Disklavier's own measurement, so `vel_curve` has to be fitted, not assumed. Its recordings include the hall, so tune the room first.

Limits:

- Tunable here: the 28 macro parameters and the `case` and `board` fields of the instrument file. String losses, tuning, inharmonicity, strike point, dampers and hammers come from single notes instead; see [Instrument description](#instrument-description).
- The reference piano is a different instrument (scale, felt, room). The optimum is the closest macro setting, not a match.
- Alignment is a constant offset. Recordings that drift against their MIDI need `--start`/`--end` windows of a few minutes or less (at 30 ppm, 3 minutes drift by 5 ms).
- `--instrument file.json` (before the subcommand) loads an instrument override for every render, so the macro parameters are tuned on top of a `measure.py` fit.

### Instrument description

The built-in concert grand is a set of anchor curves over the 88 keys (`core/src/Instrument.cpp`). An override file changes them without recompiling. Load it with `aether-render --instrument file.json`, or in the plugin with `instrument =` in `device.conf`. The format is documented in `core/include/aether/InstrumentFile.h`:

```json
{
  "schema": 1,
  "name": "Calibrated grand",
  "keys": {
    "t60Fund":     {"scale": [[0, 0.9], [39, 1.1], [87, 1.0]]},
    "hammer.mass": {"set":   [[0, 0.011], [87, 0.004]]},
    "tuneCents":   {"add":   [[0, -4.0], [87, 6.0]]},
    "B":           {"scale": [[20, 1.2], [60, 0.9]]}
  },
  "board": {"lossFactor": 0.025}
}
```

Curves are `[key, value]` anchors (key 0 = A0), interpolated between anchors and held constant beyond the first and last. `B` is a target: the core diameter is solved so that the string has that inharmonicity. `tuneCents` adds to the computed stretch tuning. Unknown fields and malformed documents are rejected, and the instrument stays unchanged.

`tools/python/measure.py` fits such a file to single-note recordings:

```bash
python3 tools/python/measure.py scan samples/ --out notes.csv
```

```bash
python3 tools/python/measure.py fit notes.csv --out grand.json
```

`scan` reads note names (C4, Db5, A#0) and dynamics (pp…ff, or Salamander-style v1…v16) from file names. It splits files that contain several notes and writes a manifest (file, midi, vel, start, release, end). Check the manifest by hand. WAV and AIFF are read directly; convert FLAC first.

| Field | Measured as | Self-test, clean / −70 dB noise (median, 90th percentile) |
| --- | --- | --- |
| `B` | Stiff-string fit of the partial frequencies | 0.45 % / 0.41 %; p90 4.4 % / 5.0 % |
| `tuneCents` | f1 against the model's stretch; the common offset goes to `tuning_a4` | 0.12 c / 0.08 c; p90 0.5 c |
| `bridgeImpedance`, `t60Fund` | Decay of the fundamental 0.3–1.3 s after the onset (`verticalLoss`: both fields move by the square root of the ratio). `decay` then fits the whole envelope. | checked as the envelope (below) |
| `t60At4k` | Decay rate against f² over the partials up to 6 kHz, read at 3 kHz | 10 % / 18 %; p90 36 % / 41 % (keys below 2 kHz) |
| `damperT60` | Broadband decay after release (needs notes released after about 1 s) | 1.3 % / 1.0 %; p90 18 % / 4 % |
| `strikeRatio` | Comb notches \|sin(πnβ)\| in the initial partial levels (needs ≥ 10 partials: bass and tenor) | 4.4 % / 4.4 %; p90 6.5 % / 6.1 % |

How the fit works: every quantity is measured twice with the same code, on the recording and on an AETHERHAMMER render of the same note (same key, velocity, hold time). The override is corrected by the ratio, smoothed across keys. Estimator bias cancels that way, and the measured values never have to equal the model's spec values. The render is measured over the same partials and dB ranges as the recording, so a noise floor in the recording does not bias the decays. Later iterations divide the correction by the sensitivity measured in the previous one (a secant step). That matters for the decays: the bridge carries part of the loss, so the measured decay moves only 0.4–0.7× as far as `t60Fund` or `t60At4k`.

`selftest` renders a reference with a known instrument and fits it back from the default grand: 3 `fit` iterations, then 4 `decay` sweeps (about 11 minutes on 4 cores). The known instrument changes B, string loss, bridge impedance, the horizontal plane's bridge ratio and hammer share, high-band loss, damper, strike point and tuning. The table above lists the errors. Bridge, string loss and horizontal plane are not separable field by field: several combinations give the same sound. They are checked on the result instead, the envelope of the fundamental over the hold: RMS 0.40 dB / 0.42 dB median, 1.2 dB / 1.1 dB p90 per key. `strikeRatio` was recovered to 0.3 % while the known instrument differed only in the fields `fit` measures. The bridge and hammer-share differences now in it shift the notch estimate in the bass. `--noise-db -70` turns the reference into 44.1 kHz, 16-bit audio with a noise floor first. `--decay-sweeps 0` skips `decay`.

Not fitted (reported only): beat rates, because in the model they come from bridge coupling as much as from unison detuning; and duplex peaks, which are too weak to find in most notes. The soundboard is not measured.

`decay` fits what a ratio step cannot: the two-stage envelope of the fundamental. A struck string first drains quickly into the bridge (prompt sound). What is left decays slowly (aftersound). That remainder is the horizontal plane plus the antisymmetric motion of the unison strings, which barely moves the bridge. Level and rate of both stages depend on four fields at once, and a render without a late stage gives nothing to take a ratio of. So `decay` renders all held notes for every trial and fits four log2 factors per key directly on the envelope:

| Factor | Mainly moves |
| --- | --- |
| `bridgeImpedance` | the early drain (prompt sound) |
| `hHammer` | the aftersound's level |
| `hBridgeRatio` | the horizontal plane's own drain |
| `t60Fund` | the string's internal loss, the only drain of the antisymmetric unison motion |

The envelope is the fundamental's energy in 0.25 s frames, relative to the attack peak. Where the reference decays too fast for 8 such frames (the top octave) the frames are 0.1 s. Frames count down to 10 dB above the reference's noise floor or 60 dB below the peak. The cost is the mean squared difference in units of 2 dB. All keys move in lockstep: one render of all held notes per trial direction, 8 directions per sweep, and a key's steps halve when it does not improve. A weak penalty on the log2 steps between neighbouring keys (0.05 per squared step) keeps a key from chasing its beat phase with implausible values. On 4 cores one trial of 45 notes takes about 20 s; 8 sweeps take 25 minutes. The fitted factors are not smoothed across keys: each chorus has its own detuning and so its own beat pattern, and smoothing doubled the error. Keys between the fitted ones interpolate the factors.

`hammers` fits per key the hammer stiffness (a factor on `hammer.forceAt1mm`), felt exponent (an offset on `hammer.p`) and mass (a factor on `hammer.mass`, 0.5–2.8×), plus the global `vel_curve` parameter, to a velocity series (the `velocity` section). It compares three features. The first two are compared as they change over velocity, each with its mean removed: the fundamental's level 50–350 ms after the onset, and the attack brightness (energy from max(1.5 f0, 300 Hz) to 12 kHz against the energy below, in the first 100 ms). The third is the shape of the attack's partial spectrum: the strongest partial in each third octave from 250 Hz to 12.7 kHz in the first 100 ms, at each velocity, with the median difference removed (units of 4 dB, clipped at ±15 dB). Partials are located with the model's f0 and B. Where the reference is more than 60 dB below its strongest partial (its noise floor), only a render that is louder counts. Without the third term the stiffness was free by a factor of 30: the level and brightness shapes hardly depend on it, and the fit left the bass and the treble hammers 27–32× too stiff, which sounds plucked, like a harpsichord. Absolute level is left out: it depends on the microphones. For keys from 250 Hz up, the absolute attack brightness counts as well (`--abs-weight`, default 0.5; units of 3 dB, clipped at ±15 dB). The envelope term gives the fundamental a single band with the median removed, so a treble key whose fundamental sat 20 dB under its partials cost little; and without the mass, stiffness and exponent could not lower partial 2 without widening the dynamics. In the treble the contact time sets partial 2: at C6 a 0.67 ms contact puts it 10 dB under the fundamental, the reference has 33 dB; a contact of about one period puts it near the pulse's first spectral zero. The contact time scales with the hammer's mass. `--keep-mass` fits stiffness and exponent only. A weak prior (0.02 per squared log2 factor) keeps stiffness and mass off the search bounds. The search is the same lockstep pattern search, with `vel_curve` tried at ×0.85 and ÷0.85 after each sweep. `--env-weight` sets the weight of the third term (default 0.5, 0: shapes only). `--keep-vel-curve` holds `vel_curve` at the `--vel-curve` value; at full weight and a free curve the fit traded the bass dynamic range (24 dB in the reference, 17.5 dB in the render) for the envelope.

Recording a calibration set by hand: per key (every 2–3 keys is enough), one note at mf left to ring for at least 5 s in the bass and 2 s in the treble, and one note released after 1 s. Use close microphones in a dry room; reverberation lengthens the measured decays and hides the damper. Easier: play the calibration MIDI below.

### Calibration recording

`calibration/calibration.mid` (11.7 minutes, generated by `tools/python/calibration_midi.py`) holds everything both tools need in one take. Play it on the reference instrument and record the result.

| Section | MIDI time (s) | Content | Used by |
| --- | --- | --- | --- |
| `sync` | 1.0–3.0 | Staccato C5; another one at 697.2 | offset and clock drift |
| `ring` | 3.5–346.9 | Every 2nd key at velocity 80, held 10 s (bass) to 3 s (treble) | `measure.py`: tuning, B, string losses, two-stage decay (`decay`) |
| `damper` | 346.9–429.9 | Every 3rd key, released after 1 s | `measure.py`: dampers |
| `velocity` | 429.9–621.9 | 8 keys (C1…A7) × velocities 16…127 | `measure.py hammers`: hammers, velocity curve; `refcompare.py`: intonation |
| `repetition` | 621.9–634.3 | C4 repeated every 0.5…0.08 s | listening check of the action |
| `pedal` | 634.3–652.3 | Pedalled chord with free decay; the same chord with and without una corda | listening check, `free_decay` |
| `music` | 652.3–697.2 | Original chorale, scales, arpeggios, final ff chord | `refcompare.py`: tone colour, microphones |

`calibration_manifest.csv` lists the 138 measurable notes with their MIDI times; `calibration_sections.json` lists the section windows.

Recording rules:

- Dry: no reverb, room or ambience microphones, no convolution, no delay effects. Close microphones or the instrument's close/player perspective.
- No limiter, compressor, EQ or normalisation per note. One overall gain is fine; peaks should stay below −3 dBFS on the final chord.
- Keep the start: the first sync note finds the offset, the last one the clock drift. Any constant latency is fine. Do not cut, fade or time-stretch the file.
- One continuous take, 44.1 or 48 kHz, 24 bit, WAV, mono or stereo. Keep the noise floor low; the soft treble notes sit 40–50 dB below the loudest ones.
- Fixed tuning and velocity curve on the reference for the whole take. Note the reference's A4 and velocity curve setting.
- A sample library with no release samples or a short sample length makes the ring and damper sections meaningless for those keys; check that held notes actually ring for the full hold time.

Then, in this order:

```bash
python3 tools/python/measure.py fit calibration/calibration_manifest.csv --audio take.wav --offset auto --sections ring,damper --out strings.json
```

```bash
python3 tools/python/measure.py decay calibration/calibration_manifest.csv --audio take.wav --offset auto --instrument strings.json --out decay.json
```

```bash
python3 tools/python/measure.py fit calibration/calibration_manifest.csv --audio take.wav --offset auto --sections ring,damper --instrument decay.json --fields t60At4k,damperT60 --iterations 2 --out strings2.json
```

```bash
python3 tools/python/measure.py hammers calibration/calibration_manifest.csv --audio take.wav --offset auto --instrument strings2.json --out grand.json
```

```bash
python3 tools/python/refcompare.py --instrument grand.json tune --ref take.wav --midi calibration/calibration.mid --start 652.3 --end 697.2 --config tools/python/tune_dry_mic.json --out mic.json
```

For a take with room sound, use `tune_mic_room.json` instead. It also fits the room and the radiation corners, which it writes into the instrument file:

```bash
python3 tools/python/refcompare.py --instrument grand.json tune --ref take.wav --midi calibration/calibration.mid --start 652.3 --end 697.2 --config tools/python/tune_mic_room.json --out mic.json --instrument-out grand_mic.json
```

```bash
python3 tools/python/refcompare.py --instrument grand.json tune --ref take.wav --midi calibration/calibration.mid --start 429.9 --end 621.9 --config tools/python/tune_dry_instrument.json --out inton.json
```

`--offset auto` finds the first sync note in the take and corrects all manifest times by the measured offset and drift (printed as `sync: recording lags the MIDI by … ms, clock ratio …`). After syncing, onsets are searched only within ±30 ms of the expected time, so a soft attack cannot be mistaken for the previous note's tail. `decay` changes the bridge and string losses that also set the high partials' decay, so the second `fit` corrects `t60At4k` and `damperT60` on top. `hammers` prints the `vel_curve` to use with `grand.json`; put it into `fixed` of both refcompare configs. Copy `mic_distance` and `board_level` from `mic.json` into `fixed` of `tune_dry_instrument.json` before the last step (with `tune_mic_room.json`, also `room_on`, `reverb_time` and `room_size`, and continue with `grand_mic.json`). With `--start`, refcompare renders only from 3 s before the window (pedals and held keys carried over), so a step costs the window length, not the whole file.

Check on a stand-in take (this engine's own render, delayed by 237 ms, 30 ppm clock drift, 44.1 kHz, 16 bit, noise at −80 dB): the sync finds +237.2 ms and +31 ppm. Onsets land within 1.4 ms (median) of their expected times; the largest deviations, 16–25 ms, are the slow soft attacks at velocity 16. One `fit` iteration returns corrections of 0.99–1.02 and a pitch offset of −0.05 cents. refcompare on the velocity and music windows reports all features within 1 % and a cost of 0.3–0.5 (the remainder is LTAS above 5 kHz, where the stand-in's noise sits).

Both tools ignore what the recording's noise floor hides: third-octave bands less than 3 dB above the floor are left out of `ltas` (`--` in the report), attacks less than 6 dB above what sounded before are left out of `vel_slope` and `brightness`, and free decays are fitted only down to 10 dB above the floor. The simulation is analysed with the reference's choices.

## Validation (tests/test_main.cpp)

`aether-tests` runs these checks (215 in total). All pass on x86-64. Physics tests run with the room and the action noises off.

| Test | Criterion | Result |
| --- | --- | --- |
| partials | Stiff-string law, n ≤ 20 and f ≤ 8 kHz, < 1 cent. Rendered for 10 keys from A0 to C7; dispersion fit error checked for every waveguide key. | Worst rendered: 0.38 cent. Worst fit RMS: 0.79 cent (key 50). |
| decay | T60 of the fundamental within ±10 % of the design value | within ±5 % |
| hammer | Contact time falls and spectral centroid rises with velocity (bass and mid) | monotone |
| unison | Two-stage decay with bridge coupling | C4: 14.0 dB/s early, 4.9 dB/s late |
| polarisation | Unisons in tune (Chorus Width 0), C3 and F6. With one plane the note decays in one stage. With the second plane (`hHammer` 0.5, `hProjection` 0.3) the late decay is at least 1.5× slower than the early one, and slower than with one plane. Zero coupling and zero hammer share are bit-identical to one plane. | C3: early/late 8.5/8.5 → 7.7/4.9 dB/s; F6: 32.8/33.3 → 27.2/16.5 dB/s |
| sympathetic | Silently held C3 rings when C4 is struck | +265 dB vs. damped |
| passivity | Pedal down, 8 s of random notes, then free decay. Energy must fall with no watchdog resets. `--long` runs 600 s. | passes |
| determinism | Two renders are bit identical | passes |
| realtime | No heap allocation inside `process()` (global operator new is counted) | 0 |
| state | JSON round trip, coefficient hand-over | passes |
| subblock | Hybrid bus at 8 and 16 samples against sample-exact coupling: error < −20 dB, f1 < 0.1 cent, decay < 1 %, sympathetic energy < 0.5 dB | 8: −33.4 dB, 16: −22.2 dB |
| output | ORTF 1.5 → 6 m loses 8–16 dB; closed lid quieter and darker; measured T60 within 0.8–1.25× nominal; room-off tail < −20 dB; no click on lid change | −11.7 dB; −5.9 dB (centroid 606 → 490 Hz); 1.14 s / 3.27 s for 1 s / 3 s |
| noise | Each noise relative to a forte C4 (parameter at 1.0): key + key bed, back check, damper landing, pedal press and release, damper lift with held keys. A pedal without noise is exactly silent. | −31, −36, −39, −28 / −50, −30 dB |
| midi | Standard MIDI File reader: tempo map across tracks, running status, velocity-0 note-off, pedal CC, garbage rejected | passes |
| instrument | Override file: scale/set/add curves, log interpolation, B targets to 1e-6, tuning offset reaches the designed strings (10.000 c), 9 malformed documents rejected without side effects | passes |
| duplex | E5 duplex at 2.8–4.3 × f0, raised by the Duplex parameter, difference 12–50 dB below the note | 3.46 × f0, −37 dB |

## Performance

Measured with `aether-bench` on the development container: shared Intel Xeon at 2.3 GHz, 48 kHz, 128-frame blocks, one thread. These are not uConsole numbers. Per the plan, the CM4 gate counts only when measured on the device.

Two string planes (the default):

| Quality | Typical (% of one core) | Worst case (% of one core) | Worst case, ns per sample |
| --- | --- | --- | --- |
| Eco | 16.0 | 34.7 | 7230 |
| Standard | 16.9 | 38.5 | 8030 |
| High | 18.3 | 54.3 | 11320 |

One plane (`aether-bench --one-plane`), same session:

| Quality | Typical (% of one core) | Worst case (% of one core) | Worst case, ns per sample |
| --- | --- | --- | --- |
| Eco | 10.7 | 20.0 | 4170 |
| Standard | 10.4 | 24.9 | 5200 |
| High | 12.6 | 29.4 | 6120 |

Means of two runs. Numbers include the full output chain (room on), duplex and action noises. The output chain costs about 200 ns per sample even when idle; duplex and noises add roughly 10 % in the typical scenario. The container ran about 25 % slower in this session than in earlier ones (the one-plane engine measured 7.6 % typical then). Interleaved runs of the previous version and the one-plane engine agree within noise (Standard typical 9.7–9.9 % both), so the second plane costs nothing when it is off and about 1.7× when it is on.

The worst case at Standard is about 18.5k cycles per sample with two planes and 11–12k with one (the plan estimated 17.6k). The Cortex-A72 typically needs 2–3× as many cycles. Scaled from the earlier, quieter one-plane measurement (7.8k cycles), the Standard worst case on the CM4 at 1.5 GHz is 85–130 % of one core with two planes (50–75 % with one). The worst case therefore needs worker threads or a cheaper horizontal plane on the device. This is an estimate, not a measurement.

### Worker threads

`workers = N` in `device.conf` (or `EngineOptions::workers`) splits the string update over the audio thread and N worker threads. The strings are about 90 % of the work, and within one sub-block (8 samples) every key reads only the board's prediction and its own state. Each sub-block, the awake keys are cut into contiguous ranges of about equal cost: modal treble keys cost up to 3× a bass key. Everything per key happens on the thread that owns its range, including damper motion, string-side noises (each key has its own generator) and the sleep test. The audio thread then sums the keys' forces into the bridge zones in a fixed order, so the output is the same, bit for bit, for any number of workers (test `workers`).

Two layouts that did not work, for the record. Keys handed out one by one, or interleaved over the threads, were slower than one thread: neighbouring keys share cache lines and prefetch streams, and every sub-block moved them between cores. With one worker, each half of the keys then took longer than all keys on one thread. The same happened while the audio thread still did per-key bookkeeping before and after the parallel part.

Worst case, audio-thread load per block (% of the block period), blocks paced like a host calls them, same container:

| Workers | Eco | Standard | High |
| --- | --- | --- | --- |
| 0 | 22.5 | 24.5 | 32.1 |
| 1 | 17.5 | 18.6 | 23.9 |
| 2 | 15.1 | 16.3 | 18.7 |
| 3 | 12.0 | 13.9 | 15.4 |
| 3, `worker_spin_us = 3000` | 10.6 | 10.7 | 13.8 |

Typical scenario with 3 workers: 6.8–7.0 % (9.8–11.8 % without). Idle workers spin for `worker_spin_us` (default 300 µs) and then sleep. Each `process()` call wakes them first, but on this VM part of a block still runs before they are back. A spin longer than the block period (2.7 ms at 128 frames) keeps them awake while audio runs: 15–25 % faster again, at the price of cores that never idle. Without the pacing (`aether-bench` without `--realtime`) 3 workers reach 8.7/11.0/16.7 %. On the CM4 the Standard worst case would drop from the estimated 85–130 % of one core to roughly 50–75 % with 3 workers; whether its four A72 cores scale like this container is open until it is measured there.

Max block times on the container sometimes exceed 100 %. Those spikes come from the VM scheduler: they occur at random times, even in the idle scenario. p99 stays below 32 %.

## Design notes

- **Dispersion uses biquad allpasses, not first-order cascades.** A cascade of identical first-order allpasses cannot match stiff-string group delay to within 1 cent over 20 partials; in the bass it was off by about 30 cents. Instead, 2–8 second-order sections (pole radius ≤ 0.99) are fitted by Levenberg-Marquardt, directly on the cents error of the full loop. The fit includes the integer delay and the Thiran coefficient that the loop will actually use. Seeded restarts keep the design deterministic. A fit worse than 0.3 cent gets more restarts.
- **Design time.** A cold design of all 88 keys takes about 2.7 s on x86, likely 6–10 s on the CM4. The plugin designs on a control thread and outputs silence until the first set is ready. Later parameter changes reuse a process-wide memo and per-engine warm starts. Rebuild parameters are tuning, intonation, strike point, chorus width, stretch, string length and quality.
- **Bridge bus.** Strings are processed one sub-block at a time (default 8 samples), so they cannot see each other's forces inside it. At the start of each sub-block the engine predicts the board's zero-input response for the whole sub-block exactly from the modal state. The strings see that prediction plus the in-block residual (actual minus predicted) of the previous sub-block. Pure prediction drops the board's reaction to the current forces: it loses damping and is unstable from 16 samples on. A plain delay doubles the phase error. The hybrid keeps the passivity of the delay and the accuracy of the prediction. Stability still needs passive string terminations (|loss filter| < 1) and a passive board admittance; the passivity test exercises this. `EngineOptions::busMode` selects delayed (0), predicted (1) or hybrid (2, default).
- **Second polarisation.** Each string has a second, horizontal waveguide (or mode set) with its own delay line, Thiran coefficient and dispersion, detuned by `hDetuneCents`. At the bridge the two planes meet the board through one junction per chorus. The vertical termination moves with `u = yR·Fv + vb`: the bridge's resistive admittance `yR = 1/bridgeImpedance` plus the board velocity `vb`. The horizontal one moves with `vH = κ·vb + yH·Fh`, where `yH = 1/(hBridgeRatio·bridgeImpedance)` and κ = `hProjection`. The board receives `Fv + κ·Fh`. The coupling is reciprocal (κ both ways), so the junction stays passive. The hammer drives the horizontal plane with the share `hHammer` of its force, at the same contact point. An earlier version projected the horizontal plane onto the vertical bridge resistance (rank 1). Its slow mode then exerted no vertical force at all, and no aftersound was audible. `EngineOptions::horizontal = false` (or `aether-bench --one-plane`) removes the plane; with κ = 0 and `hHammer` = 0 the output is bit-identical to one plane.
- **Output chain.** Each board zone radiates its low band from the plate modes (weighted per zone by mode shape and parity efficiency) and its radiation band from a resonator bank with fixed log-spaced poles, 250 Hz–16 kHz (8 sections per octave at Standard). Each section is weighted with the target envelope at its frequency (first-order high-pass at `radHpHz` = 60 Hz, low-pass of order `radLpOrder` = 1 at `radLpHz` = 7 kHz), then each zone is normalised to the envelope's energy. Below the bank, each zone radiates its resistive bridge velocity directly through a one-pole low-pass at the bank's start and a second-order high-pass at `radHpHz`, with the gain `bassGain` (2). Earlier versions only normalised the bank's energy, so it radiated flat up to 16 kHz, and had nothing below 250 Hz but the plate modes: against the reference take, bass partials at 60–250 Hz came out 15–30 dB short (the plate modes' monopole weights radiate little above 100 Hz) and 8–13 kHz up to 45 dB hot. Starting the bank itself at 50 Hz fixed the level but spread the same sections over 8.3 octaves; the coarser colouring put a 25–30 dB notch on C5's fundamental and misled the strike-point fit. The low band's radiation weights and the case drive are normalised to a reference modal mass of 20 kg, so `modalMass` sets the coupling (how fast strings drain into the board, how strongly it drives other strings), not the radiated level. Bank sections have a home position on the board (Gaussian over the zones) and random signs, so the zones decorrelate above a few hundred Hz. Every source reaches every microphone on up to 3 paths: direct, lid (or rim diffraction and transmission when closed) and floor. Path gains include distance, mic pattern and a one-pole air/lid low-pass (closed lid: half amplitude, 400 Hz; floor path from the board's underside: 1.5 kHz); delays use 3rd-order Lagrange interpolation, with the common delay removed (latency 0). The room adds 5 first-order wall images per mic from an omni room feed, then a Jot FDN with Hadamard mixing and first-order absorption. Its level comes from the diffuse-field ratio 16πT/(0.161V) times a pattern factor; the design simulates the FDN impulse response once to calibrate it.
- **Duplex.** The rear segment between bridge and hitch pin is a 2-mode resonator per key with the string's tension and mass per length. Its physical reaction on the bridge (bridge share, gain = Duplex) is small: −54 dB at full setting. Real duplexes are louder because the bridge pin passes string motion across, which a point junction omits. A radiation-only share (28 × Duplex) goes to the high-band bank and not into the bus, so it cannot destabilise the coupling. The duplex is driven by the string's own share of the bridge velocity. Driving it with the board share made it radiate the sub-block bus error of every sympathetic string (error at D = 8 rose to −25 dB).
- **Action noises.** A 32-voice pool of short noise bursts through fixed resonators: key bed (190/450/1100 Hz), back check (310/760/1800 Hz), pedal thump (70/140/260 Hz), finger (band-pass 2.5 kHz) and rumble (LP 110 Hz). Key, key bed and back check excite the case. Pedal thump and rumble push the board. Damper noises act on the strings: a 1.5 ms half-sine kick when a damper lifts (pedal lifts are staggered 2–15 ms across the keys, skipped at Eco) and friction noise proportional to the string velocity while it lands. The back-check trigger is sample-accurate, counted from the hammer release. At default settings (0.5) key noise sits about 37 dB below a forte C4.
- **Sleeping strings.** Sleeping strings cost nothing. A string sleeps after 0.1 s awake once its energy falls below 1e-13 and the board is not driving it. Undamped sleeping strings wake when their zone's bridge velocity exceeds 3e-8 m/s, scaled by the sympathetic parameter.
- **Coefficient hand-over.** A lock-free triple buffer passes coefficient sets from the control thread to the audio thread. Denormals are flushed via FPCR (aarch64) or MXCSR (x86) during `process()`.
- **Knock.** The hammer's contact force reaches the board's bridge zone directly with the share `boardKnock` (frame, and the string's quasi-static push on the bridge while the hammer holds it). Default: 0 up to C4, rising to 0.4 at C5 and above. The knock force passes a second-order high-pass at 100 Hz per zone before it enters the board: the one-sided 0.5–4 ms pulse otherwise rang the lowest plate mode (48 Hz) 25–33 dB above the reference after every treble note. In the reference take the knock below f0 (80 Hz–min(0.7 f0, 1.2 kHz), first 100 ms) matches at C4 from the key bed alone, and is 10–16 dB louder than strings and key bed give from C5 up; with 0.4 it is within about ±7 dB.
- **Output level.** Default program (ORTF at 3 m, lid open, room on): `aether-render` scenario `c4` peaks at −22 dBFS, `velocities` at −13 dBFS, `pedal` at −5.0 dBFS.

## Open items

1. Benchmark gate on the uConsole itself, including thermals, plus 10 minutes in Phosphor with xrun and allocation counters.
2. Hammer parameters. `measure.py hammers` matches the reference take's level growth over velocity within 1–3 dB per step at 7 of the 8 keys of the velocity section (C1: 21.7 dB from velocity 16 to 127 in the render, 24.3 dB in the reference; A7: 32.5 dB and 31.3 dB), and the attack's partial envelope within about ±10 dB per third octave at most keys. C6 spans 34.5 dB against the reference's 22.9 dB: its pianissimo is 7 dB too quiet, the price of the softer, heavier hammer (8.5 g, exponent 4.25; contact 2.0 ms at velocity 16, 1.0 ms at 80, 0.75 ms at 127). Stiffness and felt exponent still trade off: the bass fits a 20× stiffness with a felt exponent 2 higher, which is soft at small compression. Absolute attack brightness at mezzoforte against the reference, mean over the keys of the ring and velocity sections: A0–B2 −1 dB, C3–B3 −2 dB, C4–F♯5 +2.5 dB, G5–G6 +5.4 dB (+14 dB before mass and absolute brightness were fitted; C6 +20 → +9 dB), G♯6–C8 −0.4 dB; single keys scatter by ±5–15 dB. An earlier version of this list blamed C6 on a notch in the resonator bank. There is none: the bank's response is flat across C6's first partials, and a render with a rigid bridge has the same spectrum.
3. Calibration against the reference take. Fitted: tuning, B, string losses, dampers, strike point (`fit`); two-stage decay of the fundamental (`decay`, RMS envelope error per key, median: 0.9 dB A0–B2, 2.1 dB C3–B4, 4.9 dB C5–B6, 4.2 dB C7–C8); hammers and velocity curve (`hammers`). The treble's remaining decay error is mostly the beat pattern of the unisons, which `unisonCents` per key might capture. The reference take contains a small room: the ring below f0 after a treble note decays with a T60 of 0.5–0.8 s, flat from 100 Hz to 1 kHz, which no soundboard does. Microphones, room and radiation corners are fitted on the music section (`tune_mic_room.json`, one run per microphone preset): ORTF fits best (tune cost 3.53; hall far 3.63, player 3.95, AB close 3.98) at `mic_distance` 1.53 m, `board_level` 1.01, `room_on` 1, `reverb_time` 0.65 s, `room_size` 0.20 (0.6–0.7 s above 250 Hz; 0.8–1.0 s at 100–160 Hz). Every preset found the same room within 0.02 s. Nelder–Mead left the radiation corners near their start values; a grid over `radLpHz` 3.5–10 kHz and `radLpOrder` 1–3 found 5 kHz at order 3 (LTAS term 1.65 → 1.39), and `radHpHz` 45 Hz instead of 60 lifts 62 Hz by 2 dB (1.33). These corners go into the fitted instrument file; the engine's defaults (60 Hz, 7 kHz, order 1) stay. Long-term spectrum of the music section against the reference: within ±5.5 dB from 39 Hz to 10 kHz (before: ±8 dB from 79 Hz, −15 dB at 62 Hz). The remaining ripple is narrow (−5.5 dB at 62 Hz, +4.1 dB at 315 Hz, +5.3 dB at 2.5 kHz, −4.7 dB at 5 kHz) and no global corner moves it. refcompare terms other than decay: 4.9 → 3.3 (ltas 1.26, spectro 1.86, free_decay 0.16). The decay term (5.7–6.7) is not part of this stage: it belongs to the strings and moves by 1 between renders that differ only in rounding of the room parameters. The steeper low-pass lowers the hammer fit's total cost from 27.4 to 26.4. Another `hammers` pass on the new corners (6 sweeps) brings it to 25.7 and the LTAS term from 1.33 to 1.26. It raises stiffness and exponent together in the bass and at C6, so the contact times change by less than 0.2 ms. It leaves A7 alone: no hammer change there lowers its cost, and its attack stays 4–9 dB darker than the reference at mf–ff (C7 within 2 dB). The remaining ripple turned out to be mostly the radiation bank's random layout: moving the bank's start from 250 to 200 or 320 Hz moved bands far above it by 5–9 dB. The case modes cannot help (6 resonators at 98–870 Hz that only add energy; ten times their coupling moves the LTAS term by 0.04). With the bank flattened (see Status) the music section's LTAS term drops from 1.26 to 1.06. A fitted radiation EQ (`refcompare.py eq` on the ring and music sections, ±1.5 dB from 125 Hz to 8 kHz) brings it to 1.04 and the ring section from 1.99 to 1.95; the fine long-term spectrum from 99 Hz up is within 2.3 dB rms (ring) and 1.5 dB rms (music). Below 100 Hz the two sections disagree (39 Hz: ring +11 dB, music −4 dB): that is note content, so the EQ leaves the low end alone. Its likely cause is the bass: the hammer fit shows C1's fundamental 22 dB too strong against its own partials, C2's 6 dB weak, which points at the board's radiation below its first modes, not at a filter. With the flattened bank and the EQ, the hammer fit's cost falls from 25.7 to 23.7 without a refit (C6 10.7 → 7.7), but A7 goes 6–12 dB darker than the reference at mf–ff (3.7 → 5.7): the bank's random spill above the steep 5 kHz low-pass used to brighten its upper partials. Not fitted yet: soundboard (bass radiation), action noise spectra, duplex level.
4. Worker threads are in (see [Worker threads](#worker-threads)); their scaling on the CM4 is part of item 1. If the device still misses the gate: modal horizontal planes with fewer modes, or the horizontal plane only where the aftersound is audible.
5. Phosphor host fix: check the program-change flag before the hidden-parameter filter, so MIDI program change reaches DPF's program parameter.
6. The CLAP descriptor has no version string (a DPF TODO).

## License

MIT (see LICENSE). DPF is ISC-licensed.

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
| Soundboard | Orthotropic plate modes (low band) with 4 bridge zones, feeding back to all strings. High band: a parallel resonator bank (32/48/64 sections by quality) driven by the resistive bridge velocity of each zone. |
| Bridge bus | Hybrid: strings see the board's exact zero-input response over each sub-block plus the delayed in-block residual. At 8 samples the error against a sample-exact reference is −34 dB (plain delay: −20 dB). |
| Duplex scale | Rear string segment with 2 modes per key from C♯3 (key 30) up; length ratio 3.0–4.0 with ±1.2 % scatter, T60 0.8 → 0.3 s. Driven by the string's share of the bridge velocity. |
| Action noises | Finger on key, key bed, back check, pedal thump and rumble, damper kick on lift (staggered by key) and damper friction on landing. Noises go into the case, the board or the strings, never straight to the output. |
| Output chain | 4 board zones plus a case source with 6 modes. Lid (closed / half / open) as a mirror plane with rim diffraction and transmission, floor image, 4 microphone presets (Player, AB close, ORTF, Hall far), 3rd-order Lagrange path delays, first-order wall images and an 8/16-line Jot FDN with the level set from the diffuse-field ratio. |
| Dampers and pedal | Continuous half pedal, release velocity controls damper speed, damperless treble, silently held keys |
| Sympathetic resonance | Strings sleep and wake on energy thresholds. An undamped string wakes when the board drives it. |
| Plugin | DPF wrapper:<br>• 28 parameters, all implemented<br>• 5 programs<br>• versioned JSON state<br>• background coefficient design<br>• device config file |
| Not implemented yet | • multi-threading |

Programs:

| Program | Lid | Microphones | Room |
| --- | --- | --- | --- |
| Concert Open | open | ORTF, 3 m | on, size 0.7, T 2.2 s |
| Grand Half | half | ORTF, 3 m | on |
| Grand Closed | closed | ORTF, 2.5 m | on, size 0.3, T 1.0 s |
| Studio Close | open | AB close, 1 m, width 0.9 | off |
| Eco Pi | open | ORTF, 3 m | off, quality Eco |

Lid, microphone and room parameters trigger a redesign of the output chain only (5–8 ms; up to about 25 ms for a 6 s reverb). The audio thread crossfades to the new chain over 60 ms.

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
```

## Tools

| Tool | Purpose |
| --- | --- |
| `aether-render` | Offline rendering to float WAV.<br>• `--scenario c4\|scale\|chord\|pedal\|repetition\|velocities\|sympathetic`<br>• `--score file.txt` (lines `t on|off|cc|silent a [b]`)<br>• `--midi file.mid` (Standard MIDI File, all channels, CC 64/66/67), `--events-out` writes the score<br>• `--param symbol=value`, `--rigid` (no soundboard)<br>• `--dump` prints the per-key design table |
| `aether-bench` | Realtime load for idle, typical and worst-case (pedal, 10-key ff clusters) at all three quality levels.<br>Reports mean load, p99 and max block time, ns per sample, and cycles per sample with `--cpu-ghz`.<br>`AETHER_BENCH_MAXAT=1` also prints when the slowest block occurred. |
| `aether-clap-smoke` | Minimal CLAP host. It checks background design, note playback, a rebuild during playback, and state round-trip. |
| `tools/python/refcompare.py` | Compares a render against a recording of the same MIDI and tunes parameters to it. See [Calibration against recordings](#calibration-against-recordings). |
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

The optimiser is bounded Nelder–Mead over normalised parameter ranges, starting from a simplex with steps of 25 % of each range (`"method": "powell"` is available). Powell did worse in the self-test: `vel_curve` and `board_level` partly compensate `inton_mid`, and it spent its budget on fine line searches. Each evaluation re-renders the window, so cost per step is the design time (about 3 s when a rebuild parameter changes) plus the render. 90 s of music gives roughly 15 s per step; 150 steps take 30–40 minutes.

`selftest` renders a 40 s synthetic reference with `vel_curve` 1.6, `inton_mid` 0.5 and `board_level` 1.4, then tunes from the defaults. After 60 evaluations (8 minutes) it finds 1.604, 0.511 and 1.402, at most 0.6 % of the range off. This only shows that the features and the optimiser can identify these parameters; it says nothing about a real piano. `selftest --quick` (in CI) checks that a render compared with itself costs 0. Alignment finds a 1.234 s offset in a 44.1 kHz, 16-bit, noisy copy to within 0.1 ms.

Recommended reference: [MAESTRO](https://magenta.tensorflow.org/datasets/maestro) (Yamaha Disklavier, MIDI and audio aligned to about 3 ms, CC BY-NC-SA 4.0). Its velocities are the Disklavier's own measurement, so `vel_curve` has to be fitted, not assumed. Its recordings include the hall, so tune the room first.

Limits:

- Only the 28 macro parameters are tunable. String losses, hammer felt per key, board modes and noise spectra live in `InstrumentDesc`; exposing them needs an override file (not built yet).
- The reference piano is a different instrument (scale, felt, room). The optimum is the closest macro setting, not a match.
- Alignment is a constant offset. Recordings that drift against their MIDI need `--start`/`--end` windows of a minute or less.

## Validation (tests/test_main.cpp)

`aether-tests` runs these checks (178 in total). All pass on x86-64. Physics tests run with the room and the action noises off.

| Test | Criterion | Result |
| --- | --- | --- |
| partials | Stiff-string law, n ≤ 20 and f ≤ 8 kHz, < 1 cent. Rendered for 10 keys from A0 to C7; dispersion fit error checked for every waveguide key. | Worst rendered: 0.38 cent. Worst fit RMS: 0.79 cent (key 50). |
| decay | T60 of the fundamental within ±10 % of the design value | within ±5 % |
| hammer | Contact time falls and spectral centroid rises with velocity (bass and mid) | monotone |
| unison | Two-stage decay with bridge coupling | C4: 15.4 dB/s early, 3.4 dB/s late |
| sympathetic | Silently held C3 rings when C4 is struck | +265 dB vs. damped |
| passivity | Pedal down, 8 s of random notes, then free decay. Energy must fall with no watchdog resets. `--long` runs 600 s. | passes |
| determinism | Two renders are bit identical | passes |
| realtime | No heap allocation inside `process()` (global operator new is counted) | 0 |
| state | JSON round trip, coefficient hand-over | passes |
| subblock | Hybrid bus at 8 and 16 samples against sample-exact coupling: error < −20 dB, f1 < 0.1 cent, decay < 1 %, sympathetic energy < 0.5 dB | 8: −34.0 dB, 16: −22.8 dB |
| output | ORTF 1.5 → 6 m loses 8–16 dB; closed lid quieter and darker; measured T60 within 0.8–1.25× nominal; room-off tail < −20 dB; no click on lid change | −14.8 dB; −7.9 dB; 1.15 s / 3.24 s for 1 s / 3 s |
| noise | Each noise relative to a forte C4 (parameter at 1.0): key + key bed, back check, damper landing, pedal press and release, damper lift with held keys. A pedal without noise is exactly silent. | −31, −36, −39, −28 / −50, −30 dB |
| midi | Standard MIDI File reader: tempo map across tracks, running status, velocity-0 note-off, pedal CC, garbage rejected | passes |
| duplex | E5 duplex at 2.8–4.3 × f0, raised by the Duplex parameter, difference 12–50 dB below the note | 3.46 × f0, −37 dB |

## Performance

Measured with `aether-bench` on the development container: shared Intel Xeon at 2.3 GHz, 48 kHz, 128-frame blocks, one thread. These are not uConsole numbers. Per the plan, the CM4 gate counts only when measured on the device.

| Quality | Typical (% of one core) | Worst case (% of one core) | Worst case, ns per sample |
| --- | --- | --- | --- |
| Eco | 7.8 | 14.1 | 2930 |
| Standard | 7.6 | 16.3 | 3390 |
| High | 8.6 | 20.8 | 4340 |

Numbers include the full output chain (room on), duplex and action noises. The output chain costs about 200 ns per sample even when idle; duplex and noises add roughly 10 % in the typical scenario.

The worst case at Standard is about 7.8k cycles per sample (the plan estimated 17.6k). The Cortex-A72 typically needs 2–3× as many cycles. Expected Standard worst case on the CM4 at 1.5 GHz: 50–75 % of one core, about 15–20 % of the 4-core budget. This is an estimate, not a measurement.

Max block times on the container sometimes exceed 100 %. Those spikes come from the VM scheduler: they occur at random times, even in the idle scenario. p99 stays below 32 %.

## Design notes

- **Dispersion uses biquad allpasses, not first-order cascades.** A cascade of identical first-order allpasses cannot match stiff-string group delay to within 1 cent over 20 partials; in the bass it was off by about 30 cents. Instead, 2–8 second-order sections (pole radius ≤ 0.99) are fitted by Levenberg-Marquardt, directly on the cents error of the full loop. The fit includes the integer delay and the Thiran coefficient that the loop will actually use. Seeded restarts keep the design deterministic. A fit worse than 0.3 cent gets more restarts.
- **Design time.** A cold design of all 88 keys takes about 2.7 s on x86, likely 6–10 s on the CM4. The plugin designs on a control thread and outputs silence until the first set is ready. Later parameter changes reuse a process-wide memo and per-engine warm starts. Rebuild parameters are tuning, intonation, strike point, chorus width, stretch, string length and quality.
- **Bridge bus.** Strings are processed one sub-block at a time (default 8 samples), so they cannot see each other's forces inside it. At the start of each sub-block the engine predicts the board's zero-input response for the whole sub-block exactly from the modal state. The strings see that prediction plus the in-block residual (actual minus predicted) of the previous sub-block. Pure prediction drops the board's reaction to the current forces: it loses damping and is unstable from 16 samples on. A plain delay doubles the phase error. The hybrid keeps the passivity of the delay and the accuracy of the prediction. Stability still needs passive string terminations (|loss filter| < 1) and a passive board admittance; the passivity test exercises this. `EngineOptions::busMode` selects delayed (0), predicted (1) or hybrid (2, default).
- **Output chain.** Each board zone radiates its low band from the plate modes (weighted per zone by mode shape and parity efficiency) and its high band from a resonator bank with fixed log-spaced poles. Bank sections have a home position on the board (Gaussian over the zones) and random signs, so the zones decorrelate above a few hundred Hz. Every source reaches every microphone on up to 3 paths: direct, lid (or rim diffraction and transmission when closed) and floor. Path gains include distance, mic pattern and a one-pole air/lid low-pass; delays use 3rd-order Lagrange interpolation, with the common delay removed (latency 0). The room adds 5 first-order wall images per mic from an omni room feed, then a Jot FDN with Hadamard mixing and first-order absorption. Its level comes from the diffuse-field ratio 16πT/(0.161V) times a pattern factor; the design simulates the FDN impulse response once to calibrate it.
- **Duplex.** The rear segment between bridge and hitch pin is a 2-mode resonator per key with the string's tension and mass per length. Its physical reaction on the bridge (bridge share, gain = Duplex) is small: −54 dB at full setting. Real duplexes are louder because the bridge pin passes string motion across, which a point junction omits. A radiation-only share (28 × Duplex) goes to the high-band bank and not into the bus, so it cannot destabilise the coupling. The duplex is driven by the string's own share of the bridge velocity. Driving it with the board share made it radiate the sub-block bus error of every sympathetic string (error at D = 8 rose to −25 dB).
- **Action noises.** A 32-voice pool of short noise bursts through fixed resonators: key bed (190/450/1100 Hz), back check (310/760/1800 Hz), pedal thump (70/140/260 Hz), finger (band-pass 2.5 kHz) and rumble (LP 110 Hz). Key, key bed and back check excite the case. Pedal thump and rumble push the board. Damper noises act on the strings: a 1.5 ms half-sine kick when a damper lifts (pedal lifts are staggered 2–15 ms across the keys, skipped at Eco) and friction noise proportional to the string velocity while it lands. The back-check trigger is sample-accurate, counted from the hammer release. At default settings (0.5) key noise sits about 37 dB below a forte C4.
- **Sleeping strings.** Sleeping strings cost nothing. A string sleeps after 0.1 s awake once its energy falls below 1e-13 and the board is not driving it. Undamped sleeping strings wake when their zone's bridge velocity exceeds 3e-8 m/s, scaled by the sympathetic parameter.
- **Coefficient hand-over.** A lock-free triple buffer passes coefficient sets from the control thread to the audio thread. Denormals are flushed via FPCR (aarch64) or MXCSR (x86) during `process()`.
- **Output level.** Default program (ORTF at 3 m, lid open, room on): `aether-render` scenario `c4` peaks at −19 dBFS, `velocities` at −9.7 dBFS, `pedal` at −5.5 dBFS.

## Open items

1. Benchmark gate on the uConsole itself, including thermals, plus 10 minutes in Phosphor with xrun and allocation counters.
2. Treble hammer brightness: from about C5 up, the spectral centroid barely grows with velocity (ff/pp ratio ≈ 1.0 at key 75). Hammer felt parameters need calibration against recordings; this is M5 calibration step 3.
3. Calibration against recordings: action noise spectra and levels, duplex level, case modes, high-band envelope and microphone presets come from literature values and level targets. None is fitted to a reference instrument yet.
4. Optional worker threads per string group (single-threaded by default).
5. Phosphor host fix: check the program-change flag before the hidden-parameter filter, so MIDI program change reaches DPF's program parameter.
6. The CLAP descriptor has no version string (a DPF TODO).

## License

MIT (see LICENSE). DPF is ISC-licensed.

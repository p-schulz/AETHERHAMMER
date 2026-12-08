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
| Soundboard | Orthotropic plate modes (low band) with 4 bridge zones, feeding back to all strings. Fixed high-band radiation. |
| Dampers and pedal | Continuous half pedal, release velocity controls damper speed, damperless treble, silently held keys |
| Sympathetic resonance | Strings sleep and wake on energy thresholds. An undamped string wakes when the board drives it. |
| Plugin | DPF wrapper:<br>• 28 parameters<br>• 5 programs<br>• versioned JSON state<br>• background coefficient design<br>• device config file |
| Not implemented yet | • Duplex scale<br>• mechanical noises<br>• lid<br>• microphones<br>• room (FDN)<br>• high-band filter bank per zone<br>• multi-threading |

Parameters for features that do not exist yet are already present and keep their IDs. They currently have no effect, and their description says "Reserved".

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
| `aether-render` | Offline rendering to float WAV.<br>• `--scenario c4\|scale\|chord\|pedal\|repetition\|velocities\|sympathetic`<br>• `--score file.txt` (lines `t on|off|cc|silent a [b]`)<br>• `--param symbol=value`, `--rigid` (no soundboard)<br>• `--dump` prints the per-key design table |
| `aether-bench` | Realtime load for idle, typical and worst-case (pedal, 10-key ff clusters) at all three quality levels.<br>Reports mean load, p99 and max block time, ns per sample, and cycles per sample with `--cpu-ghz`.<br>`AETHER_BENCH_MAXAT=1` also prints when the slowest block occurred. |
| `aether-clap-smoke` | Minimal CLAP host. It checks background design, note playback, a rebuild during playback, and state round-trip. |
| `tools/python/analyze.py` | `partials`: fits f0 and B, reports cents error and T60 per partial.<br>`decay`: Schroeder T20 and T30.<br>`design`: summarises a `--dump` table.<br>Needs NumPy and SciPy. |

Example:

```bash
./build/release/tools/render/aether-render --scenario c4 --out c4.wav
```

```bash
python3 tools/python/analyze.py partials c4.wav --midi 60 --t60
```

## Validation (tests/test_main.cpp)

`aether-tests` runs these checks (146 in total). All pass on x86-64.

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

## Performance

Measured with `aether-bench` on the development container: shared Intel Xeon at 2.3 GHz, 48 kHz, 128-frame blocks, one thread. These are not uConsole numbers. Per the plan, the CM4 gate counts only when measured on the device.

| Quality | Typical (% of one core) | Worst case (% of one core) | Worst case, ns per sample |
| --- | --- | --- | --- |
| Eco | 6.3 | 12.4 | 2580 |
| Standard | 6.4 | 14.2 | 2960 |
| High | 6.9 | 19.5 | 4060 |

The worst case at Standard is about 6.8k cycles per sample (the plan estimated 17.6k). The Cortex-A72 typically needs 2–3× as many cycles. Expected Standard worst case on the CM4 at 1.5 GHz: 45–65 % of one core, about 15 % of the 4-core budget. This is an estimate, not a measurement.

Max block times on the container sometimes exceed 100 %. Those spikes come from the VM scheduler: they occur at random times, even in the idle scenario. p99 stays below 32 %.

## Design notes

- **Dispersion uses biquad allpasses, not first-order cascades.** A cascade of identical first-order allpasses cannot match stiff-string group delay to within 1 cent over 20 partials; in the bass it was off by about 30 cents. Instead, 2–8 second-order sections (pole radius ≤ 0.99) are fitted by Levenberg-Marquardt, directly on the cents error of the full loop. The fit includes the integer delay and the Thiran coefficient that the loop will actually use. Seeded restarts keep the design deterministic. A fit worse than 0.3 cent gets more restarts.
- **Design time.** A cold design of all 88 keys takes about 2.7 s on x86, likely 6–10 s on the CM4. The plugin designs on a control thread and outputs silence until the first set is ready. Later parameter changes reuse a process-wide memo and per-engine warm starts. Rebuild parameters are tuning, intonation, strike point, chorus width, stretch, string length and quality.
- **Coupling delay.** Strings see the soundboard velocity of the previous sub-block (default 8 samples). This decouples strings from each other within a sub-block, so they can be processed in parallel. Stability needs passive string terminations (|loss filter| < 1) and a passive board admittance; the passivity test exercises exactly this. At 8 samples the delay is 0.17 ms, far below the board's mode periods.
- **Sleeping strings.** Sleeping strings cost nothing. A string sleeps after 0.1 s awake once its energy falls below 1e-13 and the board is not driving it. Undamped sleeping strings wake when their zone's bridge velocity exceeds 3e-8 m/s, scaled by the sympathetic parameter.
- **Coefficient hand-over.** A lock-free triple buffer passes coefficient sets from the control thread to the audio thread. Denormals are flushed via FPCR (aarch64) or MXCSR (x86) during `process()`.
- **Output level.** C4 at velocity 127 peaks around −9 dBFS; a 10-key ff pedal cluster around −3.5 dBFS.

## Open items

1. Benchmark gate on the uConsole itself, including thermals, plus 10 minutes in Phosphor with xrun and allocation counters.
2. Treble hammer brightness: from about C5 up, the spectral centroid barely grows with velocity (ff/pp ratio ≈ 1.0 at key 75). Hammer felt parameters need calibration against recordings; this is M5 calibration step 3.
3. Duplex scale, mechanical noises, lid, microphones, FDN room, high-band filter bank.
4. Optional worker threads per string group (single-threaded by default).
5. Phosphor host fix: check the program-change flag before the hidden-parameter filter, so MIDI program change reaches DPF's program parameter.
6. The CLAP descriptor has no version string (a DPF TODO).

## License

MIT (see LICENSE). DPF is ISC-licensed.

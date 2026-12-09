# Calibration recording

Play `calibration.mid` on the reference instrument and record one continuous, dry take (no reverb, no room microphones, no limiter, start not trimmed; 44.1 or 48 kHz, 24 bit WAV). Section times, recording rules and the analysis commands are in the main README under [Calibration recording](../README.md#calibration-recording).

| File | Content |
| --- | --- |
| `calibration.mid` | 11.7 min, 377 notes, format 0, 120 bpm, section names as markers |
| `calibration_manifest.csv` | The 138 measurable notes with MIDI times, for `measure.py --audio take.wav --offset auto` |
| `calibration_sections.json` | Section windows for `refcompare.py --start/--end` |

Regenerate with `python3 tools/python/calibration_midi.py --out-dir calibration/`.

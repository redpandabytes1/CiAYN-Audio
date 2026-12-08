# CiAYN Audio 1.1.0: release notes

**Status:** released 2026-12-08. **License:**
GPL-3.0-or-later (see `LICENSE`). **Source:** `ciayn-audio-1.1.0.tar.gz`,
with its `SHA256SUMS`.

1.1.0 adds effect controls. **At default settings it sounds exactly like
1.0.0**: the release tests render reference signals through 1.0.0 and
1.1.0 and compare the output bit for bit.

Installation and use: [docs/user-guide.md](../user-guide.md) (§5 covers
the new controls). All changes: [CHANGELOG.md](../../CHANGELOG.md). The
1.0.0 [known limitations](RELEASE-NOTES-1.0.0.md#known-limitations) still
apply.

## Highlights

- **An on/off switch for every effect**: equalizer, clarity, surround,
  reverb and limiter. Live and click-free (20 ms crossfade), in each
  effect page's header and as `<effect>.enabled` in `ciayn-ctl`.
  - Switching never changes the latency: an effect that is off is
    skipped, and its latency is replaced by an equal delay. Nothing in the
    PipeWire graph renegotiates.
  - Turning an effect on starts it fresh: no stale reverb tail or
    limiter state comes back.
- **Master limiter:** output gain (−12 … +12 dB) and output pan
  (balance), applied before the limiter, so the ceiling still holds. The
  ceiling control is labelled "Threshold limit (ceiling)".
- **Differential surround:** delay (0 … 20 ms), reverse (swaps the left
  and right parts of the stereo image), wet/dry mix and a low-pass filter
  (200 Hz … 20 kHz, or off). They act on the side signal only, so the
  centre and a mono downmix are unchanged (L + R is preserved exactly).
- **Reverb:** every control was already available; wet and dry are now
  shown in %.

## Read this first

> **Limiter off means no peak protection.** With the limiter switched
> off, the output is not limited: it can exceed 0 dBFS and clip at the
> output device. The limiter's output gain and pan are inactive while it
> is off. The GUI shows: "No peak limiting — output gain and pan are
> inactive while this effect is disabled."

> **Presets and rollback.** 1.1 writes presets as schema 2. Presets from
> 1.0 load unchanged (marked *upgraded*) and are not rewritten until you
> save them. **After rolling back to 1.0, presets saved with 1.1 cannot
> be loaded until you upgrade again; they are not deleted or changed.**
> This was checked with the real 1.0.0 `ciayn-presets`.

## New parameters

| Parameter | Range | Default | Class |
|---|---|---|---|
| `equalizer.enabled`, `clarity.enabled`, `surround.enabled`, `reverb.enabled`, `limiter.enabled` | on / off | on | live, 20 ms crossfade |
| `limiter.output_gain_db` | −12 … +12 dB | 0 | live, 20 ms ramp |
| `limiter.output_pan` | −1 … +1 (L100 … R100) | 0 | live, 20 ms ramp |
| `surround.delay_ms` | 0 … 20 ms | 0 | live, 20 ms tap crossfade |
| `surround.reverse` | on / off | off | live, 20 ms ramp |
| `surround.mix` | 0 … 1 (0 … 100 %) | 1 | live, 20 ms ramp |
| `surround.lp_cutoff_hz` | 0 (off), or 200 … 20000 Hz and < 0.45 × rate | 0 | live, 50 ms ramp |

Signal paths and formulas: [docs/architecture/dsp-core.md](../architecture/dsp-core.md);
protocol: [runtime-control.md](../architecture/runtime-control.md);
presets: [presets.md](../architecture/presets.md).

## Validation summary

All on build trees, isolated HOMEs and private PipeWire stacks; nothing
was installed on the test machine and its audio session was only read.

| Check | Result |
|---|---|
| Bit-exact with 1.0.0 (neutral, demo, 1.0 custom presets; sines, sweep, pink noise, impulses, near-full-scale; 44.1 / 48 kHz; blocks 256 / 1024 / 37) | 72 / 72 renders byte-identical |
| New parameters given explicitly at their defaults | same bytes as omitted, every case |
| Real 1.0.0 preset files (library, startup, export, backup) | load / import / verify / restore as `upgraded`; no file rewritten; 1.0.0 lists schema-2 files as incompatible and leaves them byte-identical |
| 32 switch combinations × neutral / demo / maximal | finite; ceiling held whenever the limiter is on (+12 dB gain); latency 751 samples in every case and during transitions; worst transition step ratio 1.30 (limit 1.5) |
| Peak with the limiter off (by design, reported) | demo +9.9 dBFS, maximal +19 dBFS on full-scale noise |
| 1 h soak on a private stack (`tests/live/switch_soak.py`, demo preset, a random live change every 2–5 s) | 964 changes, all applied; same engine process, no restart; latency 751 samples throughout; engine RSS 12.1 → 12.5 MiB (+424 KiB after the first 5 min); 0 errors on CiAYN's nodes in 120 pw-top polls |
| Full regression (`tests/real/regress.sh`: CTest Release ×3 parallel + serial, Debug, DSP-only; fail-closed guard, gate and routing safety suites; GUI lifecycle, routing, controls, presets, transfer; validation ×3; control and PipeWire validation; M20 rehearsal ×2) | every suite passed |
| Live GUI on a private stack | limiter gain +12 dB: peak at the −1 dBFS ceiling; limiter off: unity, unlimited; surround reverse: L/R swapped (correlation 1.00000); latency and output delay unchanged by every switch; 0 xruns |

### CPU (one core, 48 kHz, 256-frame blocks; offline benchmark `ciayn_bench`)

| Configuration | All on | All off | Toggling every 50 ms | Worst block (5.33 ms period) |
|---|---|---|---|---|
| neutral | 0.85 % | 0.01 % | 0.64 % | 0.21 ms |
| demo | 1.32 % | 0.01 % | 0.98 % | 0.09 ms |
| maximal (all new controls active) | 1.36 % | 0.01 % | 1.00 % | 0.13 ms |

Per stage (demo): equalizer 0.75 %, reverb 0.24 %, clarity 0.20 %,
limiter 0.06 %, surround 0.06 % (0.07 % with delay, reverse, mix and
low-pass active).

### Real-device validation

On a Fedora 45 laptop (built-in speakers; Bluetooth earbuds over A2DP
with AAC), with the release candidate installed per user:

| Check | Speakers | Bluetooth earbuds |
|---|---|---|
| Five switches on/off, click metric (limit 1.5) | worst 1.073 | worst 1.071 |
| All effects off | exact identity | exact identity |
| Latency | 751 samples in every state | 751 samples in every state |
| Limiter output gain ±6 dB / pan / threshold −12 dBFS | exact / exact / −12.00 dBFS held | exact / exact / −12.00 dBFS held |
| Limiter off: gain and pan inactive | exact | exact |
| Surround delay, reverse, mix, low-pass (depth 0, sample-exact) | pass | 27/27 |
| Reverb wet, dry, decay, damping, width, pre-delay, room size | as specified | live controls as specified |
| xruns on CiAYN and device nodes | 0 | 0 |
| Engine CPU (mean, one core, demo preset plus measurement load) | 3.4 % | 2.7 % |
| Output switch speakers ↔ earbuds | — | no WirePlumber restart; CiAYN output follows |

Listening on both devices: no artefacts reported. Disabling routing
returned direct audio in 0.75 s without a WirePlumber restart.

## Known limitations

- All 1.0.0 [known limitations](RELEASE-NOTES-1.0.0.md#known-limitations)
  still apply. In particular, enabling routing restarts WirePlumber once
  and drops connected Bluetooth audio: disconnect Bluetooth, enable, then
  connect and select it. The Bluetooth headset microphone (HFP) is not
  validated.
- With the limiter switched off there is **no peak limiting**; output
  gain and pan are inactive (by design; the GUI shows a warning).
- Reverb room size and pre-delay, equalizer bands and preset switches
  still reconfigure with a short, muted gap.
- After a rollback to 1.0.0, presets saved by 1.1 are listed as
  `incompatible` and left untouched.

## Upgrading from 1.0.0

```sh
tools/ciayn-install install --build build   # 1.0.0 becomes "previous"
ciayn-routing restart                       # only if routing is on
```

`ciayn-install rollback` goes back to 1.0.0; see the preset note above.

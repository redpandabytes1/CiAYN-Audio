# CiAYN Audio 1.2.0: release notes

**Status:** release prepared, not yet published. Release candidate 5
(with the fix below) passed real-device validation on speakers and
Bluetooth earbuds with two documented [known issues](#known-issues). **License:** GPL-3.0-or-later (see `LICENSE`). **Source:**
`ciayn-audio-1.2.0.tar.gz`, with its `SHA256SUMS`.

1.2.0 widens two ranges. **Every setting that 1.1 accepts sounds exactly
as in 1.1.0**: the release tests render reference signals through 1.1.0
and 1.2.0 and compare the output bit for bit.

Installation and use: [docs/user-guide.md](../user-guide.md) (§5).
All changes: [CHANGELOG.md](../../CHANGELOG.md). The 1.0.0 and 1.1.0
known limitations still apply.

## Changes

| Parameter | 1.1 | 1.2 | Default |
|---|---|---|---|
| `reverb.dry` (Reverb: Dry) | 0 … 1.0 (0 … 100 %) | **0 … 2.0 (0 … 200 %)** | 1.0 (100 %), unchanged |
| `surround.width` (Surround: Width) | 0 … 2.0 | **0 … 5.0** | 1.0, unchanged |

- **Dry 200 %** is a linear gain of exactly 2.0 (+6.02 dB) on the
  unprocessed signal. Wet (0 … 100 %) and dry remain independent.
- **Width 5** multiplies the side (stereo-difference) signal by 5, with
  the same processing as before; the mid (mono) signal is unchanged.
- Values beyond the new maxima are refused everywhere (`ciayn-ctl`,
  protocol `out_of_range`, presets `invalid`); the GUI sliders take their
  range from the engine.
- **The limiter fades out last.** When the limiter is switched off
  together with other effects, it stays fully on until their 20 ms
  fade-outs have completed, then fades out over 20 ms. Before, all fades
  ran at once and the half-faded limiter let part of a still-processed
  signal through: a swell above both the start and the end level, large
  at the new maxima. Switching one effect at a time is unchanged.
- **Fixed: the engine could be killed after a fade-out** (since 1.0.0).
  Subnormal (denormal) samples, e.g. the tail of a player's fade-out,
  take a slow path on x86. With a long EQ (8191 taps) one 21 ms audio
  cycle took about 93 ms, the real-time thread never slept, and the
  kernel's real-time limit (200 ms) killed the engine with SIGKILL:
  sound stopped until systemd restarted it (applications stayed in the
  gate, fail-closed). The audio callback now flushes subnormals to zero
  and restores the previous floating-point mode afterwards; the worst
  cycle is 1.4 ms. Only values below −758 dBFS change; offline rendering
  is unchanged.

## Read this first

> **Much higher levels are possible.** With every control at its
> maximum and the limiter off, full-scale noise peaks at about +23 dBFS
> (+19 dBFS in 1.1). With the limiter on, the ceiling holds for every
> setting; **with the limiter off the output is unlimited and can clip**.

> **Presets and rollback.** 1.2 writes presets as schema 3 (no new
> parameters). Presets from 1.1 load unchanged and are not rewritten
> until you save them. **After rolling back to 1.1, presets saved with
> 1.2 are listed as `incompatible` and cannot be loaded until you upgrade
> again; they are not deleted or changed.** A backup made with 1.2 is
> refused by 1.1. Checked with the real 1.1.0 `ciayn-presets`.

## Validation summary

All on build trees, isolated HOMEs and private PipeWire stacks; nothing
was installed on the test machine and its audio session was only read.

| Check | Result |
|---|---|
| Bit-exact with 1.1.0 (neutral, demo and two real 1.1 presets incl. the old maxima dry 1.0 / width 2.0; sines, sweep, pink noise, impulses, near-full-scale; 44.1 / 48 kHz; blocks 256 / 1024 / 37) | 72 / 72 renders byte-identical |
| Bit-exact with 1.0.0 at default settings | 72 / 72 renders byte-identical |
| New maxima (`ciayn_v12_ranges_test`) | 2.0 and 5.0 accepted in the DSP, registry, protocol and presets; the next value above, 2.01 / 5.01, NaN and ±inf refused; dry 2.0 = input × 2 exactly; width 5 = M ± 5S exactly; live ramps monotone; ±FLT_MAX input stays finite |
| Real 1.1.0 preset files (library, startup, export, backup) | load / import / verify / restore as `ok` with every value unchanged; no file rewritten; 1.1.0 lists schema-3 files as `incompatible`, refuses a 1.2 backup and leaves every file byte-identical |
| Limiter protection with width 5, dry 2.0, wet 1, EQ +12 dB and clarity at maximum | ceiling held on every sample: −0.3 and −6 dBFS on 5 s of hot programme and on ±FLT_MAX input; −1 dBFS in every 1.2 render; −3 dBFS with +12 dB output gain in the switch tests |
| 32 switch combinations × neutral / demo / maximal / maximal 1.2 | finite; ceiling held whenever the limiter is on; latency 751 samples throughout; worst transition step ratio 1.30 (limit 1.5) |
| Limiter switched off with other effects (15 subsets, both request orders, rapid reversals; `ciayn_protection_switch_test`) | limiter held at gain 1 and output within the ceiling until every other fade-out has completed; worst step ratio 1.18 (was 2.59 without the change; limit 1.5); single switching bit-identical to 1.1 |
| Peak with the limiter off (by design, reported) | maximal 1.2 +23.4 dBFS on full-scale noise (maximal 1.1: +19.0) |
| Full regression (`tests/real/regress.sh`, 31 steps, real routing off: CTest 61 / 61 Release ×3 parallel + serial, Debug 60 / 60, DSP-only 50 / 50, test-hooks build; guard, gate and routing safety; GUI lifecycle ×3, routing, controls, presets, transfer; `validation_private` ×3 (65 / 65 each); control and PipeWire validation; M20 rehearsal ×2; preflight comparison of the real session) | **31 / 31 steps passed**; real session unchanged ("changes since baseline: none") |
| Timing-sensitive Debug tests (reported) | Three tests unchanged since 1.1 failed once each in earlier Debug runs under `-j16` load: `ciayn_ctl_test` (client-limit step opened before earlier closes were seen), `ciayn_fir_slot_test` (8 of the required ≥ 100 EQ publications while each design took 15.6 ms), `ciayn_gui_qml_presets_test`. Every repeat passed: 10 serial repeats of each (`ciayn_ctl_test` 30), 6 full Debug runs at `-j16`, and the final regression. No threshold was changed |

## Real-device validation

Release candidate 5 (the code of this release; later changes are
documentation only) on one laptop: Fedora 45, PipeWire 1.6.12,
WirePlumber 0.5.19, built-in speakers and Bluetooth earbuds (A2DP,
SBC-XQ, 48 kHz). Details:
[docs/validation/1.2.0-real-device-report.md](../validation/1.2.0-real-device-report.md).

| Check | Result |
|---|---|
| Speakers, automated suite (switches, effect matrix, limiter, dry 2.0, width 1 / 2.5 / 5, maxima, limiter fades last) | 150 / 151; the one failure is a wrong test expectation (below) |
| Fade-outs into subnormals with an 8191-tap EQ (the 1.0.0 – RC2 engine kill) | 7 / 7 on the speakers and 7 / 7 on the earbuds: same engine process, no restart, real-time thread ≤ 31 % busy (limit 50 %) |
| Earbuds, automated suite (reconnect while routing is on, output follows, switches, limiter, dry 2.0, width 5 / 2.5, maxima) | 133 / 136: one wrong test expectation, one environment mismatch and F2 (below) |
| Listening test (path through CiAYN verified for every step), speakers and earbuds | judged clean by the tester: bypass / resume, every effect, width 5, dry 2.0, a saved preset, several minutes continuous; Stop routing see F1 |
| xruns on CiAYN nodes and the devices | 0 |

The remaining failed checks, kept as failures in the evidence:

- **"Preset 'mine' loaded with EQ on"** (speakers and earbuds): the
  tester's saved preset has its EQ switched off and was applied exactly
  as saved. The test expectation was wrong, not the product; the 8191-tap
  fade condition was then reached by switching the EQ on live (7 / 7).
- **"AAC codec"** (earbuds): the earbuds negotiated SBC-XQ instead of the
  AAC seen in earlier test runs. The codec is negotiated by BlueZ and
  WirePlumber, not by CiAYN; this is an environment / configuration
  limitation of the test setup, not a CiAYN defect. Every other earbud
  check ran on SBC-XQ.
- **Earbud width 1 exactness**: see F2.

## Known issues

- **F1: Stop routing can make Brave pause playback.** *Stop routing*
  removes CiAYN's virtual output. Brave (a Chromium-based browser) pauses
  its player when the output its stream was on disappears. The stream
  itself is moved to the output device intact; pressing play continues
  unprocessed. Bypass and Enable never remove that output and do not
  cause it. Other players were not tested.
- **F2: one intermittent loud transient during the earbud width-1 test.**
  One recording of the earbuds' output started with a short transient
  (about −15 dBFS, decayed within about 0.6 s; the test signal was about
  −35 dBFS), after which the output was exact. Its source remains
  unconfirmed: that recording did not include CiAYN's own output, so CiAYN
  cannot be told apart from another sound on the earbuds. 16 targeted
  repetitions, recording CiAYN's output as well, were all exact and did
  not reproduce it.

## Known limitations

- All 1.0.0 and 1.1.0 known limitations still apply.
- After the limiter has faded out, a reverb that stays on still rings
  with its tail of the earlier signal, unlimited (limiter off means no
  protection).
- The surround page's stereo-image shape stops at the card edge for
  widths above 2.5; the value label shows the exact width.

## Upgrading from 1.1.0

```sh
tools/ciayn-install install --build build   # 1.1.0 becomes "previous"
ciayn-routing restart                       # only if routing is on
```

`ciayn-install rollback` returns to 1.1.0; see the preset note above.

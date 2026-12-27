# Changelog

All notable changes to CiAYN Audio. Versions follow
[Semantic Versioning](https://semver.org/).

## [1.2.0] - Unreleased (release prepared)

Two wider ranges, and the limiter fades out last. Every configuration that
1.1 accepts renders bit-identically to 1.1.0.

### Changed
- **Reverb dry: 0 … 2.0** (0 … 200 %; was 0 … 1.0). 2.0 is a linear gain
  of 2 (+6.02 dB) on the unprocessed signal; the default stays 1.0, and
  wet stays 0 … 1.0, independent of dry. The dry-only path now saturates
  to the finite float range like the mixed path (only reachable near
  ±FLT_MAX).
- **Surround width: 0 … 5.0** (was 0 … 2.0); the default stays 1.0 and the
  processing is unchanged (side × width).
- **The limiter fades out last.** Switched off while another effect is
  fading out, the limiter stays fully on until those fades have completed,
  then fades out over the usual 20 ms. Before, all fades ran at once and
  the half-faded limiter could let a still-processed signal through: a
  swell above both the start and the end level, large at the new maxima.
  Single switching is unchanged; the limiter reads `turning_off` while it
  waits.
- Presets are written as **schema 3** (no new parameters). Schema-2 files
  from 1.1 load as `ok` with every value unchanged; CiAYN 1.1 lists
  schema-3 files as `incompatible` and leaves them untouched.
- GUI: the sliders follow the new ranges (engine metadata); the surround
  page's stereo-image shape stops at the card edge for widths above 2.5.

### Added
- Tests: `ciayn_v12_ranges_test` (boundaries in the DSP, registry, protocol
  and presets; dry 2.0 exactly ×2, width 5 exactly M ± 5S, live ramps,
  ±FLT_MAX, limiter ceiling with every maximum);
  `ciayn_protection_switch_test` (simultaneous switch-off for every subset,
  both request orders, rapid reversals, protection throughout);
  `ciayn_v11_render_test` (bit-exact with 1.1.0, `CIAYN_V110_RENDER`);
  `ciayn_v11_compat_test` (real 1.1.0 preset files in
  `tests/fixtures/v1.1`, rollback with `CIAYN_V110_PRESETS_TOOL`); a
  "maximal 1.2" case in the 32-combination switch matrix.

### Fixed
- **The engine could be killed by the kernel after a fade-out** (present
  since 1.0.0). Subnormal (denormal) samples, as in the tail of a player's
  fade-out, take a slow path on x86: with a long EQ (8191 taps) one audio
  cycle took about four times its period, the real-time thread never slept,
  and the kernel's real-time limit (RLIMIT_RTTIME, 200 ms) killed the
  engine with SIGKILL. systemd restarted it and applications stayed in the
  gate (fail-closed), but the sound stopped. The audio callback now flushes
  subnormals to zero (FTZ/DAZ) and restores the previous floating-point
  mode on return; worst cycle with the 8191-tap EQ on a fade-out: 92.9 ms →
  1.4 ms (21.3 ms period). Only values below 1.18e-38 (−758 dBFS) change;
  offline rendering is unchanged. Test: `ciayn_stereo_bridge_test`
  (subnormal input, mode restored).

### Validated
- Release candidate 5 on a real laptop (Fedora 45, PipeWire 1.6.12,
  WirePlumber 0.5.19): built-in speakers and Bluetooth earbuds (A2DP,
  SBC-XQ), automated suites and a listening test on both outputs. See
  [docs/validation/1.2.0-real-device-report.md](docs/validation/1.2.0-real-device-report.md).

### Known issues
- **F1:** *Stop routing* can make Brave pause playback when CiAYN's
  virtual output disappears. The stream is moved to the output device
  intact; pressing play continues unprocessed. Bypass and Enable are not
  affected.
- **F2:** an intermittent loud transient was observed once during the
  earbud width-1 test. Its source remains unconfirmed; 16 targeted
  repetitions did not reproduce it.

## [1.1.0] - 2026-12-08

Effect controls. See
[docs/release/RELEASE-NOTES-1.1.0.md](docs/release/RELEASE-NOTES-1.1.0.md).
At default settings the output is bit-identical to 1.0.0.

### Added
- A live, click-free **on/off switch for each effect**
  (`equalizer.enabled`, `clarity.enabled`, `surround.enabled`,
  `reverb.enabled`, `limiter.enabled`): a 20 ms crossfade; an effect that
  is off is skipped with latency compensation, so the chain latency never
  changes; turning on restarts the effect fresh (re-arm, warm-up,
  crossfade). `get_status` reports each stage's state (`on`, `off`,
  `turning_on`, `turning_off`).
- Master limiter: `limiter.output_gain_db` (−12 … +12 dB) and
  `limiter.output_pan` (balance), applied before the peak detector so the
  ceiling still holds. The ceiling is labelled "Threshold limit".
- Differential surround: `surround.delay_ms` (0 … 20 ms, side only),
  `surround.reverse` (L/R image swap), `surround.mix` (wet/dry) and
  `surround.lp_cutoff_hz` (2nd-order Butterworth low-pass on the side
  signal; 0 = off). L + R is preserved for every setting.
- Registry: the `boolean` parameter type and `off_value` (32 parameters).
  `ciayn-ctl set` accepts `on`/`off`/`true`/`false`.
- GUI: a switch in each effect page header, the new limiter and surround
  controls in the existing cards, wet/dry and mix shown in %, and the
  warning "No peak limiting — output gain and pan are inactive while this
  effect is disabled." while the limiter is off. No new pages or cards.
- Tests: bit-exact render comparison with 1.0.0 (`ciayn_v10_render_test`),
  real 1.0.0 preset fixtures (`ciayn_v10_compat_test`), the 32-combination
  switch matrix, effect-control unit tests, a CPU benchmark
  (`ciayn_bench`), a 1 h private-stack switching soak
  (`tests/live/switch_soak.py`); `live_gui_controls.py` covers the limiter
  switch, output gain and surround reverse in the audio.

### Changed
- Preset files are written as **schema 2**. Schema-1 (1.0) presets,
  exports and backups load as `upgraded` and are not rewritten on load.
  After a rollback to 1.0, presets saved by 1.1 are listed as
  `incompatible` and left untouched.
- Version 1.1.0.
- README: repository URL and clone instructions; the install example
  matches the user guide. User guide: `pipewire-utils` is a runtime
  requirement. `.gitignore`: two stray heredoc lines removed.

### Fixed
- A 1.0 whole-library backup could not be verified or restored by a newer
  schema: an older-schema preset recorded as `ok` is now accepted when it
  parses as `upgraded` (the recorded status stays covered by the
  manifest).

### Validated
- Real devices (Fedora 45 laptop: built-in speakers and Bluetooth AAC
  earbuds): all five switches click-free, every new limiter and surround
  control measured as specified, constant latency, 0 xruns, and the
  output follows a default-output switch without a WirePlumber restart.
  Details in the release notes.

### Known limitations
- All 1.0.0 [known limitations](docs/release/RELEASE-NOTES-1.0.0.md#known-limitations)
  still apply (for example, enabling routing restarts WirePlumber once and
  drops connected Bluetooth audio; connect Bluetooth after enabling).
- With the limiter switched off there is **no peak limiting**, and output
  gain and pan are inactive (by design; the GUI warns).
- Presets saved by 1.1 (schema 2) are listed as `incompatible` by 1.0.0
  after a rollback and left untouched; 1.0 presets keep working in 1.1.

## [1.0.0] - 2026-12-07

First release. Licensed GPL-3.0-or-later. See
[docs/release/RELEASE-NOTES-1.0.0.md](docs/release/RELEASE-NOTES-1.0.0.md)
for the validation summary and known limitations.

### Added
- `--version` for every installed executable: `ciayn-audio`,
  `ciayn-audio-gui`, `ciayn-presets`, `ciayn-preset-info`,
  `ciayn-routing`, `ciayn-ctl`, `ciayn-doctor` and `ciayn-install`.
- `ciayn-routing status` gains the fields `running_preset_source`
  (`engine` | `command-line`), `startup_preset` and `preset_modified`.
- Startup R4 hold (M20 P0): the verified output of the latch's confirming
  cycles is held in a bounded, preallocated ring and released in order.
  The first sound after an engine start is no longer muted. New status
  counters: `hold_cycles`, `hold_releases`, `hold_drained_frames`,
  `hold_discarded_frames`, `hold_overflow` and `readiness.hold_frames`.
- The effect chain is prepared at stream format negotiation, so startup
  has no `not_ready` cycles.
- M20 real-device validation tools in `tests/real/`: preflight, harness
  with an approval gate, blind listening tool, private rehearsal, startup
  probe and the full regression driver `regress.sh`.
- Live test `tests/live/preset_status_live.py`.
- CTest `ciayn_no_build_paths_test`.
- `LICENSE` (GNU GPL v3), SPDX identifiers, `CHANGELOG.md`, the user
  guide, the release notes and the M20 real-device report.
- `scripts/make-release.sh`. It builds the source archive and
  `SHA256SUMS`, then makes a clean Release build and runs the tests from
  the extracted archive.

### Fixed
- `ciayn-routing status` reported the engine's startup preset after a live
  preset change (for example, it kept showing `neutral` after
  `ciayn-ctl preset demo`). It now reports the engine's own preset identity
  from its control socket.
- Builds of the same commit in different directories produced different
  GUI binaries, and therefore different installer version ids: the source
  path was compiled into the GUI. The build tree now mirrors the install
  layout for the routing helper.
- GUI: after one of its two engine connections was lost, a ticket answer
  still arriving on the other one could show a parameter as "pending"
  instead of "unknown" (found by the 1.0.0 regression under parallel load;
  new deterministic test).
- Preset restore failed in rare cases when its safety snapshot name was
  already taken. It now retries with a new name and never overwrites.

### Changed
- Version 1.0.0 (was 0.1.0).
- The documented manual recovery stops the engine and gate units before
  restarting WirePlumber; the earlier order could leave a `guard-lost`
  gate.

### Milestones before 1.0.0
M1–M19 built the DSP core, PipeWire backend, Qt GUI, runtime control,
presets, import/export/backup, fail-closed routing and the per-user
installer. They are listed in the README's status table and in
`docs/architecture/`.

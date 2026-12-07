# Changelog

All notable changes to CiAYN Audio. Versions follow
[Semantic Versioning](https://semver.org/).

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

# Release checklist: CiAYN Audio 1.0.0

This covers M20 A9 (release changes) and A10 (tag and archive). All of it
is repository, build and private-stack work. The installed system was not
changed:
- 0.1.0 stays installed;
- the guard stays installed and disarmed;
- routing stays off.

## Triage of the M20 findings

| # | Finding (source) | Classification | Resolution / evidence |
|---|---|---|---|
| 1 | `ciayn-routing status` showed `neutral` after a live switch to `demo` (A3/A4) | **fixed** | The engine's control-socket identity is now authoritative. Unit tests (fake engine socket): live change, unsaved, socket missing, engine inactive. Private live test `tests/live/preset_status_live.py`: P2 failed before the fix and passes after it. |
| 2 | Two builds of one commit gave different GUI binaries and installer ids (A8) | **fixed** | The compiled-in source path was removed. CTest `ciayn_no_build_paths_test` fails on the old binary. With `SOURCE_DATE_EPOCH` (set by the release script), two builds in different directories are byte-identical with the same id. Without it, only the GUI differs (Qt rcc file times); documented in the release notes. Different trees still get different ids (`ciayn_install_test`). |
| 3 | HFP microphone silent, also with CiAYN off (A5) | documented limitation; not a CiAYN defect | Release notes, user guide §6. No working-microphone claim. |
| 4 | Enable's WirePlumber restart drops connected Bluetooth audio for about 80 s (A5 attempt 1) | documented limitation and procedure | Release notes, user guide §6: disconnect, enable, connect, select. |
| 5 | Live preset changes that need `--allow-reconfigure` (A4) | documented behaviour | User guide §5, release notes. |
| 6 | Startup R4 hold latency, ≤ 2 quanta until exact silence (P0) | documented limitation | Release notes; the real-device report. |
| 7 | Manual links bypass the gate | documented limitation (unchanged) | Release notes, user guide §9, `system-routing.md`. |
| 8 | CPU near the 5 % gate (4.07–4.45 % soak means) (A7) | documented; gate unchanged | Release notes, report. |
| 9 | `short_input` increments (+48, +12) (A7) | documented open item | No mute, silence or xrun observed. |
| 10 | 3 runtime lock files and 4 empty WirePlumber directories (A3, A2/A8) | documented leftovers; not deleted | Release notes, user guide §8. |
| 11 | WirePlumber saved state keeps CiAYN and test entries (A3, A5, A7) | documented; not erased | Release notes, report. |
| 12 | Persistent mode not run on real hardware (D3) | **unvalidated**, documented | Release notes. |
| 13 | The M20 regression driver was lost (P0) | **fixed** | Tracked `tests/real/regress.sh`. |
| 14 | `EngineControlTest::staleTicketsAcrossRestart` failed 1 of 3 parallel CTest runs (found by the 1.0.0 regression) | **fixed** | A real GUI ordering bug: a "pending" ticket answer on the remaining connection overrode "unknown" after a lost connection. Reproduced 11/60 under load; fixed; 60/60 after. New deterministic test `ticketAnswerAfterControlLost` (fails 3/3 without the fix). |

No new DSP features and no routing redesign.

## Release gates

- [x] Version 1.0.0 in CMake, `build-info.json`, the GUI, every
      executable's `--version` and the installer id prefix
- [x] `LICENSE` = GNU GPL v3 text, unmodified; SPDX `GPL-3.0-or-later`;
      third-party compatibility reviewed (README)
- [x] CHANGELOG, user guide, release notes (known limitations: tested
      versus unvalidated), M20 real-device report
- [x] The regression driver (`tests/real/regress.sh`, commit `81b71ea`):
      Release CTest ×3 parallel + serial, DSP-only, test-hooks build,
      isolated install check, guard_safety, gate_topology ×2,
      routing_safety, preset_status_live, GUI lifecycle ×3, routing,
      controls, presets and transfer, validation_private ×3,
      control_validation, pipewire_validation and the M20 rehearsal ×2
      all passed. Two steps reported failures, both analysed:
      - Debug CTest: `ciayn_no_build_paths_test` matched the DWARF debug
        paths of `-g` builds. The test now applies to build types without
        debug info; Debug CTest is 51/51 after that change.
      - The preflight compare: "changes since baseline: none". Its only
        BLOCKER is the known, deliberately kept runtime lock files, which
        were already present at the start; the one accounted change is a
        user volume.

      The real session's PIDs, default output and force-rate were
      unchanged in every step.
- [x] `scripts/make-release.sh`: clean committed tree; archive;
      `SHA256SUMS`; extracted Release build with `CIAYN_TEST_HOOKS=OFF`;
      full CTest; `ciayn-install check`; checksums verified
- [x] No private data in the archive: no evidence, recordings, device
      addresses, home paths or host names
- [x] Annotated tag `v1.0.0` (local only; nothing pushed or uploaded)

The results of each gate are recorded in the A9/A10 summary of the
release session.

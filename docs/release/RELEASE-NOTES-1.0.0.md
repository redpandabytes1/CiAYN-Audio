# CiAYN Audio 1.0.0: release notes

**Released:** 2026-12-07. **License:** GPL-3.0-or-later (see `LICENSE`).
**Source:** `ciayn-audio-1.0.0.tar.gz`, with its `SHA256SUMS`.

CiAYN Audio is a per-user audio enhancement application for Linux
desktops with PipeWire.

- **Effects:** a limiter, an FIR equalizer, differential surround,
  reverb and a clarity enhancer, controlled live from a Qt 6 GUI or from
  the command line.
- **Fail-closed routing:** while routing is on, applications are processed
  or muted, never played around CiAYN unprocessed, except through an
  explicit Bypass or Stop.

Installation, use and recovery: [docs/user-guide.md](../user-guide.md).
All changes: [CHANGELOG.md](../../CHANGELOG.md).

## Highlights

- Fail-closed system routing. It uses a gate sink and a WirePlumber gate
  guard, with engine readiness, an output latch and watchdog units.
- **Startup-safe output.** The first sound after an engine start is no
  longer dropped: the chain is prepared at format negotiation, and the
  verified output of the confirming cycles is held, not discarded.
- **Live control.** Every parameter can be changed while audio plays.
  User presets come with a startup preset, import/export, backup and
  restore.
- **Per-user, versioned installation.** `ciayn-install` supports upgrade,
  rollback, uninstall and verification without root; `ciayn-doctor`
  diagnoses read-only.
- New in 1.0.0:
  - `ciayn-routing status` reports the engine's **live** preset;
  - reproducible binaries;
  - `--version` on every executable;
  - the GPL-3.0-or-later license.

## Requirements

- PipeWire with **WirePlumber 0.5.19**. Routing refuses to start with any
  other WirePlumber version.
- A systemd user session.
- To build: CMake ≥ 3.24, a C++20 compiler, Qt ≥ 6.5 (Core, Gui, Network,
  Qml, Quick, QuickControls2) and the PipeWire development files.

## Validation summary

**Real hardware** (one Fedora 45 laptop: built-in speakers plus AAC
Bluetooth earbuds), on the 0.1.0 build of commit `a24b9ad`. The changes
since then do not touch the audio path; they were validated on private
PipeWire stacks and by the test suites.

| Area | Result |
|---|---|
| Enable / disable, 3 cycles on the speakers | 57/57; processing in 1.1–1.2 s; direct audio after disable in 0.7 s; **disable never restarted WirePlumber** |
| Accuracy | neutral preset bit-exact on the device's digital path; added latency 751 samples (15.6 ms at 48 kHz) plus one quantum |
| Fail-closed | 0 raw blocks / links while processing, through bypass, engine restarts, device switches, Bluetooth disconnect/reconnect, the HFP switch and a 44.1 kHz rate change |
| Soaks | 2 h speakers 26/26 and 30 min Bluetooth 29/29: 0 unconfined, 0 CiAYN xruns, CPU mean 4.45 % / 4.07 % of one core, RSS flat |
| Bluetooth (AAC) | follows the default; recovery after disconnect/reconnect ≈ 0.1 s; no disconnects in 30 min |
| 44.1 kHz graph | negotiated by the speakers; CiAYN re-prepared and processed; settings restored exactly |
| Install lifecycle | upgrade, rollback, re-upgrade, uninstall, reinstall and guard: 183/183 |
| Listening (informal) | no audible artefacts; the user preferred `neutral` |

**On this release:**
- the full CTest suites (Release, Debug, DSP-only);
- every private-stack live suite and the M20 rehearsal;
- a clean build and test from the release archive.

The full report is in
[docs/validation/m20-real-device-report.md](../validation/m20-real-device-report.md).

## Known limitations

### Tested and documented behaviour

1. **Enabling routing restarts WirePlumber once.**
   - Audio stops for about a second.
   - **Connected Bluetooth audio is dropped for about 80 s**, and the
     default may fall back to the speakers.
   - Procedure: disconnect Bluetooth, enable, wait for `processing`, then
     connect and select the device.
   - Connecting, switching and disabling do not restart WirePlumber.
2. **Bluetooth headset (HFP) microphone.**
   - On the test system the earbuds' microphone recorded digital silence,
     **with CiAYN off as well**.
   - CiAYN handled the HFP profile switch safely: playback stayed
     processed, and nothing played around it.
   - CiAYN processes playback only. **Microphone use is not validated.**
3. **Changes that need a reconfiguration.** Reverb pre-delay, equalizer
   bands and preset switches such as `neutral` → `demo` cannot be applied
   gap-free.
   - `ciayn-ctl` refuses them unless `--allow-reconfigure` is given.
   - With the flag, the engine reconfigures with a short, muted gap, never
     unprocessed audio.
   - The GUI asks for confirmation.
4. **Startup latency.** After an engine start that has sound in its first
   quanta, output runs up to 2 quanta late:
   - 5.7 ms on a fresh start;
   - 27–43 ms when routing is enabled during playback.

   This lasts until the first stretch of exact digital silence. With
   continuous material it lasts until the sound stops. Steady-state
   latency is unaffected.
5. **Links made by hand bypass CiAYN.** `pw-link`, qpwgraph, Helvum or any
   tool that links directly can connect an application to an output around
   CiAYN. This is **not detected or reported**. Moves made through
   WirePlumber, such as `pactl move-sink-input` or sound settings, are
   covered.
6. **CPU headroom is small.** The engine used 4.1–4.5 % of one core on
   average in the soaks, against the 5 % design target.
7. **`short_input` counter increments** of about 0.007 % of cycles were
   seen in the soaks. No mute, silence or xrun was associated with them;
   the cause has not been analysed.
8. **Leftovers by design.** CiAYN does not delete these:
   - 3 empty lock files in `$XDG_RUNTIME_DIR` after the first enable
     (removed at logout);
   - 4 empty WirePlumber configuration directories after the guard is
     uninstalled;
   - entries that WirePlumber saves in `~/.local/state/wireplumber` for
     CiAYN's sinks (for example the `ciayn-audio-sink` volume).

   `~/.config/CiAYN` (presets, settings) is kept on uninstall.
9. **WirePlumber 0.5.19 only.** The guard depends on WirePlumber
   internals. If WirePlumber is upgraded while routing is on, audio stays
   muted (fail-closed) until `ciayn-routing disable`.
10. **Explicit-target streams are held** (muted) while routing is on. They
    are listed by `status` and `ciayn-doctor`.

### Not validated on real hardware

- **Persistent mode** (`ciayn-routing enable --persistent`): tested on
  private stacks only.
- Long-running operation at 44.1 kHz. The real rate change was verified,
  then reverted. 96 kHz is not offered by the tested speakers.
- Bluetooth codecs other than AAC, other devices and other machines.
- Mixed real-world workloads (many streams, calls, video) beyond the
  continuous soak load.
- Acoustic quality beyond informal listening. The objective measurements
  cover the digital path only.

## Reproducible builds

**Source archive.** The release archive is produced by `git archive` from
the tagged commit, so it is reproducible from the tag.

**Binaries.** No source or build path is compiled into any binary; a CTest
checks this. With `SOURCE_DATE_EPOCH` set in the build environment, as
`scripts/make-release.sh` does, two builds of the same source in different
directories give byte-identical binaries and the same `ciayn-install`
version id. **Without `SOURCE_DATE_EPOCH`**, Qt's resource compiler
records file times, so only `ciayn-audio-gui` differs between builds, and
the version ids differ. Binary reproducibility also assumes the same
compiler, Qt and PipeWire versions.

## Upgrading from 0.1.0

```sh
tools/ciayn-install install --build build   # 0.1.0 becomes "previous"
ciayn-routing restart                       # only if routing is on
```

Then run `ciayn-install rollback` to go back. Presets and settings are
compatible and are not modified.

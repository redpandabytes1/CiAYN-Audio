# CiAYN Audio - Installation (M19)

CiAYN Audio installs **per user**, without root and without touching
system files. `tools/ciayn-install` installs a built tree into a versioned
directory and switches to it atomically, so an upgrade can always be rolled
back.

## Layout

```
~/.local/lib/ciayn/versions/<version>-<hash>/   one immutable tree per build
    bin/ciayn-audio  ciayn-audio-gui  ciayn-presets  ciayn-preset-info
        ciayn-routing  ciayn-ctl  ciayn-doctor  ciayn-install
    share/ciayn-audio/build-info.json                  version, test_hooks=false
    share/ciayn-audio/wireplumber/…                    the gate guard (source copy)
    share/ciayn-audio/ciayn-audio.desktop.in
    share/icons/hicolor/scalable/apps/ciayn-audio.svg
~/.local/lib/ciayn/current  -> versions/<id>        what everything runs
~/.local/lib/ciayn/previous -> versions/<id>        the rollback target
~/.local/bin/{ciayn-audio-gui,ciayn-routing,ciayn-ctl,ciayn-doctor,ciayn-presets,ciayn-install}
                                                     launchers: exec current/bin/<tool>
~/.local/share/applications/ciayn-audio.desktop     desktop entry (with the GUI)
~/.local/share/icons/hicolor/scalable/apps/ciayn-audio.svg
~/.local/share/ciayn-audio/install-manifest.json    every installed file with SHA-256
```

- `<hash>` is the first 12 hex digits of the SHA-256 over the tree's file
  list and file hashes. Installing the same build twice is a no-op.
- The launchers and systemd units refer to `current/`, never to a version
  directory. Upgrades and rollbacks therefore need no unit rewrites.
  `ciayn-routing` maps a binary path inside the current version (as the
  GUI passes it) to `current/` as well.
- Only `current` and `previous` are kept; older versions are removed.

## Never touched

- `~/.config/CiAYN`: presets, startup selection, GUI settings. The installer
  and `ciayn-doctor` never read, write or remove it. Uninstalling keeps it.
- The user's WirePlumber configuration. Only the two gate guard files are
  ever written there, by `ciayn-routing guard install`, on explicit request.
- System files and services. Installing does not enable routing; routing is
  turned on in the GUI or with `ciayn-routing enable`.

## Commands

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCIAYN_BUILD_GUI=ON
cmake --build build -j
tools/ciayn-install check   --build build     # read-only preflight
tools/ciayn-install install --build build     # install or upgrade (alias: upgrade)
ciayn-install verify                          # every file against the manifest
ciayn-install status [--json]
ciayn-install rollback                        # switch current <-> previous
ciayn-install uninstall [--disable-routing]
```

**`install` / `upgrade`:**
1. Check the build directory (`CMakeCache.txt`). Refuse a build configured
   with `-DCIAYN_TEST_HOOKS=ON`, which has test-only fault injection, or
   one without the PipeWire engine.
2. Run `cmake --install` into a staging directory next to the versions.
3. Verify the staged tree:
   - every required file is present;
   - `build-info.json` says `test_hooks: false`;
   - there are no test or development executables (`*_test`,
     `ciayn-control-sim`, probes).
4. Rename the staged tree into place, then switch `previous` and `current`
   (atomic symlink replace).
5. Write the launchers, the desktop entry and the icon.
6. Prune old versions and write the manifest.
7. Migrate a Milestone 13 installation (`~/.local/lib/ciayn-audio`), using
   its own uninstall, which restores any backup it made.
8. If the gate guard was installed earlier, update it to the installed
   version (it is never installed by `install` itself).
9. If routing is enabled, the running engine keeps the old binary until
   `ciayn-routing restart` or the next login.

**Files that are not ours.** A file at a launcher or desktop path that
`ciayn-install` did not write is not overwritten: `install` refuses unless
`--replace` is given. With `--replace` the file is kept as
`*.ciayn-backup-<time>`, recorded, and restored by `uninstall`. A file
`ciayn-install` wrote and you edited afterwards is set aside as
`*.ciayn-modified` on upgrade and kept by `uninstall`.

**`rollback`** switches to `previous`, but only if that tree still verifies.
It updates an installed gate guard to the rolled-back version. Apply it to
running routing with `ciayn-routing restart`.

**`uninstall`** proceeds only when routing is off, unless you pass
`--disable-routing`. It then:
1. removes the gate guard (`ciayn-routing guard uninstall`, which restores
   anything it set aside);
2. removes the launchers, desktop entry and icon (only if unchanged) and
   restores backups;
3. removes the version trees, the links and the manifest.

**Exit status:** 0 ok; 1 failed or verification differences; 2 refused
(bad build, test hooks, routing enabled, foreign files).

## Diagnostics: `ciayn-doctor`

`ciayn-doctor [--json]` is **read-only**: it writes no file and starts,
stops or reconfigures nothing. It reports:

- PipeWire and WirePlumber versions, and whether the gate guard supports
  this WirePlumber (0.5.19);
- the installation verified against the manifest;
- the routing safety state, the failure reason, and the unit states;
- the guard: installed and current, and while routing is on, armed and
  effective, plus held streams;
- WirePlumber journal messages about the guard in this boot;
- whether a CiAYN node is the default output (it must never be);
- whether the preset directory is readable (listed only, not read).

Exit status: 0 ok, 1 warnings, 2 errors. Each warning and error comes with
a hint (`retry`, `disable`, `guard install`, `rollback` …).

## Gate guard compatibility

The guard is tested with **WirePlumber 0.5.19**.
- With any other version, `ciayn-routing enable` refuses (step E0), and
  `ciayn-doctor` warns.
- If WirePlumber is upgraded while routing is on, the guard's self-check
  fails at the next WirePlumber start. The guarded WirePlumber then exits,
  nothing is linked, and audio stays **muted**, with a notification.
- Recover with `ciayn-routing disable` (direct, unprocessed audio), or
  install a CiAYN release tested with the new version.

See `system-routing.md` → *Manual recovery* for the steps without CiAYN's
tools.

## Tests

- `tests/tools/ciayn_install_test.py` (CTest `ciayn_install_test`) runs in a
  temporary HOME. It covers:
  - a real `cmake --install` of the build, with production executables only;
  - refusal of test-hook builds and incomplete or foreign trees;
  - launchers, the desktop entry (`desktop-file-validate`) and the icon;
  - idempotent reinstall, upgrade, pruning, rollback, and verify detecting
    a modified file;
  - user-modified and foreign files with backup and exact restore;
  - the routing interlock, gate guard sync, and Milestone 13 migration;
  - an uninstall that leaves HOME exactly as before, with `~/.config/CiAYN`
    byte-identical throughout.
- `tests/tools/ciayn_doctor_test.py` (CTest `ciayn_doctor_test`) covers
  every check and exit status, with fake version commands, a fake routing
  status and a fake installation. HOME is byte-identical after every run,
  and the test fails if any session-changing command (`systemctl`,
  `pw-metadata`, `pw-link`, `wpctl`, `pw-cli`) is ever invoked.

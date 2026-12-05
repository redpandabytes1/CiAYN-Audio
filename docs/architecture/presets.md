# CiAYN Audio - User Presets & Profile Management (v1, Milestone 17)

## Purpose

Before M17, every DSP parameter could be changed live (M15, M16), but
nothing was kept. Stopping routing, a crash or a reboot returned to a
factory preset. M17 adds **user presets**:

- saved as versioned JSON files, one per preset;
- managed from the GUI (Dashboard → Presets), from `ciayn-presets` and from
  `ciayn-ctl`;
- applied to the running engine **as one complete configuration, without a
  restart** (`load_config`);
- restored **before the first audio cycle** when the engine starts (the
  *startup preset*), including after a crash restart or a re-enable.

The factory presets `neutral` and `demo` are unchanged. They stay compiled
in and read-only; "Duplicate" turns one into an editable user preset.

## Components

| Component | Where | Qt |
|---|---|---|
| `ciayn_presets` library: file format, store, startup resolution | `include/ciayn/presets/`, `src/presets/` | no |
| Shared parameter-set parser (`parse_parameter_set`, `config_json`, `same_config`) | `include/ciayn/control/param_json.hpp` | no |
| Atomic file writes (`write_atomic`) and the directory lock | `include/ciayn/control/safe_file.hpp` | no |
| Engine: `load_config`, `adopt_preset`, `detach_preset`, preset identity | `LiveController`, `Protocol` | no |
| `ciayn-presets` CLI | `apps/presets_cli/` | no |
| `ciayn-ctl preset custom:…`, `save-as`, `delete` | `tools/ciayn-ctl` | – |
| `ciayn-routing --preset startup --preset-dir DIR` | `tools/ciayn-routing` | – |
| `PresetManager` (QML singleton), Presets card and dialogs | `apps/gui/src/preset_manager.*`, `qml/components/PresetList.qml` | yes (GUI only) |

`ldd` of `ciayn-audio`, `ciayn-control-sim`, `ciayn-preset-info` and
`ciayn-presets` shows no Qt.

## Preset file format (schema v1)

Directory: `$XDG_CONFIG_HOME/CiAYN/presets/`, else
`~/.config/CiAYN/presets/`. Every tool accepts `--preset-dir DIR`; the GUI
also reads `CIAYN_PRESET_DIR`.

One file per preset, named `<id>.json`, where `id` is 32 lowercase hex
characters (128 random bits). **File names never come from preset names**,
so names need no escaping and cannot cause path traversal.

```json
{
  "format": "ciayn-preset",
  "schema_version": 1,
  "id": "3f2c…",
  "name": "Late night",
  "description": "Softer limiter, narrow stage",
  "created": "2026-12-05T10:15:02Z",
  "modified": "2026-12-05T10:20:44Z",
  "revision": 3,
  "source": {"kind": "factory", "preset": "demo"},
  "created_with": {"app": "ciayn-audio", "version": "0.1.0", "sample_rate": 48000},
  "parameters": { "…all 21 parameters, as get_parameters reports them…": 0 }
}
```

- **`name`:** 1–64 characters of UTF-8, trimmed, no control characters;
  unique among user presets (case-insensitive). `Neutral` and `Demo` are
  reserved.
- **`description`:** optional, at most 512 bytes.
- **`revision`:** incremented on every write. Update, rename and delete
  must name the revision they read, so a change made elsewhere meanwhile
  is never silently overwritten (`conflict`).
- **`parameters`:** all 21 registry parameters in the `get_parameters` /
  `set_parameters` format. Numbers are written in the shortest round-trip
  form, so saving and loading are bit-exact.

**Validation on read:**
1. size ≤ 64 KiB; strict, bounded JSON (UTF-8, no duplicate keys, no NaN);
2. `format`, a known `schema_version`, and an `id` equal to the file name;
3. the name rules;
4. every value through the registry (`find_parameter`, `parse_value`,
   `check_value`), then the whole set through `check_config` (independent
   of the sample rate).

Checks that depend on the rate (EQ band frequency vs. Nyquist, reverb
damping < 0.45·fs, the reverb delay memory) are evaluated at 44.1, 48 and
96 kHz and **reported as warnings** ("not valid at 44100 Hz: …"). The
engine decides at its actual rate.

**Listing states:**

| `status` | Meaning | Loadable |
|---|---|---|
| `ok` | valid | yes |
| `upgraded` | an older schema, filled in memory from the added-in table; rewritten only when saved | yes |
| `invalid` | corrupt JSON, wrong owner, hard link, too large, bad name, invalid value, … (`error` says which) | no; delete only |
| `incompatible` | newer `schema_version`, or a parameter unknown to this version (never dropped) | no; delete only |

**Compatibility.** Unknown top-level members, written by a newer CiAYN,
are kept: every rewrite edits the parsed document in place. Files are
always written in the current schema. Older schemas go through an explicit
migration chain; parameters added later come from an *added-in* table
(id, schema version, neutral default).

**Startup selection:** `startup.json` in the same directory:

```json
{"format": "ciayn-startup", "schema_version": 1, "preset": "custom:<id>"}
```

`preset` is `neutral`, `demo` or `custom:<id>`. A missing `startup.json`
means `neutral`.

## Storage safety

- The directory is opened with `open_secure_dir` (as for the control
  socket): it must be owned by the user, not group/other-writable, and not
  a symlink. A missing leaf is created 0700 when something is written. All
  operations are relative to that directory descriptor (`openat`,
  `renameat`, `unlinkat`, `O_NOFOLLOW`).
- A file is used only if its name matches `^[0-9a-f]{32}\.json$` (or
  `startup.json`), and it is a regular file owned by the user, with one
  link, ≤ 64 KiB. Other entries are ignored; a preset-like file that fails
  these checks is listed as `invalid` with the reason.
- **Atomic write:** a temporary file `.<name>.tmp-<random>` (0600,
  `O_EXCL`), written and `fsync`ed, then `renameat2(RENAME_NOREPLACE)` for
  a new preset or `renameat` for an update, then `fsync` of the directory.
  A crash leaves either the complete old file or the complete new file.
  Leftover temporary files are ignored and removed after 10 minutes.
- **Lock:** every change holds `flock(LOCK_EX)` on `presets/.lock`, which
  is never removed, for milliseconds. The engine's startup resolution
  takes `LOCK_SH` (waiting at most 500 ms, then reading without it; the
  files are atomic either way).
- Corrupt files are never deleted automatically and never loaded.
  Directory errors (EACCES, ENOSPC, EROFS, …) are reported as such; nothing
  is half-written.

## Deleting a preset that is active, the startup preset, or both

Deleting **never changes the audio and never restarts the engine**. It
never leaves `startup.json` naming a missing preset, and it never lets the
engine go on presenting the deleted preset as saved.

`PresetStore::remove(id, expected_revision, startup_replacement)`, under
the exclusive lock:
1. re-read: factory → `factory_immutable`; another revision → `conflict`;
2. if `startup.json` selects this preset, `startup_replacement` is required
   (`neutral`, `demo`, or another valid user preset) and `startup.json` is
   rewritten to it **first**;
3. `unlinkat`, then `fsync` of the directory;
4. if the unlink fails, `startup.json` is restored and the error returned.
   If the restore fails too, both errors are reported, and the startup
   selection is the (valid) replacement while the preset still exists.

Because the startup selection moves off the preset *before* the file goes,
a crash at any point leaves a consistent state.

On the engine side, after a successful delete the GUI and `ciayn-ctl
delete` send `detach_preset {preset_id}`: the identity becomes **unsaved**
(`detached_from {id, name, reason: "deleted"}`, `preset_modified: true`).
`desired_`, the audio and open tickets are untouched, and no ticket is
issued. The command is idempotent, so the GUI resends it after an unknown
outcome (the one exception to M16's never-resend rule).

For deletions the engine is not told about (the CLI without `ciayn-ctl`,
a GUI that was closed): the engine checks, at most once a second when
serving `get_status` / `get_parameters`, that its active preset's file
still exists (`fstatat` on the preset directory descriptor opened at
startup). If it is gone, it detaches itself with `reason: "missing"`. A
GUI that connects to an engine whose custom preset is not in the store
also sends `detach_preset`.

| Deleted preset is… | Delete dialog | Store | Engine | Afterwards |
|---|---|---|---|---|
| active only | "‘X’ is in use. The current sound is kept as an unsaved configuration." | unlink | `detach_preset` → unsaved | "Unsaved (was “X”)", modified; Save as… enabled, Update disabled |
| startup only | "‘X’ is the startup preset. At the next start CiAYN will use: [Neutral ▾]" | startup → replacement, then unlink | – | the startup marker moves |
| both | both texts and the selector | startup → replacement, then unlink | `detach_preset` → unsaved | both of the above |

## Applying a complete configuration (`load_config`)

`load_config {parameters, label?, allow_reconfigure?}` (protocol v1,
additive; see [runtime-control.md](runtime-control.md#additions-in-m17-protocol-still-v1)):

- `parameters` must contain **all 21** parameters. A missing or unknown id,
  or any invalid value, rejects the whole request (listing the parameters)
  with no ticket and no change.
- The set is then checked at the prepared rate (`check_config`).
- One of three paths runs, each all-or-nothing:
  1. **no difference:** the ticket is applied at once;
  2. **a reconfigure-class parameter differs** (tap count, room size,
     pre-delay, lookahead, or EQ without a live EQ):
     `requires_reconfigure` unless `allow_reconfigure`. Otherwise one
     quiescent re-prepare of the whole candidate, with full rollback of the
     values *and the preset identity* on failure;
  3. **only live parameters and/or the EQ differ:** without an EQ change,
     one batch of updates (one audio cycle). With an EQ change, a **staged
     composite**: the FIR is designed on the worker while `desired_` and the
     audio stay unchanged (other changes get `reconfigure_in_progress`
     meanwhile). Then **one batch** carries the `eq_switch` and every live
     update, so the 20 ms EQ crossfade and the live ramps start in the same
     cycle. A design failure rejects the ticket (`design_failed`) with
     nothing published.

The audio thread sees only existing control targets through the existing
whole-batch queue. There is no new real-time code and no DSP change.

The label (`{"source":"custom", id, name, revision}`) becomes the engine's
**preset identity**. `get_status` / `get_parameters` report `preset`,
`preset_source` (`factory` | `custom` | `unsaved`), `preset_id`,
`preset_revision` and `detached_from`.

`preset_modified` is now an exact comparison of the current values with
the last loaded or adopted configuration: changing a value and changing it
back clears it. It is always true for an unsaved configuration.

`adopt_preset {label, parameters?}` gives the engine its identity after a
Save As or Update. The parameters must equal the engine's current values
exactly, else `conflict` (they changed after the client's snapshot). It
also handles a rename of the active preset (no parameters, same id).

## Startup restoration

`ciayn-audio` and `ciayn-control-sim` accept `--preset
neutral|demo|startup|custom:<id>` and `--preset-dir DIR`. In `main()`,
before the controller and before any prepare:

1. the request is resolved through the store (`startup` reads
   `startup.json`) under the shared lock;
2. on success, the configuration is stored into the chain and the identity
   set; the banner and `get_status.startup` report
   `{requested, loaded: "custom:<id>", error: null}`;
3. on failure (missing, corrupt, incompatible, invalid), the engine runs
   **neutral** and reports the reason in `startup.error` (and stderr / the
   journal). Routing stays up instead of crash-looping under
   `Restart=on-failure`. An explicit `--preset custom:<id>` on a manual
   (non-`--smart`) command line exits 2 instead.

**Rate check before the first prepare.** If the startup configuration is
invalid at the rate PipeWire actually negotiates (for example a reverb
damping valid at 48 kHz but not at 44.1 kHz), the controller falls back to
neutral before preparing, with `startup.error` "not valid at 44100 Hz: …".
This avoids a `prepare_failed` silence.

`ciayn-routing enable` / `restart` / `install` default to `--preset
startup` and always pass an absolute `--preset-dir`, because the systemd
user manager may not share the shell's `XDG_CONFIG_HOME`. A crash restart
(same argv), a re-enable and a reboot with the installed unit therefore
all re-read `startup.json` and the preset file. Changes to the startup
selection take effect at the next start; the running engine is never
restarted for them.

**Migration:** the M14–M16 GUI setting `routing/preferredPreset` is
written once as the startup selection if `startup.json` does not exist,
then removed from the GUI settings.

## Tools

`ciayn-presets` (C++, no Qt; `--json`, `--preset-dir`; exit 0 ok, 1
refused, 2 usage/validation):

```
ciayn-presets list
ciayn-presets show ID|NAME|neutral|demo
ciayn-presets validate FILE
ciayn-presets save --name N [--description D] --values JSON|-
ciayn-presets update ID --revision R --values JSON|-
ciayn-presets rename ID --revision R --name N
ciayn-presets duplicate ID|NAME|neutral|demo --name N
ciayn-presets delete ID|NAME [--revision R] [--startup-replacement SEL]
ciayn-presets startup [get | set neutral|demo|custom:ID]
```

`--values` accepts `show --json` output or a bare parameter object.

`ciayn-ctl`:

```
ciayn-ctl --wait preset custom:ID|NAME    # load_config, add --allow-reconfigure if needed
ciayn-ctl save-as NAME [--description D]   # get_parameters -> save -> adopt_preset
ciayn-ctl delete ID|NAME [--startup-replacement SEL]   # -> detach_preset if active
ciayn-ctl status                           # source, id, detached_from, startup result
```

## GUI

The Dashboard's Presets card replaces the two factory tiles:

- factory rows (Neutral, Demo; "factory · read-only"), then user presets
  by name, with their status;
- per row: **Load** (live; the existing reconfiguration dialog when
  needed), **Set as startup**, **Duplicate…**, and for user presets
  **Rename…** and **Delete…**;
- the active row and "modified" come from the **engine's** identity; the
  startup marker from `startup.json`;
- **Save as…** (enabled when the engine has settled) and **Update “X”**
  (only when the active preset is a user preset and modified; asks for
  confirmation and shows when it was last saved);
- loading over unsaved changes asks "Discard unsaved changes?";
- a startup failure is shown ("At start-up (preset “startup”): … — started
  with Neutral").

With routing off, Load is disabled and **Set as startup** is the action.
Enable then passes no preset, so `ciayn-routing` uses `startup`. The
effect pages show the startup preset's values (user presets through
`ciayn-preset-info --values`).

`PresetManager` calls the Qt-free store synchronously (milliseconds) and
shows its messages verbatim. A `QFileSystemWatcher` reloads the list when
another program (the CLI, another GUI) changes the directory. Self-tests
always use a temporary preset directory.

## Validation

**Unit tests (CTest):**
- `ciayn_preset_file_test`: round trip of all 21 parameters (bit-exact),
  unknown members kept, unknown parameter → incompatible, missing parameter,
  schema / format / id checks, name rules, hostile JSON, rate warnings;
- `ciayn_preset_store_test`: CRUD, `RENAME_NOREPLACE`, revision conflicts,
  `factory_immutable`, injected faults after each write step, hostile files
  (symlink, hard link, FIFO, group-writable or symlinked directory, `../`,
  oversize), a read-only directory, concurrent writers, the startup
  selection, every deletion case and fault of §"Deleting", and 1000 rounds
  of deletion racing the engine's startup resolution (never "not found");
- `ciayn_load_config_test`: atomic validation, the three paths (one batch;
  the staged EQ composite in one cycle; reconfiguration with rollback),
  design failure, suspended graph, supersession, not-yet-prepared,
  `adopt_preset`, exact `preset_modified`, startup (custom, corrupt,
  44.1 kHz fallback), `detach_preset` and the self-check, `rt_guard` on a
  composite batch, and the worst-case request size (< 16 KiB);
- `ciayn_protocol_test`: the new commands, fields and capabilities; fuzz.

**Tool tests:** `ciayn_presets_tool_test` (every subcommand, exit codes,
conflicts; simulator startup: custom, missing, corrupt, 44.1 kHz fallback,
no directory), `ciayn_routing_test` (argv and unit text with `--preset
startup --preset-dir`), `ciayn_ctl_test` (`preset custom:`, `save-as`,
`delete`).

**GUI tests:** `ciayn_gui_preset_manager_test` (listing with invalid and
incompatible rows, name rules, replacements, the migration, changes by
another process through the watcher, detach after a reconnect);
`engine_control_test` row "e" (an uncertain `load_config` is never
resent); `ciayn_gui_qml_presets_test` (`--self-test-presets`: Save As,
Update, a stale Update, Duplicate, Load with a reconfiguration (cancel,
then confirm), a live Load, Rename of the active preset, Set as startup,
Delete in its three cases and cancelled, an injected delete failure, and an
external delete; all through the real UI against the simulator, checked
with `ciayn-ctl` and the files).

**Live test** (manual): `tests/gui/live_gui_presets.py` with a temporary
`ciayn-test-gui-preset` sink and a temporary preset directory:

```bash
python3 tests/gui/live_gui_presets.py build/bin/ciayn-audio build/bin/ciayn-presets /tmp/ciayn-m17
```

It checks:
- the startup preset from the first non-silent output block (peak
  −10.00 dBFS, L/R correlation 1.00000, +6 dB at 1 kHz);
- a live custom load with no gap;
- a reconfiguring preset whose delay change equals the reported latency
  change;
- save-as;
- a SIGKILL crash restart that comes back with the startup preset
  (measured);
- deleting the active startup preset during playback (no gap, values
  unchanged, unsaved), then a restart with Neutral;
- a corrupt startup file (neutral and an error, audio flowing);
- 0 xruns, the default output unchanged, nothing left behind, and
  `~/.config/CiAYN` untouched.

The engine side is driven with `ciayn-ctl`, which sends the same requests
as the GUI.

## Limitations (v1)

- Changes to the startup selection apply at the next start.
- No import/export UI (files can be copied; `ciayn-presets validate FILE`
  checks one), no sync, no per-device profiles.
- Labels are asserted by the client (same-user socket). The engine
  validates every value; the identity is display information.
- An engine without a usable preset directory relies on `detach_preset`
  alone (no self-check).

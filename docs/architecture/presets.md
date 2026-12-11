# CiAYN Audio - User Presets & Profile Management (v1, Milestone 17; M18 import, export & backup)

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

M18 makes presets portable: single-preset **export** and **import** (with a
preview and an explicit conflict policy), a whole-library **backup** in one
checksummed file, and a transactional **restore** with crash recovery. See
[Import, export, backup and restore (M18)](#import-export-backup-and-restore-m18).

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
| M18: SHA-256 / base64 (`digest`), export / import (`transfer`), backup / restore plans (`backup`), the restore transaction (`restore.cpp`), the engine's active-preset probe (`probe`) | `include/ciayn/presets/`, `src/presets/` | no |
| M18: `PresetJobs` worker thread, transfer dialogs | `apps/gui/src/preset_jobs.*`, `qml/components/PresetTransferDialogs.qml` | yes (GUI only) |

`ldd` of `ciayn-audio`, `ciayn-control-sim`, `ciayn-preset-info` and
`ciayn-presets` shows no Qt.

## Preset file format (schema v3 since 1.2)

**Schema 3** (CiAYN 1.2) adds no parameters. It widens two ranges:
`reverb.dry` up to 2.0 and `surround.width` up to 5.0.
- **Schema-2 files from 1.1** load as `ok`, with every value unchanged.
  They are not rewritten until you save them.
- **Why a new schema.** 1.1 would reject a value such as `reverb.dry` 1.5
  as out of range and list the file as `invalid` (delete only). With
  schema 3 it lists every file saved by 1.2 as `incompatible` instead:
  never loaded, changed or offered for deletion as broken.
- **Rollback to 1.1.** Presets saved by 1.2 are `incompatible` in 1.1 and
  left byte-identical; presets that 1.2 only read stay schema 2 and keep
  working. A 1.2 backup is refused by 1.1 (its schema-3 entries do not
  match their recorded status).
- **Tests.** `tests/tools/v11_compat_test.py` checks this against real
  files written by `ciayn-presets` 1.1.0 (`tests/fixtures/v1.1`), and with
  `CIAYN_V110_PRESETS_TOOL` the rollback with the 1.1.0 binary.

### Schema 2 (1.1)

**Schema 2** (CiAYN 1.1) adds 11 parameters: the five `<effect>.enabled`
switches, `limiter.output_gain_db`, `limiter.output_pan`,
`surround.delay_ms`, `surround.reverse`, `surround.mix` and
`surround.lp_cutoff_hz`. Each is listed in `added_parameters()` with
`since_schema` 2.
- **Schema-1 files from 1.0.** They load as `upgraded`. Every 1.0 value is
  kept, and each new parameter gets the default that sounds exactly like
  1.0: switches on, gain 0 dB, centre, no delay, reverse off, mix 1, LP
  off.
- **Reading never rewrites a file.** Only an explicit save writes, always
  in schema 2.
- **1.0 backups.** A 1.0 backup records `ok` for its schema-1 files. 1.1
  reads them as `upgraded`, and this specific difference is accepted.
  Every other status mismatch is still refused.
- **Rollback to 1.0.** CiAYN 1.0 lists a schema-2 preset as `incompatible`
  and never loads or changes it. Presets saved by 1.1 are usable again
  after upgrading.
- **Tests.** `tests/tools/v10_compat_test.py` checks all of this against
  real files written by `ciayn-presets` 1.0.0 (`tests/fixtures/v1.0`).
  With `CIAYN_V100_PRESETS_TOOL` it also checks the 1.0.0 binary.

The format below is shown as written by 1.0 (schema 1). Schema 2 differs
only in `schema_version` and the added parameters.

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
  "created_with": {"app": "ciayn-audio", "version": "1.0.0", "sample_rate": 48000},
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
  is never removed, for milliseconds. Since M18 **every reader** (list,
  show, startup, export, backup, the engine's startup resolution and its
  self-check) holds `LOCK_SH` and never reads without it: a lock that
  cannot be taken in time gives a *busy* result, never an unlocked read
  (see [Readers during a restore](#readers-during-a-restore)).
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
   `startup.json`) under the shared lock. While a restore holds the
   library, resolution is retried in 500 ms rounds for up to 10 s, then
   the engine starts with neutral and `startup.error` "preset library busy
   (a restore is in progress); started with Neutral" (M18);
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
refused, 2 usage/validation, 3 backup integrity failure):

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
ciayn-presets export ID|NAME|neutral|demo --output FILE [--force]           # M18
ciayn-presets import FILE [--name N] [--on-conflict rename|skip] [--dry-run]
ciayn-presets backup --output FILE [--force]
ciayn-presets verify-backup FILE      # with an existing library: also the restore preview
ciayn-presets restore FILE [--mode merge|replace] [--on-conflict keep-local|keep-both|use-backup]
                           [--startup keep|backup] [--dry-run] [--yes]
ciayn-presets recover                 # report / finish an interrupted restore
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
`ciayn-test-gui-preset` sink and a temporary preset directory (since M19 on
a private PipeWire + WirePlumber; the crash must leave the player muted in
the gate, never direct):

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
- No sync and no per-device profiles. Backup checksums detect corruption,
  not tampering (see M18 below).
- An explicit restart (or a crash restart) of the engine briefly passes
  **unprocessed** audio to the output until the new engine processes
  (about 50 ms measured in the M18 live test). The startup preset applies
  from the new engine's first processed block; the unprocessed interval
  itself is routing behaviour, unchanged by M17/M18.
- Labels are asserted by the client (same-user socket). The engine
  validates every value; the identity is display information.
- An engine whose preset directory does not exist yet makes no judgement
  about its active preset until the directory appears (M18: the probe then
  opens it); until then it relies on `detach_preset` alone.

## Import, export, backup and restore (M18)

### Export

An export **is a schema-v1 preset document** plus one top-level member:

```json
"export": {"format": "ciayn-preset-export", "format_version": 1,
           "exported_at": "2026-12-05T12:00:00Z",
           "exported_by": {"app": "ciayn-audio", "version": "1.0.0"},
           "origin": "custom" | "factory", "factory": "demo"}
```

It passes the M17 parser unchanged (unknown members are kept), so an M17
installation can use it when copied as `<id>.json`. A custom export keeps
the id, revision, dates, source and unknown members; a factory export is a
fresh document named "Neutral (factory)" / "Demo (factory)" with a new id.
No paths, user or host names are written. The output file is created
atomically (0600, `O_NOFOLLOW` parent, `RENAME_NOREPLACE`); an existing
file is replaced only with `--force` or the dialog's confirmation.

### Import

Inputs (an export, or a raw `<id>.json` from another installation) are read
with `O_NOFOLLOW|O_NONBLOCK`, must be regular files ≤ 128 KiB, and go
through the same validation as a locally created preset. The **preview**
(read-only) reports `ready`, `needs_migration`, `already_present`,
`conflict`, `incompatible` (refused) or `corrupted` (refused), the origin,
the exporting version, warnings and a parameter summary. Nothing is ever
overwritten:

| Situation | Result |
|---|---|
| id unused, name free | created with the **same id** |
| same id, identical content | `already_present`: nothing written |
| same id, different content | created with a **new id** |
| name taken (case-insensitive) | `rename` (default: "Name (imported)", "Name (imported 2)", …), `skip`, or an explicit `--name` |

The commit re-plans under the exclusive lock and refuses with `conflict` if
the library changed since the preview (a fingerprint over every preset
file's id, revision and SHA-256, plus the startup selection). The stored
file has revision 1 and an `imported {at, by_version, original_id,
original_name, export}` member.

### Backup format

One JSON file, `*.ciayn-backup`, uncompressed (no dependency, no
decompression bomb, entries addressed by validated id, never by path):

```json
{"format": "ciayn-preset-backup", "format_version": 1, "created_at": "…",
 "created_by": {"app": "ciayn-audio", "version": "1.0.0"}, "preset_schema_version": 1,
 "startup": {"selection": "custom:<id>", "explicit": true},
 "entries": [{"file": "<id>.json", "id": "<id>", "name": "Late night", "status": "ok",
              "schema_version": 1, "revision": 3, "bytes": 2871, "sha256": "<hex>",
              "content": "<base64 of the exact bytes>"}],
 "excluded": [{"file": "<id>.json", "reason": "is a symbolic link"}],
 "manifest_sha256": "<hex>"}
```

- **Every safe, validly named preset file is included byte-exact**, with
  its status: `ok`, `upgraded`, `incompatible` or `invalid` (unknown name,
  schema and revision are null).
- Files failing the safety checks (symlink, hard link, foreign owner,
  > 64 KiB, not regular) are **never read** and listed in `excluded`.
- Never included: `.lock`, temporary and `.restore-*` files, the journal,
  `snapshots/`, factory presets, GUI settings.
- Limits: ≤ 1000 entries, ≤ 64 KiB each, ≤ 96 MiB in all.
- **Verification** refuses the whole archive on any problem: strict parse,
  format and version (newer → refused), every `file == id + ".json"`
  (`../`, `/`, `startup.json`, non-hex, duplicates → refused), strict
  base64, length, per-entry SHA-256, the re-parsed status, duplicate ids or
  names, and the **manifest digest** (SHA-256 over the sorted file, bytes,
  checksum and status lines, the startup and the excluded list). A startup
  reference to a missing or unusable entry is a warning.
- These are **integrity checks, not authenticity**: someone editing the
  file deliberately can recompute them.

### Restore

The preview (read-only) lists, per entry: `add`, `already_present`,
`replace` (use the backup's), `keep_both` (restored as "X (restored)" with
a new id), `add_readonly` (an invalid or incompatible entry, restored
byte-exact, listed as such and never loadable), `omitted` with a reason, and
in replace mode `remove`. It also lists local unsafe files ("not managed";
never touched), the startup change, and whether a safety snapshot is
needed.

- **Merge** (default) adds the backup's presets. Same id with different
  content follows `--on-conflict keep-local` (default), `keep-both` or
  `use-backup`. `--startup keep` (default) or `backup`, following any id
  remapping; an unusable reference becomes neutral with a warning.
- **Replace** (`--yes` / the dialog's checkbox) makes the library the
  backup, ids kept, and removes local presets that are not in it.
- **Omissions are always listed** (`excluded_at_backup`,
  `conflict_kept_local`, `skipped_by_policy`, `conflict_unrewritable`: an
  unparsed entry's id cannot be rewritten for keep-both).
- **`exact`** is true only for a replace restore of a backup with no
  excluded file, every entry restored with its id and bytes, the startup as
  recorded, and no unsafe local file left. Otherwise the result says
  "restored with omissions" and lists them; nothing claims an exact
  restoration it did not make.
- Before a replace or an overwrite, a **safety snapshot** of the current
  library is written to `presets/snapshots/pre-restore-<UTC>-<hex>.ciayn-backup`
  (0700 directory; the 5 newest are kept) and its path is shown.

**Transaction.** Every instant, each preset-named file is complete and
`startup.json` names an existing file.

| Phase | Lock | Action |
|---|---|---|
| A. snapshot | shared | the safety backup (replace / use-backup) |
| B. stage | shared | each new content to `.restore-<txn>-<id>.new` (fsync) |
| C. begin | **exclusive** | recover any interrupted restore; re-plan; a changed library → abort, nothing changed |
| D. journal | excl. | `.restore-journal`: `prepared`, old / safe / new startup, create / replace / remove lists |
| E. originals | excl. | copy each file to be replaced or removed to `.orig`; journal `applying` |
| F. safe startup | excl. | `startup.json` → neutral if it names a replaced or removed file |
| G. apply | excl. | create (`RENAME_NOREPLACE`), replace (`renameat`), remove (`unlinkat`), fsync |
| H. final startup | excl. | the new startup |
| I. commit | excl. | journal `committed` |
| J. cleanup | excl. | remove staging files and the journal; prune snapshots |

The large writes (A, B) run under the shared lock; the exclusive section is
small renames and fsyncs. An error in C–I rolls back at once. Cancellation
is honoured until C; from C the restore completes or rolls back. **Recovery**
(`recover_pending`) runs under the exclusive lock before every change,
before every `ciayn-presets` command and when the GUI finds a pending
journal: `prepared` / `applying` → roll back (startup to neutral if needed,
created files removed, originals renamed back, the old startup written);
`committed` → cleanup only. Every step is idempotent, so a crash during
recovery is recovered again. Orphaned staging files without a journal are
removed only after 10 minutes.

### Readers during a restore

No code reads preset files or `startup.json` without `LOCK_SH`, and a
restore holds `LOCK_EX` from C to J, so no reader ever sees a restore in
progress:

- `list`, `show`, `startup`, export, backup and previews wait up to 2 s
  (the GUI 300 ms), then return `busy` ("the preset library is being
  changed (a restore may be in progress); try again"). The GUI keeps its list and retries after 500 ms.
- The engine's startup resolution retries in 500 ms rounds for up to 10 s,
  then starts neutral with a "busy" `startup.error`.
- An **interrupted** journal (its writer died) is read through its logical
  view, read-only: `prepared` / `applying` → the pre-restore state (old
  startup, `.orig` copies, created files absent); `committed` → the files.
- The engine's self-check tries the lock once without waiting; busy → no
  verdict that round.

### The engine detects a replaced preset by itself

`LiveController` takes an optional `ActivePresetProbe` (interface in
`ciayn_control`); `ciayn-audio` and `ciayn-control-sim` inject
`presets::StoreProbe` (in `ciayn_presets`; the dependency direction is
unchanged). At most once a second, from `get_status` / `get_parameters`,
on the control thread:

1. `LOCK_SH` without waiting (busy → no verdict); a pending journal → no
   verdict;
2. `fstatat` of `<id>.json`: missing → detach, reason `missing`;
3. unchanged inode, size and times since the last verified read → nothing
   is read;
4. otherwise the file is read and parsed: unreadable, invalid,
   incompatible, or parameters different from what was loaded → detach,
   reason **`replaced`** (identity unsaved, `detached_from {id, name,
   reason}`, modified; the audio, the desired values and tickets are
   untouched). Equal parameters but a new name or revision → the identity
   follows (still custom, not modified).

So `ciayn-presets update`, a restore or a manual edit is detected without
the GUI. A probe on a directory that does not exist yet opens it once it
appears. Without a probe the M17 `fstatat` check is unchanged.

### Validation (M18)

- `ciayn_digest_test`: NIST SHA-256 vectors, random buffers against
  `sha256sum`, base64 round trips and strict decoding.
- `ciayn_transfer_test`: bit-exact round trips, factory exports, every
  conflict rule, refused inputs (truncation, invalid UTF-8, duplicate keys,
  NaN, unknown parameter, schema 2, symlink, FIFO, directory, oversize),
  migration, rate warnings, the fingerprint check, output faults, and no
  local information in the output.
- `ciayn_backup_test`: full, empty and mixed libraries, unsafe files
  excluded, and every tampering / truncation / limit case refused.
- `ciayn_restore_test`: merge policies, replace, invalid preservation,
  omissions, startup handling, and the fault matrix: an error and a crash
  at every phase (per file in B, E and G), recovery, a crash during
  recovery, orphaned staging files, cancellation; readers during a restore
  and an interrupted journal.
- `ciayn_preset_store_test`: readers with a writer holding the lock
  (busy, zero file reads), a retry that outlasts the hold, startup busy.
- `ciayn_load_config_test`: the probe (replaced, renamed, garbage,
  missing, busy, journal, cached stat, a directory created after the
  start, no probe).
- `ciayn_presets_tool_test`: every new command and exit code, `--dry-run`,
  the engine detecting a CLI update without a GUI, and a busy startup (a
  1.5 s hold loads the preset; a 12 s hold starts neutral; nothing is read
  during the hold).
- GUI: `ciayn_gui_preset_manager_test` (a 60 MB library backed up,
  verified and restored with the GUI thread never pausing ≥ 100 ms,
  progress, cancel, busy library, recovery on reload) and
  `ciayn_gui_qml_presets_test` (the transfer dialogs through the real UI).
- **Live** (manual): `tests/gui/live_gui_transfer.py`, the real GUI on the
  real engine with a temporary `ciayn-test-gui-transfer` sink and preset
  directory (since M19 on a private PipeWire + WirePlumber):

```bash
python3 -I tests/gui/live_gui_transfer.py build/bin/ciayn-audio-gui build/bin/ciayn-audio \
    build/bin/ciayn-presets /tmp/ciayn-m18
```

  Export → delete → import → load, backup → replace-restore empty → full
  (exact), a CLI update detected by the engine, the updated preset loaded,
  and a restart that runs it from the first output block; all measured in
  the audio, no gap, the same process until the explicit restart, 0
  xruns, the default output and `~/.config/CiAYN` untouched.

  **Finding (restart bypass):** during the explicit `ciayn-routing
  restart`, while the old engine has stopped and the new one is not yet
  processing, routing sends the stream **unprocessed** to the target sink
  (measured: about 50 ms, stereo and at full level, then the new engine's
  first processed block). This is the existing routing behaviour (M13: when
  CiAYN's sink disappears, WirePlumber falls back to the real sink) and M18
  does not change it. **Fixed by M19:** the stream waits, muted, in the
  gate; the ported test asserts that no unprocessed block occurs anywhere in
  the restart. The live test therefore checks the startup preset
  from the new engine's **first processed block** on: every block from
  there is the startup preset; an engine that started with Neutral would
  never produce one and fails the check.

## Installation and presets (Milestone 19)

`tools/ciayn-install` never reads, writes or removes `~/.config/CiAYN`. That
directory holds the presets, the startup selection and the GUI settings.
Installing, upgrading, rolling back and uninstalling all keep it
byte-identical; `tests/tools/ciayn_install_test.py` checks this after every
step. `ciayn-doctor` only lists the preset directory to report whether it
is readable. See [installation.md](installation.md).

With routing on, the engine still reads the startup selection at every
start (`--preset startup`, the default of `ciayn-routing enable`). This
includes restarts after a crash, a PipeWire restart, or `retry`.

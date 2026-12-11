# CiAYN Audio - Runtime Control API (v1, Milestone 15; M16, M17, M18 and M19 additions)

## Purpose

A running `ciayn-audio` (manual filter or smart filter) can be queried and
its DSP parameters changed **without restarting the process**. The API is
local only: one user, one machine, an AF_UNIX socket. `tools/ciayn-ctl` is
the command-line client; the M16 GUI will use the same protocol.

Guarantees:

- The real-time callback never does IPC, I/O, allocation, locking or
  `prepare()`. Parameter changes reach it through a bounded lock-free
  queue.
- A request is reported `applied` **only** after the audio thread has
  processed at least one block with its values.
- Values are never clamped. Invalid requests change nothing.
- With no control traffic, output is bit-identical to M14.
- No Qt, no new dependencies. The engine libraries (`ciayn_dsp_core`,
  `ciayn_backend`, `ciayn_control`) use only POSIX and the C++ standard
  library.

## Components

| Component | Location | Thread |
|---|---|---|
| Live-update entry points (`apply_live`), ramps (`ParamRamp`), ownership guard (`ControlOwned`, `RtScope`) | `include/ciayn/dsp/live_update.hpp`, `param_ramp.hpp`, `thread_role.hpp`, the five effects | RT (apply) / control (derive) |
| SPSC command queue (256 slots), `applied_seq`, `prepared_through_seq`, quiescent drain and compaction | `include/ciayn/control/spsc_queue.hpp`, `StereoBridge` | both |
| Parameter registry, `ChainConfig`, validation | `include/ciayn/control/parameters.hpp` | control |
| `LiveController`: desired state, tickets, reconfiguration, FIR slots | `include/ciayn/control/live_controller.hpp`, `tickets.hpp` | control |
| `EqDesigner`: FIR design worker | `include/ciayn/control/eq_designer.hpp` | its own thread |
| JSON, `Protocol` | `json.hpp`, `protocol.hpp` | control |
| Secure socket directory, lock, `ControlServer` | `secure_dir.hpp`, `control_server.hpp`, `event_loop.hpp` | control |
| PipeWire integration (`pw_loop_add_io`, timer, shutdown order) | `apps/ciayn_pipewire/control_host.{hpp,cpp}` | main loop |
| Simulator: full stack plus a simulated audio thread, no PipeWire | `apps/control_sim/main.cpp` (`ciayn-control-sim`) | - |
| Client | `tools/ciayn-ctl` (Python standard library) | - |

```
client (ciayn-ctl; later the GUI)
   │  AF_UNIX SOCK_STREAM, newline-delimited JSON, protocol v1
   ▼
PipeWire main loop = THE CONTROL THREAD (single-threaded)
  ControlServer → Protocol → LiveController (owns all configuration)
  StereoBridge::service() ── EqDesigner worker (private buffers only)
        │ SpscQueue<ControlCommand,256>                      ▲ applied_seq (RT-written atomic)
        ▼                                                    │ meters (atomic)
RT data thread: StereoBridge::process → drain ≤ 64 commands → EffectChain::apply_live → process
```

The control timer runs every 50 ms, and every 5 ms while tickets are open,
a reconfiguration is in progress or a response is waiting.

## Starting with control

```
ciayn-audio [--smart] [--preset P] [--control-socket PATH|none]
```

- **Default path:** `$XDG_RUNTIME_DIR/ciayn-audio/control.sock`. The
  `ciayn-audio` directory (0700) is the only directory M15 ever creates.
  If the default path cannot be used (no `XDG_RUNTIME_DIR`, a failed
  check), control is disabled with a log line and the engine runs.
- **Manual path:** an absolute path whose parent directory already exists.
  Any failure exits **2** (or **3** if another process holds the socket)
  before any PipeWire node is created.
- `--control-socket none` disables control.

### Path security

The path is walked from `/` one component at a time with
`openat(O_PATH|O_DIRECTORY|O_NOFOLLOW)`, so a symlink anywhere fails.

- **Ancestors** must be owned by root or the user, and not group- or
  other-writable, unless sticky (`/tmp`) with the next component owned by
  the user.
- **The socket directory** must be the user's, mode 0700 or stricter.
  `/tmp`, `/var/tmp` and shared directories are rejected.
- **The name** is one component, at most 64 bytes.

Everything afterwards is relative to the validated directory fd:

- `bind()` goes through `/proc/self/fd/<dirfd>/<name>` under
  `umask(0177)`, and the socket is then checked as `S_ISSOCK`, owned by the
  user, mode 0600.
- Removal uses `unlinkat`.

Peers are accepted only if `SO_PEERCRED` uid equals the engine's euid.

### Lock and stale sockets

- `<name>.lock` (0600, `nlink == 1`, the user's) is held with
  `flock(LOCK_EX|LOCK_NB)` and is **never unlinked**, so its inode is
  stable. Two processes can never hold locks on different inodes.
- After locking, the inode is compared with the path's. An existing
  socket at the name can then only be a dead holder's: it is removed if
  it is a socket owned by the user; anything else is refused and left
  untouched.
- SIGKILL releases the flock. The next start replaces the stale socket,
  and a client of a stale socket gets "engine not running" (exit 3).
- **Shutdown order:**
  1. Open tickets are cancelled (`shutting_down`) and the design worker is
     joined.
  2. Waiting responses are flushed.
  3. Clients and the listening socket are closed, and the socket is
     unlinked while still locked.
  4. The lock is released.
  5. `StereoBridge::stop()` and the streams follow.

## Protocol v1

One JSON object per line.

- **Request:** `{"v":1, "id":…, "cmd":"…", …}`. The `id` may be a string,
  a number or null, and is echoed back.
- **Response:** `{"v":1, "id":…, "ok":true, "result":{…}}` or
  `{"v":1, "id":…, "ok":false, "error":{"code":…, "message":…}}`.
- Unknown members are `bad_request`.

| cmd | Arguments | Result |
|---|---|---|
| `hello` | - | `protocol`, `engine`, `version`, `mode` (`manual` / `smart`), `instance_id`, `capabilities` (`eq_live`, `max_batch`, `response_wait_ms`, `ticket_history`, `commands`, `presets`) |
| `get_status` | - | `state` (`processing` / `not_ready` / `suspended` / `reconfiguring` / `engine_failed` / `stopping`), `mode`, `instance_id`, `preset`, `preset_modified`, `sample_rate`, `observed_rate`, `latency_samples`, `latency_ms`, `max_cycle_frames`, `applied_seq`, `queued_commands`, bridge `counters`, `reconfigure{…}`, `equalizer{…}`, `tickets{open, issued}`, `limiter_gain_reduction_db`, `control_socket` |
| `get_parameters` | - | `preset`, `preset_modified`, and every parameter: id, type, unit, range, machine-readable constraints (below), default, class, ramp, group, current desired value and `pending` |
| `set_parameters` | `changes: [{"param":…, "value":…}]`, `allow_reconfigure` | A ticket object |
| `load_preset` | `preset`, `allow_reconfigure` | A ticket object |
| `get_ticket` | `ticket` | A ticket object |

### Rules for changes

- All-or-nothing validation: the ranges come from each effect's
  `validate_config`, plus the rate-dependent checks at the prepared rate.
- `out_of_range` is reported, never clamped.
- **Reconfigure-class parameters** (or a preset that changes one) need
  `allow_reconfigure: true`; otherwise `requires_reconfigure`.
- **EQ parameters must be sent alone.** `equalizer.bands` and
  `equalizer.kaiser_beta` form one group, `equalizer.design`. Mixing them
  with other parameters is `bad_request` ("equalizer changes must be sent
  alone"). This guarantees that a design failure after acceptance never
  leaves a half-applied request.
- While a reconfiguration is pending or running, `set_parameters` and
  `load_preset` get `reconfigure_in_progress`.

**Error codes:** `bad_request`, `unsupported_version`, `unknown_command`,
`unknown_parameter`, `invalid_value`, `out_of_range`,
`requires_reconfigure`, `busy`, `reconfigure_in_progress`,
`engine_not_ready`, `reconfigure_failed`, `design_failed`,
`shutting_down`, `internal`.

**Limits:**
- at most 8 clients (the 9th gets `busy`);
- request line ≤ 16 KiB;
- per-client output ≤ 64 KiB (a slow reader is dropped);
- 60 s idle timeout;
- JSON depth ≤ 16, ≤ 256 members, UTF-8 validated;
- each client's requests are answered in order.

### Additions in M16 (protocol still v1)

All additive; existing clients are unaffected.

- **`instance_id`** (`hello`, `get_status`): 32 lowercase hex characters,
  128 random bits generated once per engine process (`std::random_device`,
  on the control thread). Version, mode and socket path cannot tell two
  processes apart, and a restarted engine issues ticket ids from 1 again:
  a client that reconnects must only resume tickets of the **same**
  instance. `ciayn-ctl status` prints it.
- **`preset_modified`** (`get_status`, `get_parameters`): true once a
  parameter was changed after the last preset load. `ciayn-ctl status`
  prints "demo (modified)".
- **Machine-readable constraints** in each `get_parameters` entry, so a
  client never has to parse the description text:

  | Member | Meaning | Present for |
  |---|---|---|
  | `step` | values lie on `min + k·step` | every integer (`1`) |
  | `parity` | `"odd"` / `"even"` | `equalizer.tap_count` (`"odd"`) |
  | `max_exclusive_rate_fraction` | value < fraction × the prepared sample rate | `reverb.damping_frequency_hz` (`0.45`) |
  | `max_combined_gain_db` | the summed gain of all bands at any frequency stays ≤ this (checked by the engine) | `equalizer.bands` (`30`) |

  `check_value()` uses these same registry fields (instead of id-specific
  checks); messages and error codes are unchanged. One constraint stays
  engine-only because it involves several parameters and the rate: the
  reverb's 4 MiB delay memory (`room_size`, `pre_delay_ms`); a test shows
  that no single-parameter value reaches it at 44.1, 48 or 96 kHz.
  `protocol_test` probes every parameter at those rates and checks that a
  validator built only from the emitted metadata agrees with the engine
  (600 probes, 0 mismatches); the GUI test repeats this end to end against
  the simulator.
- **`ciayn-preset-info --values JSON`** (and `ciayn-routing preset-info
  --values`): parameter values in the `get_parameters` format applied on
  top of `--preset`, through the same registry validation (exit 2 with the
  reason if invalid). The GUI uses it to compute its derived figures from
  the engine's values in effect. Without `--values` the output is byte for
  byte as before.

The desktop GUI is a client of this API since M16; see
[gui.md](gui.md#gui-v2-live-controls-milestone-16).

### Additions in M17 (protocol still v1)

User presets; all additive. Details in [presets.md](presets.md).

| Command | Arguments | Effect |
|---|---|---|
| `load_config` | `parameters` (all 21), `label?`, `allow_reconfigure?` | Applies a complete configuration as one ticket, all-or-nothing: no change → applied; a reconfigure-class difference → `requires_reconfigure` or one re-prepare with full rollback; otherwise one batch (with an EQ change: the FIR is designed first, then one batch carries `eq_switch` and the live updates). `label`: `{"source":"custom","id","name","revision"}` or `{"source":"unsaved"}`. |
| `adopt_preset` | `label` (custom), `parameters?` | Synchronous identity change, no audio change. With `parameters`: they must equal the engine's values exactly (else `conflict`); used after Save As / Update. Without: a rename of the active preset (same id). |
| `detach_preset` | `preset_id` | Synchronous, no audio change, no ticket: the active custom preset was deleted, so the identity becomes `unsaved` with `detached_from {id, name, reason}`. Idempotent; another id → `conflict`. (`id` is the request id of every command, hence `preset_id`.) |

- **New fields** in `get_status` and `get_parameters`: `preset_source`
  (`factory` | `custom` | `unsaved`), `preset_id`, `preset_revision`,
  `detached_from`, and in `get_status` `startup {requested, loaded,
  error}`. `preset` is the custom name, or `unsaved`.
- **`preset_modified`** now means "differs from the configuration loaded
  or adopted" (an exact comparison), so a change and a change back clear
  it. It is always true when unsaved.
- **Tickets** carry `preset_source` and `preset_id` when they load a
  configuration.
- **`hello.capabilities`**: `load_config`, `adopt_preset`, `detach_preset`
  (true) and `max_line` (16384). Clients disable user-preset loads against
  an engine without them.
- While a staged configuration waits for its EQ design, other mutations get
  `reconfigure_in_progress` (M16 clients already retry).
- The engine checks, at most once a second when serving `get_status` /
  `get_parameters`, that its active custom preset's file still exists. If
  not, it detaches itself (`reason: "missing"`). M18 extends this check
  (below).
- `load_preset neutral|demo` responses are unchanged.

### Additions in M18 (protocol still v1)

No new command or field. The engine's active-preset self-check now also
detects a **replaced** file, without the GUI:

- `LiveController::set_preset_probe(std::unique_ptr<ActivePresetProbe>)`.
  The interface is in `ciayn_control`; `ciayn-audio` and
  `ciayn-control-sim` inject `presets::StoreProbe`, so `ciayn_control`
  still does not depend on `ciayn_presets`. It runs on the control thread
  only, at most once a second, never on the RT path, and not while a
  staged configuration or a reconfiguration is pending.
- The probe takes the preset library's shared lock without waiting (busy,
  or an interrupted restore journal → no verdict this round), reads the
  file only if its inode, size or times changed, and compares the parsed
  parameters exactly with what was loaded.
- Verdicts: deleted → `detach` with `reason: "missing"` (as M17);
  unreadable, invalid, incompatible or different parameters →
  **`reason: "replaced"`** (a new value of the existing
  `detached_from.reason`): identity `unsaved`, `preset_modified` true; the
  audio, the desired values and tickets are untouched and nothing is
  queued. Equal parameters with a new name or revision (a rename or an
  identical save elsewhere) → the identity's name and revision follow, still
  custom and not modified.
- If the engine started before the preset directory existed, the probe
  opens it by path once it appears; until then there is no verdict.
- Startup resolution never reads the library while a restore holds it: it
  retries for up to 10 s, then starts neutral with a "busy"
  `startup.error`. Details in [presets.md](presets.md#readers-during-a-restore).

### Additions in M19 (protocol still v1)

**Readiness and the output latch.** In smart mode (`ciayn-audio --smart`),
the engine's output passes a latch: zeros until readiness R1–R4 hold. See
[system-routing.md](system-routing.md#readiness-and-the-output-latch).
`get_status` gains these fields:

- `readiness`: an object with these members:
  - `latch_engaged`: smart mode;
  - `r1_capture_linked`: the capture is linked from the gate;
  - `r2_output_linked`: the output is linked to a real sink, not the gate;
  - `r3_prepared`: prepared for the graph's rate;
  - `r4_latch_open`: the latch passes audio;
  - `generation`: the preparation generation; each re-prepare starts a new
    one and closes the latch.
- `state` is `not_ready` (an existing value) while the latch is engaged and
  closed, even though cycles are being processed. `processing` therefore
  means processed audio actually reaches the output. `ciayn-routing`
  reports `safety = processing` only with `r4_latch_open`.
- Bridge `counters` gain:
  - `latch_muted`: processed cycles muted by the latch;
  - `nonfinite`: cycles whose output contained NaN or Inf; such output is
    muted and the latch closes.

The manual (non-smart) mode does not engage the latch, so its behaviour is
unchanged. Clients that ignore unknown fields need no change.

### Additions in M20 (protocol still v1)

The startup hold is described in
[system-routing.md](system-routing.md#readiness-and-the-output-latch).

- `readiness.hold_frames`: processed frames held now, i.e. the extra delay
  the startup hold currently adds (0 in normal operation).
- Bridge `counters` gain:
  - `hold_cycles`: confirming cycles whose output was held;
  - `hold_releases`: latch openings that released held output;
  - `hold_drained_frames`: exact-silence frames skipped to drain the delay;
  - `hold_discarded_frames`: held frames dropped, fail-closed;
  - `hold_overflow`: cycles too large for the ring, muted as before.

### Additions in 1.1 (protocol still v1)

- **Booleans.** Parameter metadata may have `"type": "boolean"`. There is
  no `min` or `max`. Values are JSON `true` / `false`; a number or a string
  is `invalid_value`.
- **`off_value`.** A number parameter may publish `off_value`: a value
  outside `[min, max]` that means "off". It is accepted exactly, and is
  exempt from the rate limit. It is used by `surround.lp_cutoff_hz`, where
  0 means off.
- **Effect switches.** `<effect>.enabled` exists for the equalizer, clarity,
  surround, reverb and limiter.
  - An effect that is off is skipped, and its input passes a delay equal
    to the effect's latency, so the chain latency never changes.
  - Switching is a live, click-free 20 ms crossfade. Switching on re-arms
    the effect (no stale state or reverb tail), and warms it up before the
    crossfade.
- **`get_status.stages`.** Reported as
  `{equalizer|clarity|surround|reverb|limiter: {enabled, state}}`, where:
  - `enabled` is the configured value;
  - `state` is the engine's actual state: `on`, `off`, `turning_on` or
    `turning_off`. Since 1.2 a limiter switched off while another effect
    is fading out reads `turning_off` until its own (deferred) fade has
    completed (see dsp-core.md, *The limiter fades out last*).
- **Limiter output gain and pan.** They are applied **before** the peak
  detector, so the ceiling still bounds the output.
- **Surround extensions.** Delay, reverse, wet/dry mix and a low-pass act
  on the side signal only, so `L + R` is never changed.

## Parameters

| Parameter | Unit | Range | Class |
|---|---|---|---|
| `equalizer.bands` | list of `{frequency_hz, gain_db, bandwidth_octaves}` | ≤ 32 bands | live (20 ms crossfade) |
| `equalizer.kaiser_beta` | - | 0 – 20 | live (20 ms crossfade) |
| `equalizer.tap_count` | taps | 15 – 8191, odd | reconfigure |
| `clarity.intensity` | - | 0 – 1 | live, ramp 20 ms |
| `clarity.presence_boost_db` | dB | 0 – 6 | live, ramp 20 ms |
| `clarity.detail_boost_db` | dB | 0 – 4 | live, ramp 20 ms |
| `clarity.masking_sensitivity` | - | 0 – 1 | live |
| `clarity.attack_ms` | ms | 1 – 100 | live |
| `clarity.release_ms` | ms | 20 – 1000 | live |
| `surround.width` | - | 0 – 5 | live, ramp 20 ms |
| `surround.depth` | - | 0 – 1 | live, ramp 50 ms (per-sample all-pass coefficient interpolation) |
| `reverb.room_size` | - | 0.5 – 2 | reconfigure |
| `reverb.decay_time_seconds` | s | 0.2 – 12 | live, ramp 100 ms |
| `reverb.damping_frequency_hz` | Hz | 500 – 20000 (< 0.45·fs) | live, ramp 100 ms |
| `reverb.pre_delay_ms` | ms | 0 – 100 | reconfigure |
| `reverb.wet` | - | 0 – 1 | live, ramp 20 ms |
| `reverb.dry` | - | 0 – 2 | live, ramp 20 ms |
| `reverb.stereo_width` | - | 0 – 2 | live, ramp 20 ms |
| `limiter.ceiling_db` | dBFS | −12 – 0 | live, ramp 50 ms |
| `limiter.lookahead_ms` | ms | 0 – 20 | reconfigure (latency changes) |
| `limiter.release_ms` | ms | 1 – 2000 | live |
| `equalizer.enabled`, `clarity.enabled`, `surround.enabled`, `reverb.enabled`, `limiter.enabled` | boolean | true / false | live (20 ms crossfade; re-arm and warm-up when switched on) |
| `limiter.output_gain_db` | dB | −12 – +12 | live, ramp 20 ms (before the detector) |
| `limiter.output_pan` | - | −1 – +1 (balance) | live, ramp 20 ms |
| `surround.delay_ms` | ms | 0 – 20 (whole samples) | live (20 ms tap crossfade) |
| `surround.reverse` | boolean | true / false | live, ramp 20 ms |
| `surround.mix` | - | 0 – 1 | live, ramp 20 ms |
| `surround.lp_cutoff_hz` | Hz | 0 = off, or 200 – 20000 (< 0.45·fs) | live (cutoff ramp 50 ms, log domain; on/off crossfade 20 ms) |

**How live values are derived and ramped:**
- Derived values (coefficients, thresholds, linear gains) are computed on
  the control thread by the **same helpers** `on_prepare()` uses, so a
  live value equals a freshly prepared one.
- With no ramp active, every effect runs its M14 code path unchanged.
- **Reverb wet 0 → > 0:** the frozen tail is first cleared in chunks of at
  most 16 k floats per cycle, with wet held at 0. Then the wet ramp starts,
  so no stale tail is heard.
- **Clarity** leaving bypass re-arms its detector (bounded); entering
  bypass happens only after the ramp.
- Chain bypass and global bypass are not exposed in v1.

## Ticket lifecycle

Every accepted `set_parameters` / `load_preset` becomes a ticket, and
every ticket reaches exactly **one** terminal state:

```
accepted → pending ─┬─► applied
                    ├─► superseded  (superseded_by, params_superseded, params_applied)
                    ├─► rejected    (reconfigure_failed | design_failed; rolled back)
                    └─► cancelled   (shutting_down | engine_not_ready | engine_failed;
                                     values_remain_configured)
```

| State | Meaning | Extra fields |
|---|---|---|
| `pending` | not resolved yet: waiting for the audio thread, a design, or a suspended graph | - |
| `applied` | **all** its values took effect in processed audio | `values`, `latency_samples` |
| `superseded` | at least one of its values was replaced by a later request before it reached the audio | `superseded_by` (ticket ids), `params_superseded`, `params_applied` (may be empty) |
| `rejected` | a reconfiguration or FIR design failed after acceptance; its changes were rolled back | `error{code, message}` |
| `cancelled` | shutdown, or the engine cannot process | `reason`, `values_remain_configured` |
| `expired` | (`get_ticket` only) the id left the 1024-ticket history; it reached a terminal state long ago | - |

- The response waits on the control thread (non-blocking: the client's
  FIFO is held) until the ticket is terminal or **250 ms** have passed. It
  then returns either the terminal state or `"state":"pending"`.
- `get_ticket` (or `ciayn-ctl --wait`) follows the ticket after that.
- A client disconnect does not stop a ticket.

### Confirmation rule: when `applied` is reported

**Nothing on the control thread advances `applied_seq`; only the audio
thread does.**

1. Each accepted command gets a strictly increasing `seq`. The RT thread
   drains whole batches (≤ 32 commands, ≤ 64 per cycle) only when it is
   ready and the rate matches. It then stores `applied_seq` (release).
2. **Quiescent prepare** (rate change, reconfiguration, compaction):
   - the control thread discards or applies the queued commands; their
     values are already in the desired configuration;
   - it sets `prepared_through_seq` and then `ready` (release);
   - the first RT callback that processes a block raises `applied_seq` to
     it.

   So a ticket covered by a prepare is resolved only after the new chain
   processed a block.
3. **Confirmation steps.** A step is one observed advance of `applied_seq`,
   or one acknowledged prepare.
   - Within a step, **only the last write** (in accept order) to each
     parameter is credited. The EQ group counts as one parameter.
   - A ticket is `applied` if every parameter it wrote was credited to it;
     otherwise it is `superseded`, naming the tickets that were credited.
4. **This is conservative.** If the control tick sees several RT cycles
   merged into one step, a value that played for a few blocks may be
   reported `superseded`. A value that never played is **never** reported
   `applied`.

**Example (suspended graph):** ticket A sets `limiter.ceiling_db = −3`,
ticket B sets it to −6. On resume both drain in one cycle, so B is
`applied`; A is `superseded`, with `superseded_by: [B]`. The value −3
never reached the audio.

### Suspended graph

When nothing plays, WirePlumber suspends the nodes and no cycles run.
Requests answer `pending` and stay pending; `applied_seq` does not move.
The first block after resume resolves them.

If the queue nears full while suspended (no callbacks for 100 ms), the
control thread **compacts** it under the quiescence protocol:

- it applies the queued commands itself, as the sole owner;
- it sets `prepared_through_seq`;
- the tickets still stay pending until the first real block.

If callbacks are running, a full queue is refused with `busy`. That does
not happen in practice: an active graph drains up to 64 commands per
cycle.

### Reconfiguration, failure and rollback

1. **Snapshot.** `C_old` (all five configurations, including every earlier
   live change) is saved first.
2. **Pre-validation.** Rate-dependent checks run before anything is
   committed:
   - FIR validation at the prepared rate;
   - reverb damping < 0.45·fs and the 4 MiB buffer limit;
   - limiter lookahead.

   A failure here is a rejection: nothing changes and nothing is queued.
3. **Prepare.** `ready = false`. Once the callback is out (`in_flight == 0`),
   `prepare(C_new)` runs on the control thread. While the bridge waits for
   quiescence, `service()` reports `waiting_for_quiescence` and does not
   prepare by itself.
4. **Success.** The new latency is published as `SPA_PARAM_ProcessLatency`.
   After the first block, the tickets resolve by the confirmation rule.
5. **Failure.** `C_old` is restored and re-prepared:
   - the ticket is `rejected` / `reconfigure_failed`, with the failing
     stage and its error text;
   - earlier drained tickets resolve on the restored chain;
   - `get_parameters` shows the old values.
6. **The rollback prepare also fails** (resource exhaustion only):
   - the engine enters the existing `prepare_failed` state, with silent
     output;
   - every open ticket becomes `cancelled` / `engine_failed`;
   - the next rate change retries, as in M12.
7. **Rate change with open tickets** works as a prepare. If it fails, the
   tickets become `cancelled` / `engine_not_ready`, with
   `values_remain_configured: true`.

## FIR equalizer: slots and design worker

- **The worker never touches engine memory.** It designs into its own
  vectors, one job at a time. Only the newest request is designed next;
  older queued requests are coalesced.
- **Slots.** `FirEqualizer::prepare()` allocates 3 coefficient slots with
  atomic states:

  ```
  FREE → READY → PUBLISHED → ACTIVE → FADING_OUT → RETIRED → FREE
  ```

  - The control thread writes slot data only in `FREE` / `READY`.
  - The RT thread reads it only in `PUBLISHED`, `ACTIVE` and `FADING_OUT`.
  - The crossings are release/acquire, through the queue (`PUBLISHED`)
    and the `RETIRED` store.
  - At most one slot is published at a time.
  - A command carries the slot index and generation; a mismatch is
    refused and counted (`rejected_switches`).
- **Crossfade.** The switch crossfades the old and new filters over 20 ms,
  so the convolution cost doubles for that time.
- **An EQ request whose design never reaches the audio** is `superseded`
  immediately, with `superseded_by` set to the newer EQ ticket. That
  covers a request that is queued and never designed, a stale result that
  is discarded, and a `READY` slot freed for a newer design.
- **A published design** gets its `seq` at publication and follows the
  confirmation rule.
- **A reconfiguration or rate change** bumps the configuration epoch, so
  in-flight designs become stale. `prepare()` resets the slots. The newest
  open EQ ticket resolves through the prepare; older ones are superseded
  by it.

### Design failures

**Where a failure can come from:**
- Invalid band sets are rejected *before* acceptance by the
  rate-dependent validation.
- What remains:
  - `std::bad_alloc`;
  - an unexpected design error;
  - a result of the wrong length.

**Inside the worker:**
- Every job runs in `try { … } catch (...)`.
- The worker reports `{ok:false, error}` and stays alive for later jobs.

**On the control thread:**
- **Stale failure** (the job was already superseded or the epoch changed):
  ignored. Its ticket is already terminal.
- **Current failure:**
  - the ticket is `rejected` / `design_failed`;
  - the desired EQ group is restored to `eq_effective`, the design
    actually in audio (the `ACTIVE` slot, or the `PUBLISHED` one during a
    switch), so a later prepare does not retry the failed design;
  - no slot is taken and no command is published, so the audio is
    unaffected (tested to be bit-identical to running with no request);
  - there is no automatic retry.
- **The worker thread cannot be created:**
  - `hello` reports `eq_live: false`;
  - the EQ group becomes class `reconfigure`;
  - everything else works normally.

## Configuration ownership and real-time safety

- **The control thread owns configuration:**
  - every `set_config()` / `config()`, `prepare()`, `reset()` and
    `apply_preset()`;
  - `LiveController`'s desired state;
  - the slot states listed for it above.

  It is a single thread (the PipeWire main loop), so this access is
  serialized by construction.
- **The RT thread owns runtime state** (coefficients, ramps, buffers,
  filter state, RT-owned slots). It reaches that state only through
  `process()` and `apply_live()`, and **never reads `config_`**.
- **Hand-over** happens only through the quiescence protocol (prepare,
  compaction) or the queue plus slot states.
- `set_config()` may run while audio is processing: it writes only
  `config_` / `last_error_`, which the RT thread never reads.

**Mechanical guard:**
- Each `config_` is a `ControlOwned<…>` whose accessors assert
  `!rt_context()`. `rt_context()` is a `thread_local` set by `RtScope` in
  `StereoBridge::process` and in the test harnesses.
- `prepare()`, `reset()` and `set_config` assert the same.
- `StereoBridge` asserts quiescence around every chain prepare.
- Any future code path that reaches configuration from the audio thread
  fails in every Debug/test run. In Release builds the guard compiles to
  nothing.

### Audit: members read by the RT paths

`do_process()`, `apply_live()` and the ramp, fade and clear helpers read
only the members below. All are RT-owned after `prepare()`, and none is
`config_`.

| Effect | RT-owned members used by `do_process` / `apply_live` |
|---|---|
| Master Limiter | `ceiling_`, `ceiling_ramp_`, `ceiling_ramp_frames_`, `alpha_`, `lookahead_`, `delay_left_/right_`, `delay_pos_`, `window_peak_`, `window_index_`, `window_head_`, `window_size_`, `frame_`, `gain_`, `metered_gain_` (atomic, read by control) |
| Differential Surround | `width_`, `width_ramp_`, `width_ramp_frames_`, `bypass_`, `allpass_active_`, `coefficients_`, `state_`, `depth_ramp_frames_`, `depth_target_`, `depth_remaining_`, `coef_step_`, `coef_target_` |
| CiAYN Clarity | `bypass_`, `bands_`, `state_`, `energy_`, `control_`, `masking_db_`, `threshold_db_`, `energy_coef_`, `attack_coef_`, `release_coef_`, `presence_max_`, `detail_max_`, `presence_ramp_`, `detail_ramp_`, `boost_ramp_frames_` |
| Stereo Reverb | `bypass_`, `dry_only_`, `wet_`, `dry_`, `width_`, `wet_ramp_`, `dry_ramp_`, `width_ramp_`, `mix_ramp_frames_`, `pre_delay_`, `delay_lengths_`, `line_offsets_`, `gains_`, `scaled_gains_`, `damping_`, `left_taps_`, `right_taps_`, `tap_gains_`, `lines_`, `input_left_/right_`, `line_pos_`, `lowpass_`, `input_pos_`, `clearing_`, `pending_wet_`, `clear_pos_`, `decay_ramp_frames_`, `decay_remaining_`, `gains_from_/to_`, `damping_from_/to_` |
| FIR Equalizer | `slots_` (data in RT-owned states only), `taps_`, `active_`, `fading_`, `fade_pos_`, `fade_frames_`, `left_`, `right_`; publishes `active_pub_`, `rejected_switches_` (atomics) |

`illegal_writes_` and `slot_fills_` (FIR) are control-thread counters.

### Per-cycle bound

At most 64 commands are drained per cycle, then one ramp step per
parameter, at most 16 k floats of reverb clear, and one FIR crossfade.

## Validation

### Unit tests (CTest, no PipeWire)

| Test | What it proves |
|---|---|
| `ciayn_spsc_queue_test` | FIFO order, wrap-around, full queue; 2 threads × 10⁷ items keep order and checksum |
| `ciayn_json_test`, `ciayn_protocol_test` | corpora, limits, UTF-8, every command and error path; 200 k mutated inputs with no crash; every response round-trips |
| `ciayn_parameter_registry_test` | ranges, NaN/Inf, wrong types, all-or-nothing, no clamping |
| `ciayn_live_update_test` | every ramp lands on its target and matches a fresh prepare to 1e-6; click metric ≤ 1.5× steady (measured 0.98–1.01×); FIR within 0.05 dB after the fade; no stale reverb tail; the limiter never exceeds the instantaneous ceiling; RT context: 0 allocations, frees or mutex/condvar calls |
| `ciayn_ticket_lifecycle_test` | every state and transition: suspended, superseded, partial overlap, separate cycles, reconfigure, overwrite, rollback, double failure, rate change, shutdown, compaction, every EQ path and design failure (bit-identical output), worker unavailable; block-level oracle |
| `ciayn_fir_slot_test` | 10 000 EQ requests with a real audio thread (201 applied, 9799 superseded); no write to an RT-owned slot; the final response equals the last request; oracle: an `applied` EQ was the active slot for at least one block |
| `ciayn_secure_dir_test` | symlinks, permissions, foreign files, `/tmp` itself, lock checks; 50 rounds of 4 concurrent starts (exactly one wins); stale recovery; stable lock inode |
| `ciayn_control_server_test` | partial and oversized reads, the 9th client, uid mismatch, idle timeout, slow reader, FIFO |
| `ciayn_control_stress_test` | 10 s with a real audio thread: live sets, EQ, reconfigurations (with injected failures), presets, suspend/compaction, `set_config` from the control thread; every ticket terminal; the final chain equals the desired state; 0 RT allocations, frees or locks |
| `ciayn_ctl_test` | `tools/ciayn-ctl` against `ciayn-control-sim`: every command, error, pending path, `--wait`, concurrent clients |

`tests/unit/rt_guard.hpp` interposes `operator new`/`delete` and
`pthread_mutex_lock` / `pthread_cond_wait` (through
`dlsym(RTLD_NEXT)`), and counts calls made while `rt_context()` is set.

### Live PipeWire validation (`tools/control_validation.py`)

The script uses temporary null sinks and recordings only. It checks the
default output before and after, and needs the numpy venv. Since M19 it
runs against a private PipeWire + WirePlumber through
`tests/live/run_private.py`; smart mode creates CiAYN's lingering gate, so
phase M runs only there (run directly, it is reported as a failed
"NOT RUN" check):

```bash
python3 -I tests/live/run_private.py --engine build/bin/ciayn-audio --presets build/bin/ciayn-presets -- \
    tools/control_validation.py build/bin/ciayn-audio tools/ciayn-ctl <scratch dir>
```

Result on the development machine: **46/46** checks. Graph at 48 kHz; the
dummy driver ran a 2048-frame quantum during the run.

| Check | Measured |
|---|---|
| EQ +6 dB at 440 Hz on a sine | +5.79 dB; crossfade click 1.00× steady |
| EQ 1 kHz +6 dB / 1 oct transfer function | +5.95 dB at 1 kHz, ±0.00 dB at 250 Hz / 4 kHz |
| Limiter ceiling −10 dB | output peak −10.00 dBFS after the 50 ms ramp; no click |
| `surround.width` 0 | L/R correlation −0.008 → +1.0000 |
| Reverb wet 0.3 / 0 | tail in every gap (min RMS 5.1e-3) / gaps exactly silent |
| Request before the first cycle | `pending`, then `applied` on the first cycles |
| Suspended graph | `pending` for 1.5 s; `applied` only after playback resumes |
| Reconfigure `limiter.lookahead_ms` 5 → 10 | latency 751 → 991, new `ProcessLatency` published, output delay +240 samples exactly, PID unchanged; reconfigure 9.5 ms; gap 2528 samples = one silent 2048 cycle plus refill of the new delay |
| Hammer (7 clients, 20 s) | 2751 sets (137/s, 5.9 per cycle), all accepted, 401 applied / 2350 superseded; 0 invalid or silent cycles; 0 new xruns |
| RT thread | syscall set (`/proc/<tid>/syscall` sampling) identical idle vs hammer; voluntary context switches 71 vs 70 per 3 s |
| Robustness | permissions 0700/0600; malformed request; 9th client; second instance exits 3; SIGKILL stale socket → `ciayn-ctl` exit 3 → restart replaces it; SIGTERM removes the socket and keeps the lock inode; world-writable directory and relative path exit 2 with no node |
| Smart mode | default socket in `$XDG_RUNTIME_DIR/ciayn-audio` (private test runtime dir); live set and reconfigure applied while a stream plays |

## Limitations (v1)

- **Hammer throughput** is about 6 accepted requests per graph cycle
  (137/s at a 2048 quantum). The 1000/s figure in the plan is not reached,
  because each client waits for its ticket (up to 250 ms) before its next
  request is read; the per-client FIFO is intentional. Every request is
  still accepted and confirmed honestly.
- **Supersession is conservative** (see the confirmation rule): a value
  heard for a few blocks may be reported `superseded`, never the reverse.
- **Reconfiguration is a short, opt-in silent gap:** the re-prepare time
  rounded up to whole cycles, plus the new processing delay refilling from
  zero state. Long FIR designs (> 4095 taps) lengthen it.
- **Surround depth click metric:** intermediate depths legitimately have
  higher sample-to-sample peaks than either end point. The test therefore
  compares against an envelope of steady states along the interpolation
  path (measured 0.98–1.00×), rather than against the two end points.
- **Reverb decay and damping** interpolation over 100 ms is stable (gains
  < 1) but approximate during the ramp.
- **Shutdown** can wait for one in-progress FIR design (about 1 ms at
  1023 taps).
- **No push notifications:** clients poll `get_ticket` / `get_status`.
- **Not exposed:** stage or global DSP bypass. Same-user access only.
- **The strace syscall audit was substituted** by sampling
  `/proc/<tid>/syscall` and context-switch counters, because strace is not
  installed.
- **ThreadSanitizer / ASan / UBSan builds configure but do not link:**
  `libtsan`, `libasan` and `libubsan` are not installed. The sanitizer
  pass criteria of the stress, slot and fuzz tests are therefore
  **unverified**. The RT guard and the 10 s concurrent stress test pass in
  Debug and Release.
- **Linux-specific:** `/proc/self/fd` binding, `SO_PEERCRED`, `flock`.

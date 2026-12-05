# CiAYN Audio - Native PipeWire Backend (v1)

## Purpose

`ciayn-audio` is the CiAYN processing application for Linux. It is a native
PipeWire `pw_filter` with stereo 32-bit float ports. Every graph cycle runs
through the five-effect `EffectChain` (FIR Equalizer → Clarity Enhancer →
Differential Surround → Stereo Reverb → Master Limiter; see
[dsp-core.md](dsp-core.md), "Processing Chain (v1)").

The mono pass-through prototype (`apps/pipewire_probe/pw_filter_probe.cpp`,
target `ciayn_pw_filter`) is kept unchanged as a historical integration
test.

**Two modes since Milestone 13:**

| Mode | Command | Topology | Routing |
|---|---|---|---|
| Manual / diagnostic (M12, this document) | `ciayn-audio [--preset P]` | one `pw_filter` node, FL/FR in and out | manual `pw-link` |
| System-wide smart filter (M13) | `ciayn-audio --smart [--preset P]`, normally via `tools/ciayn-routing` | `Audio/Sink` capture stream + playback stream, one link group | WirePlumber; see [system-routing.md](system-routing.md) |

Both modes use the same `StereoBridge`, presets, re-preparation timer and
ProcessLatency reporting.

**Runtime control (M15).** Both modes serve the control socket
(`--control-socket PATH|none`; default
`$XDG_RUNTIME_DIR/ciayn-audio/control.sock`). It lives on the main loop via
`pw_loop_add_io` (`apps/ciayn_pipewire/control_host.cpp`).

- The service timer becomes the control tick: 5 ms while requests are
  open, 50 ms otherwise. It runs `LiveController::tick()`, which calls
  `StereoBridge::service()`.
- After a reconfiguration it re-publishes `SPA_PARAM_ProcessLatency`.
- At shutdown, control is stopped (tickets cancelled, design worker
  joined, socket removed) before `StereoBridge::stop()`.

See [runtime-control.md](runtime-control.md).

## Components

| Component | Location | Depends on PipeWire |
|---|---|---|
| `StereoBridge`: buffer bridging, rate handling, quiescence, presets, counters | `include/ciayn/backend/stereo_bridge.hpp`, `src/backend/stereo_bridge.cpp` (library `ciayn_backend`) | **no** |
| `ciayn-audio` executable: filter, ports, RT callback, main loop, latency reporting | `apps/ciayn_pipewire/main.cpp` | yes |
| Unit tests (deterministic, no server) | `tests/unit/stereo_bridge_test.cpp` | no |
| Live validation script | `tools/pipewire_validation.py` | uses the running server |

`ciayn_backend` and its test are built in every configuration, including
DSP-only. `ciayn-audio` is built only with `CIAYN_BUILD_PIPEWIRE=ON`.

```
               main loop thread                          PipeWire data (RT) thread
   ┌──────────────────────────────────────┐        ┌────────────────────────────────┐
   │ 50 ms timer → StereoBridge::service()│        │ on_process(position)            │
   │   observed rate ≠ prepared rate?     │ atomics│   dequeue 4 port buffers        │
   │   → ready=false, wait for in_flight=0│◄──────►│   StereoBridge::process(...)    │
   │   → EffectChain::prepare(rate, 8192) │        │     → EffectChain::process()    │
   │   → publish SPA_PARAM_ProcessLatency │        │   set chunk sizes, queue buffers│
   │ signals (SIGINT/SIGTERM), state log  │        └────────────────────────────────┘
   └──────────────────────────────────────┘
```

## Node and ports

| Property | Value | Reason |
|---|---|---|
| `node.name` | `ciayn-audio` | stable name for `pw-link` |
| `node.description` | `CiAYN Audio Enhancer` | shown by `wpctl` / pavucontrol |
| `media.type` / `media.category` / `media.role` | `Audio` / `Filter` / `DSP` | identifies a processing filter |
| `media.class` | **not set** | so it is not an `Audio/Sink`; WirePlumber neither makes it the default nor routes applications into it |
| `node.autoconnect` | `false` | no automatic links; routing is manual |
| `node.passive` | not set (default) | the node is active while it is linked |
| connect flags | `PW_FILTER_FLAG_RT_PROCESS` | `process` runs on the data thread |

Ports (all `format.dsp = "32 bit float mono audio"`, `PW_FILTER_PORT_FLAG_MAP_BUFFERS`):

| Port | Direction | `audio.channel` |
|---|---|---|
| `input_FL` | in | `FL` |
| `input_FR` | in | `FR` |
| `output_FL` | out | `FL` |
| `output_FR` | out | `FR` |

The filter has no driver of its own. It follows whatever drives the
group it is linked into: the sound card, or PipeWire's Dummy-Driver when
nothing in the group is a device.

## Buffer bridging

Each cycle the callback reads `n = clock.duration` and
`rate = clock.rate` (normally 1/48000).

The callback dequeues buffers itself with `pw_filter_dequeue_buffer()`,
rather than `pw_filter_get_dsp_buffer()`, so it can see each buffer's real
size:

- **Input:** the valid samples are `chunk.offset … chunk.offset + chunk.size`,
  clamped to `maxsize`.
- **Output:** the capacity is `maxsize / 4` floats.

`StereoBridge::process()` then does the following:

1. **Invalid cycle** (n = 0, n > 2^31, `rate.num ≠ 1`, `rate.denom = 0`):
   nothing is written and the output chunk size is set to 0.
2. **Not ready or rate mismatch:** every present output is filled with
   zeros over min(n, capacity). The output is never stale, and the chain
   does not advance.
3. **Otherwise** the chain advances by exactly n frames:
   - A missing input is read as zeros. A short input (fewer valid samples
     than n) is zero-padded.
   - The input is copied into the output buffer, and the chain processes
     the output buffer in place (planar stereo `AudioBlock`, L = FL,
     R = FR).
   - **Missing output, or one smaller than n:** that channel is processed
     into a preallocated scratch buffer (8192 floats per channel) and
     discarded. A too-small output receives zeros within its capacity;
     nothing is written past its capacity, and no partial audio is
     written. The other channel and the chain's state stay correct and in
     step. If both outputs are missing, the chain still advances.
   - **Cycles longer than `max_frames` = 8192** (PipeWire's default
     `clock.quantum-limit`) are processed in consecutive chunks. This is
     bit-identical to one large block. `accepts()` is checked on every
     chunk; a rejected chunk would be zeroed and counted.
   - Non-finite input is replaced by 0 at the chain entry (the
     EffectChain's own guarantee).
4. The output `chunk` is set to `offset = 0`, `size = min(n, capacity)·4`
   and `stride = 4`, and all buffers are queued back.

All four effects with state keep it across callbacks: FIR history,
limiter look-ahead, reverb lines and clarity detectors.

## Sample rate handling and re-preparation

Rule: the chain is **never** prepared inside the real-time callback, and
it **never** processes at a rate other than the one it was prepared for.

- The callback publishes the observed rate (relaxed atomic) and the
  largest cycle seen.
- A 50 ms main-loop timer calls `StereoBridge::service()`. When the
  observed rate differs from the prepared rate (including the very first
  cycle), it does the following:
  1. `ready.store(false, seq_cst)`: callbacks output silence from now on.
  2. If `in_flight.load(seq_cst) != 0`, it returns
     `waiting_for_quiescence` and tries again on the next tick. It never
     spins and never blocks the loop.
  3. `EffectChain::prepare(rate, 8192)`. This allocates, which is allowed
     here because it is outside the callback.
  4. On success: record the prepared rate, `ready.store(true, release)`,
     and publish the latency.
  5. On failure (outside 22.05–192 kHz): log the failing stage and its
     error, keep outputting silence, and do not retry that rate on every
     tick. A later change to a supported rate prepares again.
- Each callback wraps its use of the chain in
  `in_flight.fetch_add(1, seq_cst)` … `in_flight.fetch_sub(1, release)`,
  and checks `ready.load(seq_cst)` in between. While it is not ready it
  only writes zeros.

**Why no callback can touch the chain during `prepare()`:**
- All stop-path operations on `ready`/`in_flight` are sequentially
  consistent, so they lie in one total order.
- **A callback that read `ready == true`** did its increment before that
  read, and the read precedes the store of `false`. The main loop's later
  read of `in_flight` therefore counts it until its `fetch_sub`, a release
  that the main loop's acquire read synchronises with.
- **A callback whose increment comes after the main loop read 0** must
  read `ready` after the store of `false`. It reads `false` and does not
  touch the chain.
- `ready` becomes true again only with a release store after `prepare()`,
  and a callback's seq_cst load of `true` acquires it. That callback
  therefore sees the fully prepared chain and `prepared_rate`.

**Cost:**
- The first ≤ 50 ms after linking is silent (one or two cycles were silent
  in the live runs). So is the time between a rate change and the next
  timer tick.
- After a rate change the chain starts from fresh state.

The chain is prepared only when the first cycle is observed. An unlinked
filter is suspended and has no rate yet, so it reports no latency until
it has been linked once.

**Testing:** rate changes (48 → 44.1 kHz), unsupported rates (16 and
384 kHz), recovery, and quiescence (a callback simulated with
`StereoBridge::CallbackScope`) are covered by deterministic unit tests.
The live graph rate is **not** forced in testing, because that would
change the clock for every application.

**Shutdown:**
- `stop()` latches: processing is disabled, and `service()` never
  enables it again.
- `pw_filter_destroy()` then removes the node from the data loop before
  the bridge is destroyed.
- The shutdown log prints the cycle and buffer counters.

## Latency reporting

After every successful prepare, the main loop publishes
`SPA_PARAM_ProcessLatency` with `rate = EffectChain::latency_samples()` on
the node (`pw_filter_update_params`). PipeWire adds it to the latency the
node's ports report downstream.

| Latency | What it is | Default value |
|---|---|---|
| **DSP algorithmic latency** | FIR group delay (taps − 1)/2 + limiter look-ahead | **751 samples = 15.646 ms at 48 kHz** (511 + 240). Reported as ProcessLatency. |
| **PipeWire graph buffering** | Quantum-sized buffering between nodes. Each *asynchronous* link adds one cycle. | Depends on the graph: 0 or more quanta (see below). |
| **Hardware output latency** | ALSA period/buffer and converter delay of the sink | Reported by the device node, not by CiAYN. |

- The reverb pre-delay (10 ms in the demo preset) only delays the wet
  path. It is part of the effect's sound, not a delay of the signal, and
  is **not** counted.
- Bypassing the FIR or limiter would change the DSP latency, but presets
  never bypass them in v1.

**Live measurement (48 kHz, quantum 2048):**
- ciayn-audio's `ProcessLatency` param reads `rate: 751`.
- The processed path was exactly the input delayed by 2799 samples
  relative to the dry reference path. The error was 0.0 in neutral, on
  both channels.
- 2799 = **751 (DSP) + 2048 (one graph cycle)**. `pw-play` and `pw-record`
  are `node.async` clients, so all their links are `link.async`. The dry
  path has one async hop (play → record) and the processed path two
  (play → ciayn → record). The extra cycle is graph buffering, not DSP.

## Real-time safety

The `process` callback:

- does **no** allocation, locks, logging, I/O, `prepare()` or system
  calls beyond PipeWire's own buffer dequeue/queue;
- uses only lock-free `std::atomic` counters and flags (statically
  asserted as always lock-free);
- uses only `memset`/`memmove` for bridging, with scratch buffers
  allocated at startup;
- never depends on the main loop. When not ready it writes zeros and
  returns.

The main loop does all allocation (`EffectChain::prepare`), printing and
parameter publishing.

**Since M15 the callback also:**
- drains whole batches of runtime-control commands from a lock-free SPSC
  queue: ≤ 64 per cycle, and only when ready at the matching rate;
- calls each effect's `noexcept` `apply_live()`;
- stores `applied_seq` (one atomic release store);
- after a re-prepare, acknowledges `prepared_through_seq` once.

**Quiescent operations.** Reconfiguration and suspended-queue compaction
reuse the existing quiescence protocol: `ready = false`, wait for
`in_flight == 0`, then work on the control thread. While a requested
reconfiguration waits, `service()` returns `waiting_for_quiescence` and
does not prepare on its own.

**Verified, with the test interposers in `tests/unit/rt_guard.hpp`:**
- the audio thread makes 0 allocations, frees or mutex/condvar calls;
- live, the RT thread's syscall set is unchanged under a control-request
  hammer.

## Presets

`ciayn-audio --preset neutral|demo` (default `neutral`); `--help` lists them.

| Preset | FIR EQ | Clarity | Surround | Reverb | Limiter |
|---|---|---|---|---|---|
| `neutral` | flat (pure 511-sample delay) | off (intensity 0) | off (width 1, depth 0) | off (wet 0) | −1 dBFS, 5 ms |
| `demo` | +3 dB @ 80 Hz (1.5 oct), −2 dB @ 3 kHz (1 oct), +2 dB @ 10 kHz (1.5 oct) | intensity 0.6 | width 1.3, depth 0.4 | wet 0.15, decay 1.2 s, pre-delay 10 ms | −1 dBFS, 5 ms |

`demo` is a technical setting that activates every stage. It is not a
tuned or recommended sound.

## Routing (manual and reversible)

v1 never changes the default sink, never installs WirePlumber
configuration, and never links anything automatically.

1. Start the filter. It appears in `pw-link -io` as
   `ciayn-audio:input_FL/FR` and `ciayn-audio:output_FL/FR`:
   ```sh
   ./build/bin/ciayn-audio --preset neutral
   ```
2. Find your playback stream's output ports and the sink's playback ports:
   ```sh
   pw-link -o     # e.g.  Firefox:output_FL  Firefox:output_FR
   pw-link -i     # e.g.  alsa_output.pci-...analog-stereo:playback_FL
   ```
3. Re-route **one** stream through CiAYN. The second command removes the
   existing direct link, which in this example belongs to the stream
   named `APP`. Run `pw-link -l` first to see the current links.
   ```sh
   SINK=alsa_output.pci-0000_00_1f.3.analog-stereo   # your sink's node name
   pw-link -d APP:output_FL $SINK:playback_FL ; pw-link -d APP:output_FR $SINK:playback_FR
   pw-link APP:output_FL ciayn-audio:input_FL ; pw-link APP:output_FR ciayn-audio:input_FR
   pw-link ciayn-audio:output_FL $SINK:playback_FL ; pw-link ciayn-audio:output_FR $SINK:playback_FR
   ```
4. **Undo:**
   - Stop `ciayn-audio` (Ctrl+C). Its links disappear with the node.
   - Re-link the stream directly (`pw-link APP:output_FL $SINK:playback_FL` …),
     or move it to a sink with `pavucontrol`/`wpctl`. WirePlumber may also
     re-link it to the default sink on its own.

Start with a quiet test stream, not your normal applications, until the
validation below passes on your machine.

**Options not taken in v1** (each needs an explicit decision, because it
changes system routing):
- **Virtual sink:** give the node `media.class = Audio/Sink` (or put a
  `libpipewire-module-loopback` in front of it). Applications could then
  select "CiAYN" as an output, and the filter output would be linked to
  the real sink.
- **WirePlumber rule or Lua policy:** to auto-link a chosen stream or the
  default sink through CiAYN.

## Validation

**Unit tests:** `ciayn_stereo_bridge_test`, 33 checks, no server. They
cover:
- both presets, and channel mapping;
- bit-exact equivalence with a direct EffectChain over varying cycle
  sizes;
- missing and short inputs; missing outputs (one or both); undersized
  outputs with a guard region;
- not-ready and rate-mismatch silence; 48 → 44.1 kHz re-preparation;
  rejection of unsupported rates without retry spam;
- deferred quiescence, and the shutdown latch;
- invalid cycles; 20000-frame cycles (chunked); NaN/inf input;
- latency conversion.

**Live test** (`tools/pipewire_validation.py <ciayn-audio> <work dir>`):
- Uses the running server at its normal rate (48 kHz here). The graph
  rate is never forced.
- `pw-play`/`pw-record` are created with `node.autoconnect=false` and
  linked only with `pw-link`. Nothing reaches the speakers; everything
  is cleaned up afterwards.
- Signal: 1 s of silence, 2 s of independent L/R noise (|x| ≤ 0.2), then
  1 s of 0 dBFS noise. The file ends abruptly, so the player's
  disconnection is visible in the recording.
- Three runs: neutral FL, neutral FR, demo FL. Each records the dry
  channel alongside the processed channel.
- Checks:
  - the exact delayed copy, broken down into DSP latency plus graph
    cycles;
  - L/R identity;
  - the peak against the −1 dBFS ceiling;
  - finiteness;
  - after disconnection: exact silence (neutral) or a decaying reverb
    tail (demo);
  - the ProcessLatency param;
  - the cycle counters;
  - `pw-top` errors and xruns;
  - SIGINT shutdown, node removal, and restart.

**Results on this machine** (PipeWire 1.6.12, 48 kHz, quantum 2048 on the
Dummy-Driver; i5-13450HX; Release and Debug builds): 28/28 checks passed
in each build.

| Measurement | Result |
|---|---|
| ProcessLatency | 751 samples (15.646 ms) |
| End-to-end delay vs dry path | 2799 = 751 DSP + 2048 graph (one async hop); neutral error 0.0, both channels |
| Output peak with 0 dBFS input | 0.891251 = ceiling (−1 dBFS), all three runs |
| After the player disconnects | neutral: exact zeros (26,897 frames); demo: tail decays 24–33 dB from 0–100 ms to 400–500 ms |
| Cycles | 122–123 of 124 processed; 1–2 silent before preparation; 0 rate mismatch; 0 invalid |
| xruns / ERR (`pw-top`) | 0 for ciayn-audio and the driver in every sample |
| `pw-top` BUSY per 2048-frame cycle (Release) | ~0.37–0.89 ms of 42.7 ms (B/Q 0.01–0.02) |
| `pw-top` BUSY per 2048-frame cycle (Debug) | ~2.7–7.4 ms (B/Q 0.06–0.17); unoptimised, not representative |

**Offline Release benchmark** (`bridge.process`, −O3): neutral
~164 ns/frame and demo ~268 ns/frame at 48/96/192 kHz, for quanta
256/1024/2048. The bridge adds no measurable cost over a direct
EffectChain run (within ±1.5 %, i.e. noise). At 48 kHz this is about
0.8 % (neutral) and 1.3 % (demo) of one core.

Live BUSY times are higher than the offline figure. The live callback
runs cold, on a hybrid CPU with frequency scaling, and its timing
includes PipeWire's own work.

## Known limitations (v1)

- **Manual routing only.** There is no virtual sink, no WirePlumber
  integration, and no persistent configuration.
- **Live parameter and preset changes** are available since M15 through the
  control socket (`tools/ciayn-ctl`). Parameters that change latency or
  buffer sizes (`equalizer.tap_count`, `reverb.room_size`,
  `reverb.pre_delay_ms`, `limiter.lookahead_ms`) need an opt-in
  reconfiguration: a short silent gap in the same process. See
  [runtime-control.md](runtime-control.md).
- **Rate changes** are handled by silence plus re-preparation from fresh
  state, not seamlessly. Up to about 50 ms of silence (one timer tick)
  follows the first link and every rate change. This path is
  unit-tested, not live-tested.
- **Supported graph rates:** 22.05–192 kHz. Outside that range the
  output is silent and the reason is logged.
- **Cycle sizes:** cycles longer than 8192 frames are chunked. Inputs
  shorter than the cycle are zero-padded. An output smaller than the
  cycle receives zeros, not partial audio.
- **One output missing:** e.g. only `output_FL` linked. This is normal,
  and is counted as `missing output` in the shutdown statistics. The
  missing channel is still processed into scratch.
- **Latency not compensated:** ProcessLatency reports DSP latency only.
  Graph buffering depends on the clients (`node.async`) and the quantum;
  hardware delay is reported by the device.
- **No latency until linked:** an unlinked (suspended) filter has no
  observed rate yet, so it reports no latency.
- **Sanitizer and valgrind runs not done:** the libasan/libubsan runtimes
  are not installed on the development machine, and valgrind is not
  available.
- **Untested platforms:** Clang and MSVC builds.
- **Not validated on real hardware output:** live validation used a
  recording, never the speakers. Hardware latency and the sound card's
  xrun behaviour with CiAYN in the path are therefore not measured.

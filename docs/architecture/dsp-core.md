# CiAYN Audio - DSP Core Architecture

## Purpose

The DSP core provides an audio-processing layer independent
of the operating system, audio backend and graphical interface.

## Audio representation

Audio is represented using planar stereo float32 buffers.

- Left channel: independent float array.
- Right channel: independent float array.
- Frame count: number of samples per channel.
- Sample rate: samples per second.

## AudioBlock

Header: `include/ciayn/dsp/audio_block.hpp`

AudioBlock is a non-owning view of an audio buffer.

It does not allocate memory or manage the lifetime
of the underlying sample arrays. The owner (normally the
backend adapter) keeps both arrays alive while the block is used.

Memory requirements:

- Each channel pointer refers to at least `frame_count`
  contiguous float samples.
- The left and right memory regions must not overlap.
  Processing is in place, so overlapping regions would
  process the same samples twice.

`is_valid()` is `constexpr` and checks:

- both channel pointers are non-null;
- the channel pointers are not identical;
- `frame_count > 0`;
- `sample_rate > 0`.

Partial overlap of the two regions cannot be detected portably
and remains the caller's responsibility.

## AudioProcessor

Header: `include/ciayn/dsp/audio_processor.hpp`

AudioProcessor is the common interface for CiAYN processing modules.

### Lifecycle

1. `prepare(sample_rate, max_frames)` - non-real-time setup.
   - Called from a control thread before audio starts, and again
     whenever the sample rate or maximum block size changes.
   - May allocate memory and compute coefficients.
   - Returns `false` and leaves the processor unprepared if either
     argument is zero or the implementation rejects the configuration.
   - Must never run concurrently with `process()`.
2. `process(const AudioBlock&)` - real-time, in-place processing.
   - `noexcept`.
   - The block's pointers and metadata are read-only; the samples
     they point to are modified in place.

Implementations override:

- `on_prepare(sample_rate, max_frames)` (optional) - setup and resource
  allocation. Arguments are already known to be nonzero.
- `do_process(const AudioBlock&) noexcept` - the DSP algorithm.

The base class stores the prepared configuration and is
non-copyable and non-movable to prevent slicing.

### Validation contract

Validation and processing are separate responsibilities.

The caller (backend adapter) validates each block once, before
processing, with `processor.accepts(block)`. This checks every
precondition of `process()`:

- the processor has been successfully prepared;
- `block.is_valid()` is true;
- `block.sample_rate` equals the prepared sample rate;
- `block.frame_count` does not exceed the prepared `max_frames`.

If a block is not accepted, the adapter must not call `process()`;
it outputs silence instead.

DSP implementations rely on these preconditions and must not
re-validate the block inside `do_process()`. Debug builds assert the
preconditions in `process()`; release builds do not check them.

### Real-time contract

All `process()` / `do_process()` implementations must:

- perform no dynamic memory allocation;
- acquire no blocking mutexes;
- perform no filesystem or network operations;
- perform no other blocking operations;
- be `noexcept`.

The same rules apply to every function called from them, including
`LinearSmoother::next_value()` and the parameter getters/setters
described below.

## Parameters and smoothing

### Thread ownership

Parameters cross exactly one thread boundary: from a control thread
(UI, IPC, automation) to the audio thread.

| Operation | Thread | Real-time safe |
|---|---|---|
| `LinearSmoother::set_target()`, `target_value()` | any | yes (lock-free) |
| `LinearSmoother::next_value()`, `current_value()`, `is_ramping()` | audio thread only | yes |
| `LinearSmoother::prepare()`, `reset()` | control thread, never concurrently with `next_value()` | not required |
| `GainProcessor::set_gain()`, `target_gain()` | any | yes (lock-free) |

The shared state of a smoothed parameter is a single
`std::atomic<float>` target. Everything else (current value, step,
remaining samples) is plain data owned by the audio thread.

### Atomic requirements

- Targets are stored and loaded with `memory_order_relaxed`. This is
  sufficient because the float is the only value published; no other
  memory is read on the strength of it.
- When several targets are stored between two audio samples, only the
  latest is used (last writer wins).
- `std::atomic<float>::is_always_lock_free` is required at compile time
  (`static_assert` in `linear_smoother.hpp`). This is a deliberate
  real-time safety requirement: a lock-based atomic could block the
  audio thread.
- Portability consequence: the DSP core will not compile on a platform
  where 32-bit float atomics are not always lock-free. The intended
  targets (x86-64 and AArch64 with GCC, Clang or MSVC) are expected to
  satisfy this; so far it has been verified only with GCC on x86-64. A
  platform that does not would need a different parameter transport
  (for example a bit-cast `std::atomic<std::uint32_t>`, if that is
  lock-free there), not a silent fallback to locking.
- `is_lock_free()` reports the runtime answer on the running machine; the
  unit tests assert and print it.

### LinearSmoother

Header: `include/ciayn/dsp/linear_smoother.hpp`

- `prepare(sample_rate, ramp_seconds)` sets the ramp length to
  `round(sample_rate * ramp_seconds)` samples (minimum 1, so 0 s means
  "apply on the next sample"). It rejects a zero sample rate, negative or
  non-finite durations, and sample counts that are non-finite or exceed
  `uint32_t` - both checked before the value is converted to an integer.
  On failure the smoother is unprepared with a one-sample ramp. Prepare
  also cancels any ramp, snapping the current value to the target.
- `reset(value)` sets the current value and target to `value` with no
  ramp. Non-finite values are rejected without side effects.
- `set_target(value)` rejects non-finite values; range checking is the
  owner's responsibility (for example, `GainProcessor` rejects negative
  gains).
- `next_value()` advances one sample:
  - A new target starts a linear ramp from the **current** value over the
    full ramp length. A change during a ramp therefore never jumps; it
    simply bends the trajectory toward the new target.
  - Intermediate values are clamped toward the target so rounding never
    overshoots, and the final sample of a ramp is exactly the target.
  - The step is computed as `target / n - current / n`, so even
    full-range float ramps do not overflow.

### GainProcessor

Header: `include/ciayn/dsp/gain_processor.hpp`

A foundational smoothed gain utility. It is not the Master Limiter.

- Linear amplitude gain (1.0 = unity, 0.0 = silence), initial gain 1.0,
  default ramp 20 ms, no upper bound.
- `set_gain()` rejects negative and non-finite values and may be called
  before `prepare()`, from any thread, while audio is running.
- `prepare()` fails cleanly (processor unprepared, no blocks accepted) if
  the ramp duration is invalid for the sample rate. On success, playback
  starts at the current target gain without ramping from stale state.
  `on_prepare()` does not rewrite the target, so a concurrent
  `set_gain()` is never lost.
- `do_process()` applies the same smoothed gain to both channels on every
  sample, relies on the caller's validation, and performs no allocation,
  locking or I/O.

## Channel layout

The DSP interface uses planar stereo data.

This design allows each channel to be processed independently
and maps directly onto PipeWire's per-channel DSP ports.
Interleaved backends (such as a future Windows WASAPI backend)
deinterleave into pre-allocated planar buffers before processing.

## Build configuration

The DSP core is a header-only CMake `INTERFACE` target,
`ciayn_dsp_core`, requiring C++20. It has no third-party dependencies.

The PipeWire prototypes are controlled by `CIAYN_BUILD_PIPEWIRE`
(default `ON` on Linux, `OFF` elsewhere). With it `OFF`, the DSP core
and its tests build without PipeWire:

```sh
cmake -S . -B build-dsp -G Ninja -DCIAYN_BUILD_PIPEWIRE=OFF
cmake --build build-dsp
ctest --test-dir build-dsp --output-on-failure
```

Unit tests (registered through `ciayn_add_unit_test()`):

- `ciayn_dsp_core_test` - AudioBlock and AudioProcessor contracts.
- `ciayn_linear_smoother_test` - smoothing behaviour and validation.
- `ciayn_gain_processor_test` - GainProcessor behaviour and validation.

All tests are deterministic: they count samples rather than sleeping.

Warnings: `-Wall -Wextra -Wpedantic` on GCC/Clang,
`/W4 /permissive-` on MSVC.

## Current scope

Milestone 04 hardened the data representation and processor
interface, and made the DSP core build independently of PipeWire.

Milestone 05 adds the parameter system (`LinearSmoother`) and the
first processing utility (`GainProcessor`).

The five mandatory audio effects are not implemented yet,
and the PipeWire filter prototype does not yet use the DSP core.

## Future extensions

- Parameter units and mapping (dB, frequency, normalized ranges).
- Other smoothing curves where linear is unsuitable (e.g. exponential).
- Processor state reset.
- Multichannel DSP modules.
- PipeWire stereo-port adapter using the validation contract.
- FIR Equalizer.
- Differential Surround.
- Reverberation.
- Clarity enhancement.
- Master Limiter.

## Portability

The DSP core must not directly depend on PipeWire, Qt,
Linux-specific headers or Windows-specific audio APIs.

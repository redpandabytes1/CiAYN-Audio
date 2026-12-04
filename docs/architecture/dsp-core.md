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
cmake -S . -B build-dsp -DCIAYN_BUILD_PIPEWIRE=OFF
cmake --build build-dsp
ctest --test-dir build-dsp --output-on-failure
```

Warnings: `-Wall -Wextra -Wpedantic` on GCC/Clang,
`/W4 /permissive-` on MSVC.

## Current scope

This milestone hardens the data representation and processor
interface, and makes the DSP core build independently of PipeWire.

It does not implement the five mandatory audio effects,
and the PipeWire filter prototype does not yet use the DSP core.

## Future extensions

- Parameter management and smoothing.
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

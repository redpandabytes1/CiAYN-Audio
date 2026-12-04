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

## FIR Equalizer (v1)

Headers: `include/ciayn/dsp/fir_design.hpp`,
`include/ciayn/dsp/fir_equalizer.hpp`.
Sources: `src/dsp/fir_design.cpp`, `src/dsp/fir_equalizer.cpp`.

A stereo, linear-phase FIR equalizer with configurable bands. Coefficient
design is a set of plain functions (`fir_design.hpp`), independent of the
processor, so it can be tested and reused on its own.

### Configuration

| Parameter | Range | Notes |
|---|---|---|
| `tap_count` | odd, 15 .. 8191, default **1023** | 2047, 4095, 8191 are higher-quality options |
| `kaiser_beta` | 0 .. 20, default 6.0 | window shape |
| bands | 0 .. 32 | |
| `frequency_hz` | > 0 and < fs/2 | Nyquist checked in `prepare()` |
| `gain_db` | -24 .. +24 | positive boosts, negative cuts |
| `bandwidth_octaves` | 0.05 .. 6 | full width at half dB gain |
| combined response | within +/-30 dB | overlapping bands add in dB |

Bandwidth in octaves relates to Q (of a bell with the same half-gain
width) approximately as `Q = sqrt(2^BW) / (2^BW - 1)`; 1 octave is
about Q = 1.41.

Errors are reported as `FirEqError` values naming the first problem.
Validation happens in two places: `set_config()` / the constructor check
everything that does not depend on the sample rate; `prepare()` adds the
Nyquist check and the combined-gain check (evaluated at each band centre
and on a 2049-point log grid from 1 Hz to Nyquist).

### Requested response

Each band is a Gaussian bell on a log2-frequency axis, in dB:

    dB(f) = sum_b  G_b * exp( -0.5 * (log2(f / f_b) / sigma_b)^2 )
    sigma_b = BW_b / (2 * sqrt(2 * ln 2))

so a band reaches exactly `G_b` at its centre and `G_b / 2` at
`f_b * 2^(+/-BW_b/2)`. Summing in dB means overlapping bands combine
multiplicatively in amplitude, cuts and boosts are symmetric, and the
response is exactly 0 dB at DC. The desired filter has zero phase; the
realised filter adds only a pure delay.

### Coefficient design: windowed frequency sampling

For N = 2M + 1 taps (Type I linear phase):

1. **Sample the requested magnitude** `H_k = 10^(dB(f_k)/20)` at
   `f_k = k * fs / K`, k = 0 .. K/2, on a dense grid
   `K = next power of two >= 4N`. Sampling 4x denser than the filter
   length keeps time-domain aliasing of the ideal response small.
2. **Zero-phase impulse response** via the real, even inverse DFT:

       h0[m] = (1/K) * [ H_0 + (-1)^m H_{K/2}
                         + 2 * sum_{k=1}^{K/2-1} H_k cos(2 pi k m / K) ],
       m = 0 .. M

   computed in double precision with an exact cosine table indexed by
   `(k m) mod K`. No FFT library is needed.
3. **Kaiser window** `w[m] = I0(beta * sqrt(1 - (m/M)^2)) / I0(beta)`,
   with I0 evaluated by its power series.
4. **Symmetric coefficients** `h[M + m] = h[M - m] = w[m] * h0[m]`. Each
   value is computed once and mirrored, so symmetry is exact, which
   guarantees exactly linear phase.

A request with every gain at 0 dB (or no bands) produces an exact unit
impulse, so the flat equalizer is a bit-exact delay.

**Window choice.** Truncating h0 to N taps convolves the response with the
window's spectrum. A rectangular window gives the narrowest smoothing but
about -13 dB side lobes, which show up as ripple around every band edge.
Blackman has low side lobes but a fixed, wide main lobe. Kaiser makes the
trade adjustable through one parameter: beta = 6 gives side lobes around
-44 dB, with a main lobe of roughly `2 * sqrt(1 + (beta/pi)^2) * fs / N`
(about 200 Hz at 48 kHz and 1023 taps). A smaller beta resolves narrower
bands with more ripple; a larger beta gives less ripple but more smoothing.

### Realised response (measured, not assumed)

The realised response is evaluated from the actual float coefficients:

    A(w) = h[M] + 2 * sum_{m=1}^{M} h[M + m] cos(w m),   w = 2 pi f / fs
    realised_dB(f) = 20 log10 |A(w)|

`measure_response()` (and `FirEqualizer::measure_response()` for the
active filter) compares requested and realised dB at 512 log-spaced
points from 20 Hz to 0.95 Nyquist, and reports every point plus the
largest absolute deviation and where it occurs. The unit tests also pass
sines through `process()` and confirm that the measured gain agrees with
the realised response to within 0.01 dB.

**Finite filters cannot realise arbitrarily narrow bands.** The frequency
resolution is set by the filter duration (N / fs), widened by the
window. Measured results at 48 kHz (from the unit tests):

| Request | Taps | Realised at centre | Max abs. deviation (20 Hz .. 22.8 kHz) |
|---|---|---|---|
| +6 dB @ 1 kHz, 1 oct | 1023 | 5.958 dB | 0.052 dB |
| -9 dB @ 4 kHz, 2 oct | 1023 | -8.999 dB | 0.003 dB |
| +4 dB @ 200 Hz 1.5 oct, -6 dB @ 3 kHz, +5 dB @ 10 kHz | 1023 | - | 0.43 dB (at 76 Hz) |
| +12 dB @ 60 Hz, 0.3 oct (~13 Hz wide) | 1023 | 2.85 dB | 9.14 dB |
| same | 2047 | 4.44 dB | 7.55 dB |
| same | 4095 | 7.00 dB | 4.98 dB |
| same | 8191 | 9.55 dB | 2.43 dB |

The narrow low-frequency band is deliberately included in the tests to
show that the shortfall is reported, not hidden. Because resolution
depends on duration, at a fixed tap count higher sample rates are less
accurate (1 kHz band at 1023 taps: 0.035 dB error at 44.1 kHz, 0.163 dB
at 96 kHz, 0.582 dB at 192 kHz; 192 kHz with 2047 taps matches 96 kHz
with 1023 taps).

### Processing

- `prepare()` validates, designs the coefficients and allocates two
  history buffers of `2N` floats (one per channel). Nothing is allocated
  afterwards. New state is built completely before being committed, so a
  failed `prepare()` (including `std::bad_alloc`) never leaves a
  half-replaced filter, and the processor is then unprepared.
- Each channel uses a doubled circular history: every input sample is
  written at `pos` and `pos + N`, so the newest N samples are always
  contiguous and the inner loop has no wrap-around or modulo.
- Symmetric folding: `y = h[M] x[M] + sum_{k<M} h[k] (x[k] + x[N-1-k])`.
  Four independent accumulators shorten the dependency chain. The order
  of operations is fixed, so output is bit-identical for any block
  partitioning.
- Left and right have independent histories, preserved across blocks.
- `reset()` zeroes both histories (processing must be stopped).
- `process()` performs no allocation, locking, I/O or logging and relies
  on the caller's `accepts()` validation like every `AudioProcessor`.

### Group delay

Linear phase means a constant group delay at every frequency:

    delay = M = (N - 1) / 2 samples

| Taps | Delay (samples) | 44.1 kHz | 48 kHz | 96 kHz |
|---|---|---|---|---|
| 1023 | 511 | 11.6 ms | 10.6 ms | 5.3 ms |
| 2047 | 1023 | 23.2 ms | 21.3 ms | 10.7 ms |
| 4095 | 2047 | 46.4 ms | 42.6 ms | 21.3 ms |
| 8191 | 4095 | 92.9 ms | 85.3 ms | 42.7 ms |

This is added to the backend's own buffering latency. `latency_samples()`
reports it so a backend can report it to the audio server.

### Computational complexity

Per output sample, per channel, for N = 2M + 1 taps with symmetric
folding:

    y = h[M] x[M] + sum_{k=0}^{M-1} h[k] (x[k] + x[N-1-k])

| Operation | Algorithmic minimum | As implemented | N = 1023 (alg. / impl.) |
|---|---|---|---|
| Pre-additions `x[k] + x[N-1-k]` | M | M | 511 / 511 |
| Coefficient multiplications (M folded + 1 centre) | (N+1)/2 | (N+1)/2 | 512 / 512 |
| Additions summing the M+1 products | M | M + 4 | 511 / 515 |
| **Total arithmetic operations** | **(3N-1)/2** | **(3N+7)/2** | **1534 / 1538** |

Of the (N+1)/2 multiplications, M are multiply-accumulate operations
(a pre-added pair times a coefficient, added to an accumulator); the
centre term `h[M] x[M]` is a plain multiplication.

The algorithmic figure is the conventional count: summing M+1 products
needs M additions. The implementation executes 4 more, because it splits
the sum across four accumulators initialised to `0.0F` (to shorten the
dependency chain). Each accumulator's first update adds to zero
(4 additions), and then 3 additions combine the accumulators and 1 adds
the centre term: M + 4 additions in total. A strict IEEE compiler may not
remove the additions to zero (because of signed zero). The difference is
a constant 4 operations per sample; it does not change the O(N) cost or
the measured timings below.

A direct (unfolded) FIR needs N multiplications and N-1 additions
(2N-1 = 2045 operations for N = 1023). Folding halves the
multiplications and saves 25.0% of total operations (24.8% as
implemented), but the additions remain. Each sample also reads N history
values and (N+1)/2 coefficients, and writes 2 history values.

| Taps | Algorithmic ops | Implemented ops | Direct form 2N-1 |
|---|---|---|---|
| 1023 | 1534 | 1538 | 2045 |
| 2047 | 3070 | 3074 | 4093 |
| 4095 | 6142 | 6146 | 8189 |
| 8191 | 12286 | 12290 | 16381 |

(per channel per output sample)

Stereo at 48 kHz is 96,000 channel-samples per second. With 1023 taps
that is about 49.2 M multiplications and 147.3 M (algorithmic) or
147.6 M (implemented) total operations per second.

Measured on the development machine (Intel Core i5-13450HX, GCC 16,
`-O3 -DNDEBUG`, generic x86-64 target, 256-frame blocks, stereo, 48 kHz,
3 bands):

| Taps | prepare() | process() per stereo frame | Share of one core |
|---|---|---|---|
| 1023 | 1.7 ms | 183 ns | 0.9 % |
| 2047 | 2.9 ms | 300 ns | 1.4 % |
| 4095 | 10.8 ms | 566 ns | 2.7 % |
| 8191 | 42.4 ms | 1209 ns | 5.8 % |

These are single-machine measurements, not guarantees; they will vary
with CPU, compiler and build flags. Cost grows linearly with N.

Coefficient design costs about `(M + 1) * (K/2 - 1)`, roughly N^2,
multiply-adds (about 1 M at 1023 taps, about 67 M at 8191), plus K/2+1
response evaluations, K cosines and M+1 Bessel series. It runs only in
`prepare()`.

### Threading and live updates (v1 limitations)

- `set_config()`, `prepare()` and `reset()` must only run while
  processing is stopped. `set_config()` stores a validated configuration
  that takes effect at the next successful `prepare()`; until then
  `process()` keeps the active coefficients. There is no live coefficient
  replacement.
- `LinearSmoother` is not used: band gains are design-time parameters in
  v1, and smoothing them requires changing the whole coefficient set, not
  a single scalar.

Remaining work for real-time band updates:

1. Design new coefficients off the audio thread (a worker thread), since
   design allocates and can take up to ~40 ms at 8191 taps.
2. Hand the finished coefficient set to the audio thread without locks
   or deallocation on that thread (for example a pre-allocated
   double-buffer with an atomic index and deferred reclamation on the
   control thread).
3. Crossfade between the old and new filters over a short ramp (run both
   for the crossfade length, mixed with a `LinearSmoother`), because
   switching coefficients abruptly causes clicks.
4. Handle a tap-count change, which also changes latency, separately
   (probably only while stopped).
5. Partitioned (uniform or non-uniform) FFT convolution, to cut the
   per-sample cost of long filters and make 4095/8191 taps cheaper.

## Build configuration

The DSP core is the CMake static library `ciayn_dsp_core` (headers in
`include/`, sources in `src/dsp/`), requiring C++20. It has no
third-party dependencies. The project's warning flags apply to its
sources.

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
- `ciayn_fir_design_test` - EQ validation, coefficient design,
  symmetry, requested vs realised response.
- `ciayn_fir_equalizer_test` - FirEqualizer processing, measured
  frequency response, channel isolation, block independence, reset,
  stability.

All tests are deterministic: they count samples rather than sleeping,
and compare numbers with explicit tolerances. Performance is measured
separately, not asserted in tests.

Warnings: `-Wall -Wextra -Wpedantic` on GCC/Clang,
`/W4 /permissive-` on MSVC.

## Current scope

Milestone 04 hardened the data representation and processor
interface, and made the DSP core build independently of PipeWire.

Milestone 05 added the parameter system (`LinearSmoother`) and the
first processing utility (`GainProcessor`).

Milestone 06 adds the FIR Equalizer v1 (the first of the five mandatory
effects), with configuration changes only while processing is stopped.

The remaining four mandatory effects are not implemented yet,
and the PipeWire filter prototype does not yet use the DSP core.

## Future extensions

- Parameter units and mapping (dB, frequency, normalized ranges).
- Other smoothing curves where linear is unsuitable (e.g. exponential).
- Common processor state reset in the `AudioProcessor` interface.
- Multichannel DSP modules.
- PipeWire stereo-port adapter using the validation contract.
- FIR Equalizer: real-time band updates with crossfading, and
  partitioned FFT convolution (see "Threading and live updates").
- Differential Surround.
- Reverberation.
- Clarity enhancement.
- Master Limiter.

## Portability

The DSP core must not directly depend on PipeWire, Qt,
Linux-specific headers or Windows-specific audio APIs.

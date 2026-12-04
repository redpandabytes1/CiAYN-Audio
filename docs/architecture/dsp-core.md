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

## Master Limiter (v1)

Header: `include/ciayn/dsp/master_limiter.hpp`.
Source: `src/dsp/master_limiter.cpp`.

A stereo-linked lookahead **sample-peak** limiter, implemented as an
`AudioProcessor`. It is the final safety stage; it is not a loudness
maximiser and does not claim true-peak compliance.

### Configuration

| Parameter | Default | Valid range |
|---|---|---|
| `ceiling_db` (sample peak, dBFS) | -1.0 | -12 .. 0 |
| `lookahead_ms` | 5.0 | 0 .. 20 |
| `release_ms` (time constant tau) | 100.0 | 1 .. 2000 |

All values must be finite. `set_config()` (and the constructor) validate
and store a configuration; it is applied only by the next successful
`prepare()`, never while processing. `prepare()` also rejects sample rates
above 768 kHz (bounding lookahead memory) and derives:

    c     = 10^(ceiling_db / 20)                      linear ceiling
    L     = round(lookahead_ms * fs / 1000)           lookahead frames
    alpha = exp(-1 / (tau * fs)),  tau = release_ms / 1000

### Per-frame algorithm

Gain g starts at 1. For every stereo frame n:

1. **Sanitise.** `l = finite(left[n]) ? left[n] : 0`, likewise `r`.
2. **Linked peak.** `p[n] = max(|l|, |r|)`.
3. **Window maximum.** `P = max p[k]` over the inclusive window
   `[n - L, n]`, maintained by a monotonic deque of (peak, frame index):
   expire the front entry if its index is below `n - L`, pop back entries
   whose peak is `<= p[n]`, push `(p[n], n)`; the front is `P`.
4. **Required gain.** `req = (P > c) ? c / P : 1`, i.e.
   `min(1, c / P)`. A zero (or any `<= c`) window peak never divides,
   because `c > 0`.
5. **Envelope.**
   - If `req < g`: `g = req` (immediate attack).
   - Otherwise: `candidate = 1 - (1 - g) * alpha`, `g = min(candidate, req)`
     (exponential release toward 1, always capped at the required gain).
6. **Output.** Write `l, r` into the delay line and read the frame from
   L frames earlier (when `L = 0`, use `l, r` directly). Output
   `float(double(x_delayed) * g)` on both channels: the same linked gain.

### Guarantee and tolerance

The frame being output, `n - L`, is always inside the window `[n - L, n]`,
so `P >= |x[n - L]|`. The envelope never exceeds `req` (attack sets it
equal; release is capped by `min`), so whenever `|x[n - L]| > c`:

    |y[n]| = |x[n - L]| * g <= |x[n - L]| * c / P <= c

For finite input the output sample peak is therefore at most the
ceiling, up to rounding of the final multiply (computed in double, rounded
once to float). The documented tolerance is

    |y| <= c * (1 + 1e-6)        (about 8.7e-6 dB)

There is no hidden output clipper; the unit tests assert this bound over
486 combinations of sample rate, lookahead, ceiling, release and test
signal. In those tests, and in 8.2 M additional loud-noise samples
measured during development, no output sample exceeded `c` at all.

### Lookahead, attack and group delay

- The audio is delayed by L frames; `latency_samples()` reports L.
- A peak entering the window at input frame k lowers `req`, and therefore
  `g`, at frame k: L frames **before** that peak reaches the output at
  frame k + L. The attenuation itself is instantaneous; lookahead makes it
  happen early, so the audio leading up to the peak is already attenuated
  when the peak arrives.
- There is no attack ramp. A ramp that only starts when a peak is
  detected would reach the required gain too late; any ramp must be
  complete by the time the peak is output, i.e. derived from the window
  (see Limitations), to keep the guarantee.
- The gain stays at or below the peak's requirement for the L + 1 frames
  the peak spends in the window, ending with its own output frame.

| Lookahead | 44.1 kHz | 48 kHz | 96 kHz |
|---|---|---|---|
| 0 ms | 0 | 0 | 0 |
| 5 ms (default) | 221 frames | 240 frames | 480 frames |
| 20 ms | 882 frames | 960 frames | 1920 frames |

(`llround` rounds 220.5 up to 221.) This latency adds to the FIR
equalizer's when both are in the chain.

### Release behaviour

While the required gain stays at 1 after a peak, the gain deficit
`d = 1 - g` obeys `d[n] = alpha * d[n - 1]`, so

    d(t) = d0 * exp(-t / tau),   alpha = exp(-1 / (tau * fs))

`release_ms` is the time constant tau: 63.2 % of the gain reduction is
recovered after tau, 90 % after 2.30 tau, 99 % after 4.61 tau (for example,
tau = 100 ms at 48 kHz gives alpha = exp(-1/4800) = 0.99979169). If later
material needs a lower gain than the recovering envelope, the `min` cap
holds the gain at exactly that required gain, so release never raises it
above a safe value; a new peak below the current gain attenuates
immediately.

### Stereo linking

Detection uses the larger absolute value of the two channels, and one gain
is applied to both. A peak in either channel attenuates both by the same
factor, preserving the stereo image (no left/right image shift).

### Sample peak versus true peak

The limiter guarantees **sample** peaks. The reconstructed analogue
waveform (after a D/A converter) or a resampled signal can have
inter-sample peaks above the highest sample: commonly up to about 3 dB
for loud, bright program material near the ceiling, and more for
pathological signals. v1 does not estimate or limit
true peaks and makes no true-peak (e.g. ITU-R BS.1770 dBTP) claim. A
ceiling of -1 dBFS leaves some headroom, but it is not a guarantee.

### Non-finite input

NaN and +/-infinity samples are replaced by 0 before detection and before
entering the delay line, so they are output as silence, never propagate,
and do not trigger gain reduction. Each channel is sanitised separately.
The other channel of the same frame is processed normally.

### Edge cases

- **Zero lookahead (L = 0):** the window is the current frame only and
  there is no delay line. The limiter reduces gain on the same frame as the
  peak: immediate sample-peak limiting with no added delay.
- **First L output frames:** they come from the delay line, which is
  initialised to silence, so they are silence. The gain may already be
  reacting to peaks in the first L input frames.
- **Release after a peak:** the gain is held for the L + 1 frames the peak
  is in the window, then recovers exponentially as above.
- **Block boundaries:** delay line, deque, gain and frame counter persist
  across blocks; any block partitioning gives bit-identical output.
- **reset():** zeroes the delay line, empties the deque (equivalent to a
  window of silence), sets the gain to 1 and the frame counter to 0.
  It does not allocate. Output after `reset()` is bit-identical to a
  freshly prepared limiter. Processing must be stopped.
- **Failed prepare():** invalid configuration or sample rate leaves the
  limiter unprepared, with the reason in `last_error()`. New storage is
  built completely before being committed.

### Threading and metering

- `set_config()`, `prepare()` and `reset()`: control thread, processing
  stopped.
- `gain()`: returns audio-thread-owned state; call it only from the audio
  thread or while processing is stopped.
- `metered_gain()`: safe from any thread. At the end of every
  `process()` call the audio thread publishes the final gain of the block
  into a `std::atomic<float>` (relaxed store; lock-free required by
  `static_assert`, reported at runtime by the unit tests). The UI must use
  only this value; it shows the end-of-block gain, not the block minimum.

### Computational cost

Per stereo frame:

| Stage | Work |
|---|---|
| Sanitise | 2 `isfinite` tests |
| Linked peak | 2 absolute values, 1 max |
| Window maximum | 1 expiry test (at most 1 front pop), k back pops (k >= 0) each with 1 comparison, 1 push |
| Required gain | 1 comparison; 1 division only while P > c |
| Envelope | 1 comparison; release path: 1 multiply, 2 subtractions, 1 min |
| Delay and output | 2 reads, 2 writes, 1 index wrap (skipped when L = 0); 2 double multiplications, 2 float conversions |

**Sliding-maximum cost.** Every frame's peak is pushed once and popped at
most once, so deque operations are **amortised O(1) per frame**. A single
insertion is **O(L) in the worst case**: after a strictly decreasing run
of up to L + 1 peaks, a larger peak pops all of them at once. Over any B
consecutive frames the work is at most B pushes and B + L + 1 pops, so a
block costs O(B + L) in the worst case. Everything else is O(1) per frame
and independent of L. (A van Herk/Gil-Werman filter would give constant
worst-case work per frame; it is not used in v1.)

**Memory.** Allocated once in `prepare()`: 2L floats (delay line) plus
L + 1 peaks (float) and frame indices (uint64) for the deque, about
20L + 12 bytes (19 KB at 48 kHz/20 ms; 307 KB at the 768 kHz/20 ms
maximum). `process()` never allocates, locks, logs or performs I/O.

**Measured** (development machine: Intel Core i5-13450HX, GCC 16,
`-O3 -DNDEBUG`, generic x86-64, 256-frame blocks, 48 kHz stereo, 20 s of
audio per case):

| Lookahead | Loud noise (x4 over ceiling) | Worst-case deque runs |
|---|---|---|
| 0 ms | 15.7 ns/frame (0.08 % of one core) | 7.8 ns/frame |
| 5 ms | 13.8 ns/frame (0.07 %) | 6.4 ns/frame |
| 20 ms | 14.1 ns/frame (0.07 %) | 7.7 ns/frame |

Single-machine measurements, not guarantees. The worst-case-deque signal
is cheaper on average because its long pop runs are rare (amortised
O(1)); the per-insertion worst case still applies to individual frames.

### Limitations (v1)

- Sample-peak only; inter-sample peaks can exceed the ceiling (see above).
- Instantaneous gain steps (at the start of the lookahead window and when
  a louder peak arrives) cause brief broadband modulation. A smoother
  attack that keeps the guarantee is possible, e.g. averaging the
  envelope over the window, since every value in it is at or below the
  peak's requirement; not implemented in v1.
- No live parameter changes; configuration requires stop + prepare().
- `metered_gain()` reports the end-of-block value only.
- Non-finite samples are silenced, not concealed or interpolated.

## Differential Surround (v1)

Header: `include/ciayn/dsp/differential_surround.hpp`.
Source: `src/dsp/differential_surround.cpp`.

An original Mid/Side stereo spatial processor, implemented as an
`AudioProcessor`. It changes the level and the phase structure of the
*existing* stereo difference signal. It never touches the mid (mono)
component.

### Configuration

| Parameter | Default | Range | Meaning |
|---|---|---|---|
| `width` | 1.0 | 0 .. 2 | side gain: 0 = mono, 1 = unchanged, 2 = side doubled |
| `depth` | 0.0 | 0 .. 1 | phase dispersion of the side signal: 0 = none |

Values must be finite. `set_config()` (and the constructor) validate and
store; the configuration is applied only by the next successful
`prepare()`, never while processing. At the defaults the processor is an
**exact bypass**: `process()` returns without touching the buffers.

### Mid/Side mathematics

Per frame, in double precision:

    M  = 0.5 (L + R)          S = 0.5 (L - R)
    S' = width * A(S)          A = 8 all-pass sections (skipped when depth = 0)
    L_out = M + S'            R_out = M - S'

`M` and `S` are exact in double for float inputs. Because the mid is never
processed:

    L_out + R_out = 2M = L + R           (exactly, before rounding)

Each output is rounded once to float, so in practice

    |(L_out + R_out) - (L + R)| <= 2^-24 (|L_out| + |R_out|)

The tests check twice this bound over 15 width/depth combinations.

**Mono compatibility.** A mono input (L = R) has S = 0. From a freshly
prepared or reset state the all-pass network maps 0 to exactly 0, so
L_out = R_out = L bit for bit for every configuration: no side content is
synthesised. After stereo content, the network's decaying tail (the
filtered *past* side signal) continues briefly. In the tests it was
below 1e-6 within 2000 frames and the output was exactly mono from frame
1089 (width 1.5, depth 1).

**What v1 does not do.** It processes existing stereo differences only.
A mono recording stays mono at every setting; v1 does not synthesise
width or decorrelate mono material.

### All-pass section

Each of the 8 sections is a first-order all-pass in transposed direct
form II (one state variable):

    H(z) = (c + z^-1) / (1 + c z^-1)
    y = c x + s,    s <- x - c y

- **Unit magnitude.** For real c, the numerator and denominator have equal
  magnitude on the unit circle, so |H(e^jw)| = 1 at every frequency.
  Tested analytically within 1e-12. The processed side impulse response has
  energy 1 within 1e-6, and the sine gain is 1 within 1e-4.
- **Stability.** The single pole is at z = -c, so the section is stable
  exactly when |c| < 1. Coefficients are computed in double and clamped to
  |c| <= 0.9999, which keeps every pole strictly inside the unit circle
  even when depth is tiny.
- **Coefficient from break frequency** (bilinear transform; the phase is
  -90 degrees at f_b):

      c = (tan(pi f_b / fs) - 1) / (tan(pi f_b / fs) + 1)

  f_b -> 0 gives c -> -1; f_b -> fs/2 gives c -> +1 (identity below
  Nyquist).

### Depth: phase dispersion without dry/wet mixing

The full-depth break frequencies are log-spaced from 150 Hz to 9 kHz,
`f_i = 150 * 60^(i/7)` for i = 0..7, each capped at 0.45 fs. At depth d
each break frequency is interpolated on a log axis between Nyquist and
its full-depth value:

    f_i(d) = (fs/2) * (f_i / (fs/2))^d

- d = 0: the network is bypassed exactly.
- Small d: every break frequency sits near Nyquist, so the network is
  close to identity in the audio band (less than 5 degrees below 4 kHz at
  d = 0.001). Small depths therefore approach bypass continuously.
- Larger d moves the break frequencies down, adding phase lag. The total
  side-path phase lag increases strictly with depth at every frequency
  (measured at 48 kHz):

| Depth | 250 Hz | 1 kHz | 4 kHz |
|---|---|---|---|
| 0.25 | 17 deg | 69 deg | 271 deg |
| 0.5 | 52 deg | 198 deg | 596 deg |
| 0.75 | 141 deg | 434 deg | 866 deg |
| 1.0 | 327 deg | 677 deg | 1040 deg |

The side signal is *replaced* by its all-passed version; it is never
mixed with a dry copy. A dry/wet mix of a signal with a phase-shifted copy
of itself has frequency-dependent cancellation (comb or notch filtering);
replacing the signal keeps the side magnitude response flat.

### Measured effect on stereo signals

All values are from the unit tests (48 kHz, deterministic signals).

| Signal | Setting | L/R zero-lag correlation | Side/mid energy |
|---|---|---|---|
| Correlated + independent noise | width 2, depth 0 | 0.799 -> 0.381 | 0.112 -> 0.448 (x4) |
| Panned white noise (L = x, R = 0.5x) | depth 0 | 1.000 | unchanged |
| same | depth 0.25 / 1.0 | 0.800 / 0.800 | unchanged |
| Panned 1 kHz sine | depth 0.25 / 0.5 / 1.0 | 0.818 / 0.973 / 0.890 | unchanged |
| Independent mid and side noise | depth 1 | 0.835 -> 0.835 | unchanged |

How to read these, honestly:

- **Width** changes the side/mid energy ratio by exactly width^2. This is
  the control that reliably changes measured width.
- **Depth** changes the inter-channel *phase* relationship, frequency by
  frequency. For a single panned source, L and R stay fully coherent at
  every frequency: no linear time-invariant processing can reduce
  per-frequency coherence. What changes is the inter-channel phase.
  - For broadband white noise the zero-lag correlation depends only on the
    cascade's first impulse-response sample h0 = product of c_i. It drops
    to the limit (m - s)/(m + s) (0.8 here) as soon as h0 is near 0, and
    does not keep falling with more depth.
  - For a sine, the correlation depends on the side phase at that
    frequency and is not monotonic in depth: it rises again whenever the
    phase approaches a multiple of 180 degrees.
  - The tests check these values against closed-form theory, within 0.01
    (noise) and 1e-3 (sines).
- When mid and side are already independent, an all-pass on the side
  cannot change their correlation (measured: unchanged).
- Total power is preserved at width 1 for any depth (within 1 % on test
  noise).

No claim is made that every recording sounds wider. The audible result
depends on how much correlated side content the recording has, and
perceptual evaluation is outside these tests.

### Levels

Width > 1 raises the side level and can raise sample peaks above the
input peaks (L_out = M + 2S can exceed both inputs). Phase dispersion can
also change peak values without changing power. The Master Limiter
belongs after this processor. Non-finite input samples are replaced by 0
whenever the processor is not bypassed, so they cannot poison the
all-pass state. Outputs are saturated at +/-FLT_MAX before narrowing to
float, so the output is always finite (this only matters for inputs near
FLT_MAX). In exact bypass the buffers are left untouched.

### Real-time safety

- No heap storage: the 8 coefficients and 8 states live in `std::array`.
- `process()` performs no allocation, locking, I/O, logging or
  exceptions, and relies on the caller's `accepts()` validation.
- **Denormals.** An all-pass state below 1e-30 (about -600 dB) is set to 0.
  This is decided per sample, so output stays bit-identical for any block
  partitioning, and it can only remove signal, never create it. After
  stereo content followed by silence, the output reached exact zero at
  frame 3444 with no subnormal outputs.
- State persists across blocks. `reset()` zeroes the 8 states; afterwards
  the output is bit-identical to a freshly prepared processor.
  `latency_samples()` is 0: there is no fixed delay, only
  frequency-dependent phase (and group) delay on the side signal.

### Computational cost

Per stereo frame, with K = 8 sections:

| Stage | Work |
|---|---|
| Sanitise | 2 `isfinite` tests |
| Encode | 1 addition, 1 subtraction, 2 multiplications |
| All-pass (only if depth > 0) | per section: 2 multiplications, 1 addition, 1 subtraction, 1 absolute value and comparison |
| Width | 1 multiplication |
| Decode | 1 addition, 1 subtraction, 2 clamps, 2 conversions |

That is 4K + 7 = 39 arithmetic operations plus K comparisons with the
all-pass active, 7 without it, and none in bypass. The cost is O(1) per
frame and independent of block size, with no memory traffic beyond the
samples and 16 doubles.

Measured (Intel Core i5-13450HX, GCC 16, `-O3 -DNDEBUG`, 256-frame
blocks, 48 kHz, net of test-signal generation):

| Setting | Time per stereo frame | Share of one core |
|---|---|---|
| Defaults (bypass) | ~0.6 ns | ~0.003 % |
| Width only | ~3.2 ns | ~0.015 % |
| Depth 0.5 or 1 (all-pass active) | ~11.5 ns | ~0.06 % |

These are single-machine measurements, not guarantees.

### Limitations and future work (v1)

- No live parameter changes: stop, `set_config()`, then `prepare()`.
  Live width could use `LinearSmoother`; live depth needs coefficient
  crossfading, because switching all-pass coefficients abruptly clicks.
- Depth is one global control. Frequency-dependent width (for example,
  keeping bass narrow) is not implemented.
- Mono sources are not widened. Mono decorrelation would have to be a
  separate, opt-in algorithm with its own mono-compatibility analysis.
- Correlation numbers come from synthetic test signals. There is no
  perceptual or listening evaluation.
- Width > 1 can raise peaks; it relies on a downstream limiter.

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
- `ciayn_master_limiter_test` - MasterLimiter configuration, lookahead,
  linking, release, edge cases, non-finite input, ceiling compliance
  sweep, and a bit-exact comparison with a brute-force reference.
- `ciayn_differential_surround_test` - DifferentialSurround bypass,
  width, mono compatibility and mono-sum preservation, all-pass magnitude
  and stability, depth-dependent phase dispersion, correlation against
  theory, symmetry, block independence, reset, finite output.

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

Milestone 06 added the FIR Equalizer v1 (the first of the five mandatory
effects), with configuration changes only while processing is stopped.

Milestone 07 added the Master Limiter v1 (the second mandatory effect): a
stereo-linked lookahead sample-peak limiter.

Milestone 08 adds Differential Surround v1 (the third mandatory effect):
Mid/Side width control and all-pass phase dispersion of the side signal.

The remaining two mandatory effects are not implemented yet,
and the PipeWire filter prototype does not yet use the DSP core.

## Future extensions

- Parameter units and mapping (dB, frequency, normalized ranges).
- Other smoothing curves where linear is unsuitable (e.g. exponential).
- Common processor state reset in the `AudioProcessor` interface.
- Multichannel DSP modules.
- PipeWire stereo-port adapter using the validation contract.
- FIR Equalizer: real-time band updates with crossfading, and
  partitioned FFT convolution (see "Threading and live updates").
- Differential Surround: live width (smoothed) and depth (crossfaded
  coefficients), frequency-dependent width, opt-in mono decorrelation.
- Reverberation.
- Clarity enhancement.
- Master Limiter: true-peak (oversampled) detection, a guarantee-preserving
  attack ramp, live parameter changes, block-minimum metering.

## Portability

The DSP core must not directly depend on PipeWire, Qt,
Linux-specific headers or Windows-specific audio APIs.

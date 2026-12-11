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

### Threading and live updates

- `set_config()`, `prepare()` and `reset()` belong to the control thread
  (asserted through `ControlOwned`). `set_config()` stores a validated
  configuration that takes effect at the next successful `prepare()`.
- **Since M15, band and β changes are live.**
  1. The runtime-control FIR design worker designs new coefficients off
     the audio thread, into private buffers.
  2. The control thread copies the result into one of 3 pre-allocated
     coefficient slots and publishes it through the command queue (slot
     index + generation).
  3. `apply_live(eq_switch)` starts a 20 ms crossfade between the old and
     new filters on the audio thread, with no allocation or lock.

  The slot state machine and its proof are in
  [runtime-control.md](runtime-control.md).
- A tap-count change alters latency and buffer sizes, so it stays a
  quiescent re-prepare (opt-in `allow_reconfigure`).
- Remaining work: partitioned FFT convolution, to cut the per-sample cost
  of long filters and make 4095/8191 taps cheaper.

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
| `width` | 1.0 | 0 .. 5 | side gain: 0 = mono, 1 = unchanged, 2 = side doubled, 5 = side ×5 (maximum 2 before 1.2) |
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

## Stereo Reverb (v1)

Headers: `include/ciayn/dsp/stereo_reverb.hpp`,
`include/ciayn/dsp/reverb_analysis.hpp`.
Sources: `src/dsp/stereo_reverb.cpp`, `src/dsp/reverb_analysis.cpp`.

An original hybrid stereo algorithmic reverb, implemented as an
`AudioProcessor`. It has a pre-delay, a 12-tap-per-channel early-reflection
(ER) network and an 8-line feedback delay network (FDN) for the late tail.
No third-party or proprietary reverb code is used.

### Configuration

| Field | Range | Default | Error |
|---|---|---|---|
| `room_size` | 0.5 – 2.0 | 1.0 | `room_size_invalid` |
| `decay_time_seconds` (T60) | 0.2 – 12 | 2.0 | `decay_invalid` |
| `damping_frequency_hz` (f_d) | 500 – 20000 | 6000 | `damping_invalid` |
| `pre_delay_ms` | 0 – 100 | 15 | `pre_delay_invalid` |
| `wet` | 0 – 1 | 0.25 | `wet_invalid` |
| `dry` | 0 – 2 | 1.0 | `dry_invalid` (maximum 1 before 1.2; 2.0 = linear gain 2, +6.02 dB) |
| `stereo_width` | 0 – 2 | 1.0 | `width_invalid` |

Every value must be finite and inside its closed range. `set_config()`
validates and stores; the configuration is applied only by the next
successful `prepare()`. There is no live replacement.

`prepare()` additionally checks, in this order:

1. 8 kHz ≤ fs ≤ 192 kHz, else `sample_rate_invalid`.
2. f_d < 0.45 fs, else `damping_above_limit`. The value is rejected, not
   clamped. So the default 6 kHz needs fs > 13.3 kHz (it fails at
   8–12 kHz), and 20 kHz needs fs > 44.44 kHz (it fails at 44.1 kHz).
3. Delay memory ≤ 4 MiB, else `memory_limit_exceeded`. This is defensive:
   the worst valid configuration needs 0.86 MiB.

### Signal flow (per stereo frame, arithmetic in double)

1. **Sanitise.** Non-finite input samples become 0. The rest of the frame
   behaves exactly as if the sample were 0 (tested bit-exactly).
2. **Pre-delay / ER ring.** Write x into a stereo float ring. The
   pre-delayed input is u = x[n − P], with P = round(pre_delay_ms · fs / 1000).
3. **Early reflections.** 12 taps per output channel, read at n − P − D_k:

   | k | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 |
   |---|---|---|---|---|---|---|---|---|---|---|---|---|
   | L τ (ms) | 3.1 | 7.3 | 11.2 | 14.9 | 19.7 | 23.3 | 28.1 | 32.9 | 37.4 | 42.6 | 47.9 | 52.7 |
   | R τ (ms) | 4.3 | 8.1 | 12.6 | 16.4 | 20.8 | 25.0 | 29.6 | 34.2 | 39.1 | 44.0 | 49.4 | 53.9 |

   - D_k = max(1, round(room_size · τ_k · fs / 1000)).
   - Gains: a_k = sign_k · κ · 0.88^k, with
     sign = (+,−,+,+,−,+,−,−,+,−,+,−). κ ≈ 0.344 makes Σ a_k² = 0.5 for each
     output channel.
   - Both channels use the same gains, so ER energy is exactly mirrored.
   - Taps 2, 5, 8 and 11 read the *opposite* input channel (stereo
     distribution); the other 8 read the same side.
   - L and R tap times differ, so mono input gives different early
     patterns in each channel.
4. **FDN** (N = 8): see below.
5. **Wet width and mix.**
   - W = ER + late.
   - M = ½(W_L + W_R), S = ½(W_L − W_R) · stereo_width.
   - y_L = dry · x_L + wet · (M + S), y_R = dry · x_R + wet · (M − S).
   - Each output is saturated to ±FLT_MAX before the float conversion.
6. **Bypass paths.**
   - wet = 0 and dry = 1: exact bypass. The buffers are untouched, so
     non-finite input also passes through untouched.
   - wet = 0 otherwise: y = dry · x (sanitised), and no reverb state is
     advanced.

### Feedback delay network

    s_i[n] = w_i[n − m_i]                          delay-line outputs
    q_i[n] = (1 − a_i) s_i[n] + a_i q_i[n − 1]     one-pole damping
    f      = H · (g_1 q_1, …, g_8 q_8)ᵀ            feedback mix
    w_i[n] = f_i + bL_i u_L[n] + bR_i u_R[n]       line writes
    late_L = Σ cL_i s_i,   late_R = Σ cR_i s_i     stereo decode

In the z-domain, with D = diag(z^−m_i), G = diag(g_i),
Λ = diag((1 − a_i)/(1 − a_i z⁻¹)):

    s(z) = D(z) [ H G Λ(z) s(z) + b_L U_L(z) + b_R U_R(z) ]

**Feedback matrix.** H = H₈/√8, where H₈ is the Sylvester Hadamard matrix,
(H₈)_jk = (−1)^popcount(j AND k):

    + + + + + + + +
    + − + − + − + −
    + + − − + + − −
    + − − + + − − +
    + + + + − − − −
    + − + − − + − +
    + + − − − − + +
    + − − + − + + −

H is symmetric and orthogonal (HᵀH = I), and every entry has magnitude
1/√8, so each line feeds every line equally. It is evaluated as a fast
Walsh–Hadamard transform (24 additions/subtractions). The 1/√8 factor is
folded into g_i.

**Delay lengths.**
- Base values at room_size 1: 29.7, 37.1, 41.1, 43.7, 47.9, 53.3, 59.9,
  67.1 ms.
- m_i = next prime ≥ max(round(room · base_i · fs/1000), m_{i−1} + 1).
- The lengths are distinct, increasing primes, so they are pairwise
  coprime (no common periodicities). This is tested for 12 rate/room
  combinations.
- At 48 kHz and room 1, Σm_i = 18,270 samples.

**Stereo injection and decoding.** Each vector is σ/√8 (unit norm), with
these sign patterns:

| Vector | Signs |
|---|---|
| b_L | (+,+,+,+,+,−,+,−) |
| b_R | (+,+,−,−,+,−,−,+) |
| c_L | (+,+,+,+,+,+,−,−) |
| c_R | (+,−,+,−,+,−,−,+) |

- b_L ⊥ b_R and c_L ⊥ c_R.
- Neither injection vector is a Hadamard column. After one pass through
  H, the left and right inputs therefore excite two *disjoint* sets of
  four lines.

### Stability

The loop operator is T(z) = H G Λ(z) D(z). On the unit circle:

- ‖H‖₂ = 1 (orthogonal);
- |z^−m| = 1;
- for 0 ≤ a < 1, the one-pole gain is at most 1, with the maximum at DC:
  |(1 − a)/(1 − a e^{−jω})| ≤ (1 − a)/(1 − a) = 1.

Hence ‖T‖_∞ ≤ max_i g_i < 1, and by the small-gain theorem
(I − T)⁻¹ is stable for every valid configuration.

- **Worst case:** room 0.5 and T60 = 12 s give max g_i = 0.99149
  (measured), at least 0.85 % loss per loop pass.
- **Finite precision.** Storing line samples as float adds a relative
  rounding error of at most 2⁻²⁴ ≈ 6·10⁻⁸, far below that margin.
  Saturation and the denormal flush only reduce magnitudes.
- **Measured.** At the worst-case configuration, 60 s of full-scale noise
  stays bounded (peak 8.4; energy in 40–60 s equals 20–40 s within
  0.003 dB). After the input stops, the energy falls every second for 20 s.

### RT60 and feedback gains

    g_i = 10^(−3 m_i / (fs · T60))

- This is g_i = γ^{m_i}, with per-sample factor γ = 10^(−3/(fs·T60)).
  Substituting z → z/γ maps the gain-scaled FDN onto the lossless one
  (G = I, Λ = I).
- The lossless FDN's poles all lie on |z| = 1 because H is orthogonal.
- So without damping every pole lies on |z| = γ, and every mode decays by
  60 dB in exactly T60 seconds (proportional loss, Jot).
- With damping this holds exactly only at DC, where Λ = 1.
- RT60 does not depend on room_size, because g_i compensates for m_i.

### Damping

`damping_frequency_hz` is defined as the frequency at which the
**designed** decay time is T60/2.

- Each line solves |L_i(e^{jω_d})| = g_i. Squaring gives
  A a² − 2B a + A = 0, with A = 1 − g_i² and B = 1 − g_i² cos ω_d.
- The root in [0, 1) is a_i = A / (B + √(B² − A²)), a form that is
  numerically stable as g → 1.

Designed decay time of line i at frequency f:

    T_i(f) = T60 / (1 + ln|L_i(f)| / ln g_i)

- T_i(0) = T60 and T_i(f_d) = T60/2 for every line (tested to 1e-9).
- Above f_d the decay keeps shortening, down to its value at Nyquist,
  where |L| = (1 − a)/(1 + a).
- Lines with different m_i have slightly different a_i, so away from 0
  and f_d their T_i(f) differ slightly. The tests compare measurements
  with the range over all lines.
- A one-pole filter has a gentle 6 dB/octave slope, so damping also
  shortens the decay somewhat *below* f_d.

### Measuring the decay (`estimate_rt60`)

`estimate_rt60` is a non-real-time analysis utility that allocates; the
audio path never calls it.

1. Energy h²[n] = h_L² + h_R² of the wet-only impulse response,
   optionally band-filtered (the tests use an RBJ constant-0 dB-peak
   band-pass, Q 1.4, about one octave).
2. Schroeder backward integration E[n] = Σ_{k≥n} h²[k], in dB relative
   to E[0].
3. A least-squares line over −5 … −35 dB (T30), extrapolated:
   T60 = −60 / (slope_dB_per_sample · fs). The result reports r².

The impulse response is 2·T60 + 0.5 s long, so integration-truncation
error is negligible. The estimator recovers synthetic exponential decays
to a relative error below 10⁻⁶.

Measured at 48 kHz, room 1:

| Configured | Damping | Broadband T30 | 250 Hz | 1 kHz | 8 kHz |
|---|---|---|---|---|---|
| T60 0.5 s | 20 kHz | 0.390 s | 0.513 s | 0.481 s | — |
| T60 2 s | 20 kHz | 1.698 s | 1.992 s | 1.966 s | 1.587 s |
| T60 5 s | 20 kHz | 4.321 s | 4.983 s | 4.917 s | — |
| T60 2 s | 6 kHz (default) | — | 1.980 s | — | 1.059 s |
| T60 2 s | 2 kHz | — | — | — | 0.502 s |

What the measurements show:

- **Low and mid bands** match the design within 5 % (250 Hz within 3 % of
  T60).
- **8 kHz at the defaults** (1.059 s) lies within 1 % of the upper end of
  the designed band range (0.554 – 1.051 s).
- **Broadband T30 is shorter than the configured T60** (by 13–22 %),
  even with 20 kHz damping. The broadband energy decay mixes all bands,
  and the one-pole filters shorten the upper bands. The configured value
  is the designed decay at low frequencies, **not** the broadband decay
  of the output. The tests only assert broadband T30 within
  0.7–1.0 × T60.
- The decay is not claimed to equal T60 at every frequency.

### Pre-delay, latency and room size

- `latency_samples()` is 0: the dry path is not delayed.
- `pre_delay_samples()` (P) delays only the wet path. The first wet
  sample is at frame P + min(D_0^L, D_0^R), which is 149 frames at 48 kHz
  and room 1 (tested exactly for P = 0, 15 and 100 ms). The late tail
  starts at P + m_0.
- Room size scales both the ER times and the FDN delays (Σm_i ratios
  0.5 : 1 : 2 within 1 %):
  - the first reflection arrives later;
  - mode density Σm_i/fs grows (0.19, 0.38 and 0.76 modes/Hz for room
    0.5, 1 and 2);
  - initial echo density per second gets *lower*;
  - the decay time is unchanged (250 Hz T30 within 1 % across rooms).

### Stereo behaviour (measured, wet-only, deterministic noise)

| Input | Wet L/R correlation | L/R energy |
|---|---|---|
| Mono noise (L = R) | 0.042 | 0.16 dB apart |
| Independent stereo noise | 0.007 | — |
| Mono noise, stereo_width 2 | −0.57 | — |

- **stereo_width 0** makes the wet signal exactly mono (L == R,
  bit-exact).
- **Width 2** amplifies the wet side signal above the mid. That produces
  *negative* correlation for mono input, which can reduce mono
  compatibility of the wet signal.
- **Impulse in L vs impulse in R:** total wet energy differs by 0.07 dB,
  and the same-side balance is 2.63 dB vs 2.54 dB. The responses are not
  bit-mirrored, because L and R use different tap times and injection
  vectors.
- No claim is made about perceived spaciousness or listening quality.

### Levels

The wet level is not normalised against decay time.

- **ER:** energy is fixed at 0.5 per channel.
- **Late tail:** for a unit impulse, the energy is roughly
  fs·T60 / (13.8 · Σm_i). That is about −4 dB at the defaults, about
  +4 dB at T60 = 12 s and about −14 dB at T60 = 0.2 s (approximate, from
  the proportional-loss model).
- **Total:** the default wet-only impulse response energy is 1.96 (L + R)
  for a unit impulse in both channels.

Peak protection remains the responsibility of the Master Limiter, placed
after the reverb.

### Real-time safety

- All delay storage (FDN lines and the stereo pre-delay/ER ring) is
  allocated in `prepare()`, built first and committed on success.
- `process()` performs no allocation, locking, I/O, logging or
  exceptions, and relies on the caller's `accepts()` validation.
- Each block works on local copies of the read/write positions and
  filter states, written back at the end. Output is bit-identical for any
  block partitioning (tested with irregular sizes 1 … 512).
- **Denormals.** Damping states and line writes below 1e-30 are flushed
  to 0, deterministically per sample. A T60 = 0.2 s tail reaches exact
  zero (last nonzero sample at 1.89 s) with no subnormal outputs.
- **Finite output.** Non-finite input is sanitised. Line writes and
  outputs are saturated at ±FLT_MAX, so ±FLT_MAX and 1e30 inputs give
  finite output.
- `reset()` clears all lines, the ring, the damping states and the
  positions; afterwards the output is bit-identical to a freshly prepared
  processor.

### Computational and memory cost

Per stereo frame there are about 170 double-precision operations, whatever
the sample rate or settings (except the bypass paths):

| Stage | Operations |
|---|---|
| Early reflections | 24 multiply-adds |
| Damping | 8 × (2 multiplications, 1 addition, 1 compare) |
| Feedback gains | 8 multiplications |
| Hadamard transform | 24 additions/subtractions |
| Injection | 2 multiplications, 16 multiply-adds by ±1 |
| Decode | 16 multiply-adds by ±1, 2 multiplications |
| Line writes | 8 clamps and flushes |
| Width and mix | about 12 |

Memory traffic per frame is 8 line reads and 8 writes plus 26 ring
accesses.

Delay memory, in bytes:

    4 · ( Σ m_i  +  2 · (P + D_max + 1) )

The worst case (192 kHz, room 2, pre-delay 100 ms) is
4 · (145,882 + 2 · 39,899) = **902,720 bytes (0.86 MiB)**, tested exactly.
Fixed state is under 1 KiB.

Measured (Intel Core i5-13450HX, GCC 16, `-O3 -DNDEBUG`, 256-frame
blocks, net of test-signal generation; the cost is the same for the
default and the worst-case configuration):

| Sample rate | Time per stereo frame | Share of one core |
|---|---|---|
| 48 kHz | ~51 ns | ~0.25 % |
| 96 kHz | ~51 ns | ~0.49 % |
| 192 kHz | ~51 ns | ~0.99 % |
| Exact bypass | ~0 ns | — |

The pre-implementation estimate of 15–35 ns per frame was optimistic. The
loop is scalar double precision with conditional ring wrapping. These are
single-machine measurements, not guarantees.

### Limitations and future work (v1)

- No live parameter changes: stop, `set_config()`, then `prepare()`.
- First-order damping only (6 dB/octave). There is no separate
  low-frequency decay control and no per-band T60 design (for example
  shelving or graphic absorption filters).
- Broadband decay is shorter than the configured T60 (see above).
- The FDN has no delay-length modulation, so long, sparse tails can show
  static modal ringing. The ER pattern is fixed (no diffusion all-passes).
- Supported rates are 8 kHz–192 kHz, and the damping frequency must be
  below 0.45 fs.
- Wet level grows with decay time. There is no automatic gain
  compensation.
- Results come from synthetic signals; there is no perceptual evaluation.

## CiAYN Clarity (v1)

Header: `include/ciayn/dsp/clarity_enhancer.hpp`.
Source: `src/dsp/clarity_enhancer.cpp`.

An independently designed, adaptive spectral clarity enhancer. It is an
`AudioProcessor` that boosts the presence and detail regions by an amount
that depends on how strongly low-mid energy dominates them. No
third-party or proprietary code, coefficients or algorithms are used.

### Architecture

    x_L ─┬─ BP_low ──┐                      (detector only)
         ├─ BP_pres ─┼──► linked band energies E_low, E_pres, E_det
         └─ BP_det ──┘        │
    x_R ─┬─ BP_low ──┘        ▼
         ├─ BP_pres          masking ratios M_p, M_d (dB)
         └─ BP_det            │
                              ▼
                       targets T_p, T_d ──► attack/release ──► c_p, c_d
                                                                │
    y_ch = x_ch + G_p · BP_pres(x_ch) + G_d · BP_det(x_ch)  ◄───┘
           G = intensity · c · (10^(boost_dB/20) − 1)        (same G for L and R)

### Configuration

| Field | Range | Default | Error |
|---|---|---|---|
| `intensity` | 0 – 1 | 0 | `intensity_invalid` |
| `presence_boost_db` | 0 – 6 | 3 | `presence_invalid` |
| `detail_boost_db` | 0 – 4 | 1.5 | `detail_invalid` |
| `masking_sensitivity` | 0 – 1 | 0.5 | `sensitivity_invalid` |
| `attack_ms` | 1 – 100 | 10 | `attack_invalid` |
| `release_ms` | 20 – 1000 | 150 | `release_invalid` |

- Every value must be finite and inside its closed range.
- `set_config()` validates and stores; the next successful `prepare()`
  applies it. There are no live parameter changes.
- `prepare()` requires 22.05 kHz ≤ fs ≤ 384 kHz
  (`sample_rate_invalid` otherwise).
- Intensity 0 (the default), or both boosts at 0 dB, is an **exact
  bypass**: the buffers are untouched and `is_bypassed()` is true.

### Filters and frequency ranges

Each channel has its own histories for three RBJ constant-0-dB-peak
band-pass biquads, in transposed direct form II with double state:

    BP(z) = b0 (1 − z⁻²) / (1 + a1 z⁻¹ + a2 z⁻²)
    α = sin ω₀ / (2Q),  b0 = α/(1+α),  a1 = −2 cos ω₀ /(1+α),  a2 = (1−α)/(1+α)

| Band | Edges | Centre √(f1 f2) | Q = f0/(f2 − f1) | Role |
|---|---|---|---|---|
| Low-mid | 200 – 1500 Hz | 548 Hz | 0.42 | masking detector only |
| Presence | 1.5 – 5 kHz | 2739 Hz | 0.78 | detector and enhancement |
| Detail | 5 kHz – min(12 kHz, 0.45 fs) | 7746 Hz | 1.11 | detector and enhancement |

At 22.05 kHz the detail band narrows to 5–9.92 kHz (centre 7044 Hz,
Q 1.43). Every band centre lies below 0.45 fs at every supported rate.

**Stability.** The poles have radius √((1 − α)/(1 + α)) < 1 for every
0 < ω₀ < π (checked numerically at 22.05–384 kHz).

**Never attenuates.** The analog prototype BP(s) = 1/(1 + jQ(ω − 1/ω))
satisfies Re BP = |BP|² ≥ 0, and the bilinear transform preserves this.
So for any fixed non-negative gains:

    |1 + G_p BP_p + G_d BP_d| ≥ 1 + G_p |BP_p|² + G_d |BP_d|² ≥ 1

- The effect boosts only; no frequency is cut.
- DC and Nyquist pass with gain exactly 1 (BP has zeros there).
- The gain at a band centre is 1 + G, i.e. 20 log10(1 + G) dB.
- Tested at 513 frequencies × 4 gain sets × 3 sample rates (minimum
  |H| = 1.000000000000000). DC and Nyquist-rate inputs settle to their
  input values within 1e-6.

### Masking detector and control equation

Stereo-linked: one detector serves both channels.

1. **Band power:** p_b = ½(u_b,L² + u_b,R²) for each band b.
2. **Smoothed energy:** E_b ← E_b + β(p_b − E_b), with
   β = 1 − exp(−1/(τ_E fs)) and a fixed τ_E = 10 ms. This removes the 2f
   ripple of band-limited power.
3. **Masking ratios**, with ε = 1e-10 (−100 dB) so that silence is well
   defined:

       M_p = 10 log10((E_low + ε)/(E_pres + ε))
       M_d = 10 log10((E_low + ε)/(E_det + ε))

4. **Targets:**

       T_x = clamp((M_x − θ(s)) / Δ, 0, 1),   θ(s) = 6 − 18 s dB,   Δ = 18 dB

   θ is 6, −3 and −12 dB for sensitivity 0, 0.5 and 1.
5. **Attack/release** (§ below) gives the controls c_p and c_d.
6. **Gains:** G_p = intensity · c_p · (10^(presence_boost_db/20) − 1),
   and likewise G_d with detail_boost_db.

**Bounded sensitivity.** The fixed 18 dB span limits the slope to
|dT/dM| ≤ 1/18 per dB, so a 1 dB detector change moves the target by at
most 0.056. The target is clamped, so the gain can never exceed the
configured boost.

**Calibration note (deviation from the approved plan).** The plan used
θ(s) = 12 − 18 s. Measurement showed that the second-order presence
band-pass leaks enough low-mid energy that even a pure 400 Hz masker
gives only M_p ≈ 14 dB. With the planned threshold, full presence
control would have been unreachable at default sensitivity: dull noise
gave c_p = 0.14 and pink noise 0.03. The constant was therefore lowered
by 6 dB; the equation form and span are unchanged.

Measured masking and steady controls (48 kHz, default sensitivity,
deterministic noise):

| Signal | M_p | M_d | c_p | c_d |
|---|---|---|---|---|
| Dull (one-pole low-passed) | 4.3 dB | 10.3 dB | 0.48 | 0.78 |
| Pink (≈ −3 dB/oct) | 3.0 dB | 5.0 dB | 0.35 | 0.46 |
| White | −3.8 dB | −6.0 dB | 0.00 | 0.00 |
| Bright (+6 dB/oct) | −8.5 dB | −14.5 dB | 0.00 | 0.00 |
| 400 Hz tone + quiet 3 kHz probe | 14.3 dB | — | 0.97 | 1.00 |

Sensitivity 0 vs 1 on pink noise gives c_p 0.00 vs 0.85.

### Attack and release

    c ← c + α (T − c),   α = α_att if T > c else α_rel,   α = 1 − exp(−1/(τ fs))

- **Attack** sets how fast enhancement rises when masking appears.
  **Release** sets how fast it falls when masking goes away.
- The control is a one-pole output updated every sample, so the gains
  change continuously and never step.
- The control stays within [0, 1].
- The 10 ms detector smoothing adds a short extra delay.

Measured 63 % times (bright noise → 400 Hz masker → bright noise):

| Attack | Measured rise | Release | Measured fall |
|---|---|---|---|
| 5 ms | 11.1 ms | 50 ms | 68.2 ms |
| 20 ms | 27.2 ms | 150 ms | 167.4 ms |
| 50 ms | 57.2 ms | 500 ms | 517.0 ms |

`LinearSmoother` is not used. It ramps linearly towards a target set
from a control thread, whereas this control is computed on the audio
thread every sample and needs asymmetric exponential smoothing. It
remains the intended tool for future live user parameters.

### Stereo linking

Both channels feed one detector, which is symmetric in L and R, and both
use the same gains. Tested consequences:

- L-only and R-only content give identical controls and mirrored output.
- Swapping L and R swaps the outputs bit-exactly.
- Mono input gives bit-exact mono output.
- Side-only input (R = −L) stays side-only.
- Because the gain is common, an off-centre source is never panned by
  unequal gains.

### Adaptive clarity vs static equalisation

A static EQ (for example a fixed presence peak or treble shelf) applies
the same gain at a frequency whatever the programme. Here the gain at a
given frequency depends on the measured spectral balance. The same quiet
3 kHz probe at intensity 1 and default settings gets:

| Context | 3 kHz gain |
|---|---|
| Strong 400 Hz low-mid masker | +3.00 dB |
| Bright (high-passed) noise | 0.00 dB |
| Probe alone | +0.05 dB |

Under full masking the measured gains equal the static response with the
current gains, within 0.05 dB (+3.12 dB at 2739 Hz, +2.09 dB at 7746 Hz).
The processing is linear-time-varying: a static peaking EQ whose gain is
steered by the detector, never a fixed curve.

### Robustness and real-time safety

- All state lives in fixed-size arrays (12 biquad states, 3 energies,
  2 controls), so there is no heap allocation at all.
- `process()` has no locks, I/O, logging or exceptions, and works on
  local copies of the state.
- Output is bit-identical for any block partitioning.
- **Non-finite input** is replaced by 0 before any filter. Outputs,
  filter states and controls are bit-identical to processing zeros, so
  nothing is poisoned. In exact bypass, non-finite input passes through
  untouched.
- **Saturation.** Outputs are saturated at ±FLT_MAX, so ±FLT_MAX and
  1e30 inputs give finite output.
- **Gain bound.** The worst-case static gain is 1 + G_p + G_d ≤ 2.58
  (6 dB + 4 dB at full control). Over 30 s of full-scale mixed content
  at maximum settings, the peak was 1.39 for an input bounded by 0.9,
  with no energy drift (0.04 dB).
- **Denormals.** Biquad states and energies below 1e-30 are flushed to
  0. After content stops, the output reaches exact zero (last nonzero
  sample 6 ms after the end) with no subnormal outputs.
- `reset()` restores fresh behaviour bit-exactly. Latency is 0.

### Computational cost

Per stereo frame:

| Stage | Work |
|---|---|
| Biquads | 6 × (4 multiplications, 3 additions, 2 flush compares) |
| Energies | 3 × (4 multiplications, 3 additions) |
| Masking ratios | 2 divisions, 2 `log10` |
| Targets and controls | 2 clamps, 2 compares, 4 multiply-adds |
| Output | 4 multiply-adds, 2 saturations |

That is about 90 arithmetic operations plus 2 `log10`. Memory is fixed
and small (under 300 bytes of state).

Measured (Intel Core i5-13450HX, GCC 16, `-O3 -DNDEBUG`, 256-frame
blocks, net of signal generation):

| Setting | Time per stereo frame | Share of one core |
|---|---|---|
| Active, 48 kHz | ~41 ns | ~0.20 % |
| Active, 192 kHz | ~41 ns | ~0.78 % |
| Bypass | ~0 ns | — |

The two `log10` calls are a large share of the cost. These are
single-machine measurements.

### Limitations (v1)

- The masking measure is a simple energy ratio between fixed bands. It
  is not a psychoacoustic masking model (no critical bands, no
  level-dependent spreading), and there is no look-ahead.
- Second-order band-pass skirts overlap, so a pure low-mid tone reaches
  only about 14–17 dB of presence masking. The constants were calibrated
  for this (see the calibration note).
- Fixed band edges; the detail band is narrower below 26.7 kHz.
- Boost only: up to +6 dB presence and +4 dB detail. Peak protection is
  the Master Limiter's job.
- Gain modulation follows the programme. Fast attack/release settings
  can modulate audibly; this has not been evaluated perceptually.
- No live parameter changes.
- No claims about perceived clarity or listening quality. Results come
  from synthetic signals only.

## Processing Chain (v1)

Headers: `include/ciayn/dsp/audio_processor_chain.hpp`,
`include/ciayn/dsp/effect_chain.hpp`.
Sources: `src/dsp/audio_processor_chain.cpp`, `src/dsp/effect_chain.cpp`.

The chain is made of two pieces:

- **`AudioProcessorChain`**: a generic, reusable, fixed-capacity,
  non-owning chain. It is itself an `AudioProcessor`, so it follows the
  standard `prepare()` / `accepts()` / `process()` contract and can be
  nested.
- **`EffectChain`**: owns one instance of each of the five effects and
  wires them into the default order. This is the class an application or
  backend uses.

No effect was modified to build the chain.

### Default signal flow

    input ─► [entry: non-finite → 0] ─► FIR Equalizer ─► Clarity Enhancer
          ─► Differential Surround ─► Stereo Reverb ─► Master Limiter ─► output

Why this order:

1. **FIR Equalizer first.** It applies tonal correction to the source
   before anything adaptive, so the Clarity detector measures the
   corrected spectrum.
2. **Clarity Enhancer on the dry signal.** Reverb tails and width changes
   don't confuse its masking detector, and the reverb receives the
   enhanced signal.
3. **Differential Surround before the reverb.** It widens only the dry
   stereo image. The reverb's own decorrelated tail is not run through the
   side all-pass and width gain again; the reverb has its own
   `stereo_width`.
4. **Stereo Reverb.** It adds ambience to the finished dry signal.
5. **Master Limiter last.** EQ boosts, clarity (up to +6 dB / +4 dB),
   width 2 and the reverb's wet sum can all raise peaks. Only the final
   stage can guarantee the sample-peak ceiling. `EffectChain` fixes this
   order; it is not configurable in v1.

### Ownership

- `EffectChain` owns the five effects as members. They are declared
  before the internal `AudioProcessorChain`, which stores non-owning
  pointers to them.
- `EffectChain` is non-copyable and non-movable, like every
  `AudioProcessor`.
- `AudioProcessorChain` stores up to `max_stages` = 8 stages in a
  `std::array`. Each stage is a processor pointer, a name, a bypass flag,
  and three function pointers (reset, latency, error text).
- `add_stage<T>()` creates those function pointers at compile time
  (`if constexpr` + `requires`). A type without `reset()`,
  `latency_samples()` or `last_error()` gets a no-op, 0 or `"none"`. There
  is no heap storage, no virtual wrapper, and no change to the effect
  classes.
- `add_stage()` fails if the chain is prepared, full, or already contains
  that processor. Stages must outlive the chain.

### Lifecycle

All lifecycle calls run on the control thread while processing is
stopped:

1. **Configure** the effects through the typed accessors
   (`equalizer()`, `clarity()`, `surround()`, `reverb()`, `limiter()`)
   and their `set_config()`.
2. **Set bypass:** `set_bypassed(EffectStage, bool)` and
   `set_global_bypass(bool)`.
3. **`prepare(sample_rate, max_frames)`.** Every stage is prepared in
   order with the same arguments.
   - On the first failure the chain stays unprepared, `accepts()` returns
     false, `last_error()` is `stage_failed`, and `failed_stage()` names
     the effect.
   - `status(stage).error` gives that effect's own error text, for
     example "sample rate invalid" from Clarity at 16 kHz.
   - Later stages are not prepared.
   - Recovery: fix the configuration and call `prepare()` again.
4. **Audio thread:** `accepts(block)` once per block, then
   `process(block)`. Every stage was prepared with the chain's sample rate
   and maximum block size, so the chain's `accepts()` implies each stage's.
5. **Shutdown or reconfiguration:** stop processing, change
   configuration, and `prepare()` again. `reset()` clears all state
   without reconfiguring.

Do not call `prepare()` on an individual effect: always prepare the
chain.

The supported sample rate is the intersection of all five effects,
**22.05–192 kHz**: Clarity needs at least 22.05 kHz and the Reverb at
most 192 kHz. Outside that range the responsible stage fails and reports
the error.

**Defaults.** Every effect uses its own defaults except the reverb, whose
wet level is set to 0 so the default chain adds no ambience. The default
chain is therefore:

- a flat 1023-tap FIR (a pure 511-sample delay; measured error 0);
- clarity, surround and reverb in exact bypass;
- the limiter at −1 dBFS with 5 ms lookahead.

### Bypass semantics

- **Stage bypass.** The stage is skipped. Its state is frozen: not
  advanced and not reset. The signal passes unchanged. Re-enabling it
  resumes exactly the frozen state, which may include an old reverb tail
  or FIR history. Use `reset_stage(stage)` for a clean restart of one
  effect.
- **Global bypass.** `process()` returns at once. The buffers are
  untouched (even non-finite samples pass through), no stage advances,
  and the limiter's ceiling guarantee does **not** apply.
- **`reset()`** resets every stage, bypassed ones included. Afterwards
  the output is bit-identical to a freshly prepared chain.
- **No live bypass changes (v1).** Bypass flags and global bypass are
  plain control-thread state. They may be changed only while the audio
  callback is not running. Live switching, and click-free crossfaded
  bypass, are not supported in v1. The "block-2 bypass" integration test
  is sequential and offline: processing stops, the flag changes, then
  processing resumes.

### Latency

    latency_samples() = Σ over non-bypassed stages of stage latency   (0 under global bypass)

| Stage | Latency |
|---|---|
| FIR Equalizer | (taps − 1)/2 (511 at the default 1023 taps) |
| Master Limiter | round(lookahead_ms · fs / 1000) (240 at 5 ms, 48 kHz) |
| Clarity, Surround, Reverb | 0 (reverb pre-delay affects only the wet path) |

- The default chain at 48 kHz has 751 samples (15.6 ms) of latency.
- `stage_latency(stage)` reports a stage's latency regardless of bypass.
- No delay compensation is inserted for bypassed stages, so bypassing the
  FIR or limiter changes the chain latency. The host must re-query it
  after any (stopped) bypass change.

### Processing and real-time safety

`process()` does the following:

1. Returns at once under global bypass.
2. Replaces non-finite input samples by 0, once at chain entry. The FIR
   Equalizer does not sanitise its own input, and one NaN would otherwise
   produce up to `taps` non-finite FIR outputs.
3. Runs each non-bypassed stage in order on the same planar stereo block,
   in place.

There is no allocation, lock, I/O or logging. Histories persist across
blocks. Output is bit-identical for any block partitioning (tested with
sizes 1 … 512) and bit-identical to running the five standalone effects
in the same order.

Tested behaviour:

- Non-finite input gives output bit-identical to processing zeros.
- ±FLT_MAX and 1e30 inputs give finite output within the ceiling.
- A 5 s hot programme (EQ +12 dB, clarity at maximum, width 2, reverb
  wet 1) never exceeded the −0.3 dB ceiling: the peak was exactly the
  ceiling, 0.966051.

### Performance

Intel Core i5-13450HX, GCC 16, `-O3 -DNDEBUG`, 256-frame blocks, net of
test-signal generation. The "full" chain uses EQ with 2 bands, clarity
0.8, width 1.4 / depth 0.5, reverb wet 0.3 and the default limiter.

| Stage (ns per stereo frame) | 48 kHz | 96 kHz | 192 kHz |
|---|---|---|---|
| FIR Equalizer (1023 taps) | ~163 | ~157 | ~157 |
| Clarity Enhancer | ~39 | ~40 | ~40 |
| Differential Surround | ~10 | ~10 | ~10 |
| Stereo Reverb | ~49 | ~50 | ~50 |
| Master Limiter | ~11 | ~12 | ~12 |
| **Full chain** | **~274** | **~274** | **~274** |
| Share of one core | **~1.3 %** | **~2.6 %** | **~5.3 %** |
| Default chain (EQ + limiter active) | ~170 | ~170 | ~170 |
| Global bypass | ~0 | ~0 | ~0 |

- The chain itself adds no measurable cost over the sum of its stages.
- The **FIR Equalizer dominates (about 58 %)**, followed by the Reverb
  (about 18 %) and Clarity (about 14 %). The FIR costs the same whether or
  not bands are configured. Partitioned FFT convolution is the listed
  future optimisation.
- These are single-machine measurements, not guarantees.

### Future extensibility

- Live, click-free bypass with crossfades and atomic flags, and live
  parameter changes (see each effect's limitations).
- Optional latency compensation for bypassed stages, so latency stays
  constant.
- User-configurable order (keeping the limiter last), and more stage
  types (up to 8 per `AudioProcessorChain`; chains can be nested).
- Backend integration: done in Milestone 12. The native PipeWire filter
  `ciayn-audio` drives the EffectChain through `StereoBridge`; see
  [pipewire-backend.md](pipewire-backend.md).

## Build configuration

The DSP core is the CMake static library `ciayn_dsp_core` (headers in
`include/`, sources in `src/dsp/`), requiring C++20. It has no
third-party dependencies. The project's warning flags apply to its
sources.

The PipeWire-independent backend bridge is the static library
`ciayn_backend` (`src/backend/`), which links `ciayn_dsp_core`. It is
built and tested in every configuration.

The PipeWire executables (the historical probes and the `ciayn-audio`
application) are controlled by `CIAYN_BUILD_PIPEWIRE` (default `ON` on
Linux, `OFF` elsewhere). With it `OFF`, the DSP core, the backend bridge
and all tests build without PipeWire:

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
- `ciayn_stereo_reverb_test` - StereoReverb configuration and sample-rate
  limits, memory bound, delay/gain/damping design, exact dry bypass,
  pre-delay onset, tail flush, wet/dry mixing, RT60 estimator, band and
  broadband decay versus design, damping, room size, stereo correlation
  and symmetry, block independence, reset, non-finite and extreme input,
  long-run stability.
- `ciayn_clarity_enhancer_test` - ClarityEnhancer configuration and
  sample-rate limits, exact bypass, never-attenuate property, DC/Nyquist,
  band enhancement versus analytic response, context-dependent gain (not a
  fixed shelf), spectral-balance adaptation, sensitivity, attack/release,
  stereo linking and symmetry, mono/side compatibility, block
  independence, reset, non-finite and extreme input, flush, long-run
  stability.
- `ciayn_audio_processor_chain_test` - generic chain: empty chain,
  capacity, duplicates, order, optional-member detection, preparation
  failure and recovery, stage/global bypass, latency, reset, reset_stage,
  entry sanitisation, contract.
- `ciayn_effect_chain_test` - five-effect chain: default order and
  latency, bit-exact equivalence with standalone effects, order
  sensitivity, per-stage bypass, sequential bypass transitions, global
  bypass, reset, latency arithmetic, rate/block validation, failure
  recovery, irregular blocks, non-finite/extreme input, ceiling
  compliance.
- `ciayn_stereo_bridge_test` - PipeWire buffer bridge (no server):
  presets, channel mapping, equivalence with a direct EffectChain,
  missing/short inputs, missing/undersized outputs, not-ready and
  rate-mismatch silence, re-preparation and quiescence, shutdown latch,
  invalid cycles, chunked large cycles, non-finite input, latency
  conversion.

- `ciayn_routing_tool_test` (Python, registered when Python 3 is found) -
  `tools/ciayn-routing` install/uninstall in a fake HOME (manifest,
  backups, restore, unrelated files untouched) and graph health analysis
  on synthetic PipeWire graphs.

The live PipeWire validations (`tools/pipewire_validation.py` for the
manual filter, `tools/routing_validation.py` for system routing) are not
part of CTest. It needs a running server; see
[pipewire-backend.md](pipewire-backend.md).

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

Milestone 08 added Differential Surround v1 (the third mandatory effect):
Mid/Side width control and all-pass phase dispersion of the side signal.

Milestone 09 added the Stereo Reverb v1 (the fourth mandatory effect):
early reflections plus an 8-line Hadamard FDN with RT60 and damping
design, and a non-real-time RT60 estimator.

Milestone 10 added CiAYN Clarity v1 (the fifth mandatory effect): an
adaptive, stereo-linked presence/detail enhancer controlled by low-mid
masking.

Milestone 11 adds the processing chain: a generic fixed-capacity
`AudioProcessorChain` and the `EffectChain` that runs all five effects in
the default order, with the Master Limiter last.

Milestone 12 connects the chain to PipeWire. `ciayn-audio` is a native
stereo `pw_filter` (FL/FR in and out) that processes every graph cycle
through the EffectChain. It prepares the chain off the real-time thread
for the graph rate and reports the 751-sample DSP latency as
`SPA_PARAM_ProcessLatency`. Routing is manual. See
[pipewire-backend.md](pipewire-backend.md). The mono pass-through
prototype is kept as a historical test.

Milestone 13 added opt-in system-wide routing. `ciayn-audio --smart` is a
WirePlumber 0.5 smart filter that processes ordinary playback on its way
to the selected output, never becomes the default device, and falls back
to direct routing when stopped or crashed. It is controlled by
`tools/ciayn-routing`. See [system-routing.md](system-routing.md).

Milestone 15 adds live parameter updates. Every effect has an
`apply_live(const LiveUpdate&) noexcept` entry point, with
audio-thread-owned `ParamRamp` ramps (double precision) and the derivation
helpers factored out of `on_prepare()`, so live and prepared values are
identical. Specifically:
- a FIR coefficient-slot crossfade;
- a limiter ceiling ramp;
- surround width and depth ramps (per-sample all-pass coefficient
  interpolation for depth);
- clarity boost ramps and a detector re-arm;
- reverb mix ramps with a chunked FDN clear, and decay/damping
  interpolation.

With no ramp active the M14 code path runs unchanged, and the output is
bit-identical. Configuration is `ControlOwned` (asserted
control-thread-only in Debug builds). See
[runtime-control.md](runtime-control.md).

## Future extensions

- Parameter units and mapping (dB, frequency, normalized ranges).
- Other smoothing curves where linear is unsuitable (e.g. exponential).
- Common processor state reset in the `AudioProcessor` interface.
- Multichannel DSP modules.
- PipeWire backend: seamless rate changes,
  real-device (Bluetooth) validation of system routing (see
  [pipewire-backend.md](pipewire-backend.md)).
- FIR Equalizer: partitioned FFT convolution (see "Threading and live
  updates"); live tap-count changes.
- Differential Surround: frequency-dependent width, opt-in mono
  decorrelation.
- Stereo Reverb: live room size and pre-delay (crossfaded
  re-preparation), higher-order or shelving absorption filters for
  per-band T60, delay modulation, diffusion all-passes, optional
  wet-level compensation.
- Clarity: higher-order or critical-band detectors, look-ahead detection,
  cheaper log approximation.
- Master Limiter: true-peak (oversampled) detection, a guarantee-preserving
  attack ramp, live lookahead, block-minimum metering.

## 1.1 additions

### Effect switches (AudioProcessorChain)

Every stage has a live on/off switch. It has four states:

| State | Output of the stage |
|---|---|
| `on` | The stage processes, on the unchanged v1 path. A compensation ring with a length equal to the stage latency is kept current. |
| `off` | The stage is not processed. Its input leaves through the compensation ring, which delays it by exactly the stage latency (EQ (taps−1)/2, limiter lookahead, 0 otherwise). The chain latency is the same for all 32 combinations, with one arrival only. |
| `turning_off` | `out = g·wet + (1−g)·dry_delayed`, with g falling from 1 to 0. |
| `turning_on` | First `rearm_rt()`, a bounded reset; the reverb clears in chunks and fades its input back in. Next a warm-up of `warmup_frames()` (EQ: taps−1; limiter: lookahead; surround: decay of its slowest all-pass, LP and delay), with the output still dry. Then g rises from 0 to 1. |

**Crossfade.** g follows a C1 S-curve: a 15 ms linear ramp smoothed by a
5 ms moving average, 20 ms in total, ending exactly on 0 or 1.
- A reversal continues from the current g.
- While off, a stage runs `settle_rt()` once per block, which completes
  its pending ramps and retires an EQ crossfade slot.

**The limiter fades out last (1.2).** The limiter is the chain's
*protection stage* (`set_protection_stage()`). Switching it off from fully
on is deferred while any other stage is `turning_off`: it stays on
(processing, g = 1, reported as `turning_off`) and its own 20 ms fade-out
starts at the first block in which no other stage is turning off.
- Without this, switching the limiter off together with other effects
  started all fades at once, and the half-faded limiter passed part of a
  still-processed signal unprotected: at the 1.2 maxima (width 5, dry 2)
  a swell to 2.3 between a 0.708 start and a 0.45 end (step ratio 2.59).
  Now every sample stays within the ceiling until the other fades have
  completed; the worst step ratio is 1.18 over all 15 combinations (limit
  1.5).
- With no other stage fading out, the fade starts at the next block, as
  for every other stage: single switching is unchanged (bit-identical with
  and without the rule).
- Switching the limiter back on while deferred cancels the request without
  any transition. Once its fade has started, it is an ordinary transition
  (a later switch-off of another effect does not stop it).
- After the limiter is off, a reverb that stays on still rings with its
  tail of the earlier signal, unlimited: limiter off means no protection.

### Master Limiter: output gain and balance

The input is scaled by two factors **before** the detector:
```
xL' = G·bL·xL      xR' = G·bR·xR      G = 10^(gain_dB/20)
p ≤ 0: bL = 1, bR = 1 + p          p ≥ 0: bL = 1 − p, bR = 1
```
- The detector and the delay line both see the scaled samples, so
  `|out| ≤ c·(1 + 1e−6)` still holds on every sample, for any gain, pan,
  and simultaneous ramps.
- The factors ramp linearly over 20 ms.
- When both factors are exactly 1 (the defaults), the v1 loop runs
  unchanged.
- Scaled samples saturate to the finite float range, so the detector never
  sees inf.

### Differential Surround: delay, reverse, mix and low-pass

All four act on the side signal. The mid is never processed, so
`L_out + R_out = L + R` for every setting:
```
S_d = S[n − D]                    D = round(delay_ms·fs/1000)
S_a = A8…A1(S_d)                  all-pass, as in v1
S_f = S_a + l·(LP(S_a) − S_a)     2nd-order Butterworth, TPT state-variable form
S_w = r·width·S_f                 r = +1, or −1 with reverse
S'  = S + m·(S_w − S)             m = wet/dry; the dry side is undelayed
L = M + S'                        R = M − S'
```
- **LP filter.** The TPT state-variable form (trapezoidal integrators,
  k = √2) gives `g = tan(π·fc/fs)`, so the response is −3 dB exactly at
  fc. It stays stable while the cutoff is modulated.
- **Delay changes.** Two read taps are crossfaded over 20 ms. A change that
  arrives during a fade is queued.
- **Reverse, mix and LP on/off.** Each ramps over 20 ms. The cutoff ramps
  in ln(fc) over 50 ms, with the coefficients recomputed every 32 frames.
- **Reverse as a swap.** At width 1, depth 0, delay 0, LP off and mix 1,
  reverse is an exact L/R swap. With mix 0 the output is exactly dry.
- **Defaults.** At delay 0, reverse off, mix 1 and LP off, the v1 code
  runs unchanged. The neutral configuration is still an exact bypass.
- **Memory.** The delay line (20 ms) is allocated in `prepare()`. It is
  zeroed when the extended path starts, and on re-arm (bounded).
- **Comb filtering.** Mixing the undelayed dry side with a delayed wet
  side causes comb filtering, which is the intended effect. The mid stays
  untouched.

## Portability

The DSP core must not directly depend on PipeWire, Qt,
Linux-specific headers or Windows-specific audio APIs.

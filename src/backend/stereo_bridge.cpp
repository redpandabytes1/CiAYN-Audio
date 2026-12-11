// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/dsp/denormal_guard.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace ciayn::backend {

namespace {

using namespace ciayn::dsp;

void relaxed_increment(std::atomic<std::uint64_t>& counter) noexcept
{
    counter.fetch_add(1, std::memory_order_relaxed);
}

void relaxed_add(std::atomic<std::uint64_t>& counter, std::uint64_t n) noexcept
{
    counter.fetch_add(n, std::memory_order_relaxed);
}

void zero(float* data, std::uint32_t frames) noexcept
{
    if (data != nullptr && frames > 0)
        std::memset(data, 0, static_cast<std::size_t>(frames) * sizeof(float));
}

// Copies frames [offset, offset + count) of an input into dst, zero-padding
// beyond the input's valid samples (or entirely, when it is missing).
void copy_input(PortBuffer in, std::uint32_t offset, std::uint32_t count, float* dst) noexcept
{
    std::uint32_t available = 0;
    if (in.data != nullptr && in.frames > offset)
        available = std::min(count, in.frames - offset);

    if (available > 0)
        std::memmove(dst, in.data + offset, static_cast<std::size_t>(available) * sizeof(float));
    zero(dst + available, count - available);
}

} // namespace

const char* to_string(Preset preset) noexcept
{
    switch (preset) {
    case Preset::neutral: return "neutral";
    case Preset::demo:    return "demo";
    }
    return "unknown";
}

bool parse_preset(const char* text, Preset& preset) noexcept
{
    if (text == nullptr)
        return false;
    if (std::strcmp(text, "neutral") == 0) {
        preset = Preset::neutral;
        return true;
    }
    if (std::strcmp(text, "demo") == 0) {
        preset = Preset::demo;
        return true;
    }
    return false;
}

bool apply_preset(EffectChain& chain, Preset preset)
{
    FirEqualizerConfig eq;
    ClarityConfig clarity;
    DifferentialSurroundConfig surround;
    ReverbConfig reverb;
    reverb.wet = 0.0;   // EffectChain default: no ambience
    MasterLimiterConfig limiter;

    if (preset == Preset::demo) {
        eq.bands = {{80.0, 3.0, 1.5}, {3000.0, -2.0, 1.0}, {10000.0, 2.0, 1.5}};
        clarity.intensity = 0.6;
        surround.width = 1.3;
        surround.depth = 0.4;
        reverb.wet = 0.15;
        reverb.decay_time_seconds = 1.2;
        reverb.pre_delay_ms = 10.0;
    }

    return chain.equalizer().set_config(eq) == FirEqError::none
        && chain.clarity().set_config(clarity) == ClarityError::none
        && chain.surround().set_config(surround) == SurroundError::none
        && chain.reverb().set_config(reverb) == ReverbError::none
        && chain.limiter().set_config(limiter) == LimiterError::none;
}

std::int64_t latency_ns(std::uint32_t samples, std::uint32_t sample_rate) noexcept
{
    if (sample_rate == 0)
        return 0;
    const auto num = static_cast<std::int64_t>(samples) * 1'000'000'000LL;
    const auto den = static_cast<std::int64_t>(sample_rate);
    return (num + den / 2) / den;
}

const char* to_string(CallbackStatus status) noexcept
{
    switch (status) {
    case CallbackStatus::processed:        return "processed";
    case CallbackStatus::invalid_duration: return "invalid duration or rate";
    case CallbackStatus::not_ready:        return "not ready";
    case CallbackStatus::rate_mismatch:    return "sample rate mismatch";
    }
    return "unknown";
}

const char* to_string(ReconfigureResult result) noexcept
{
    switch (result) {
    case ReconfigureResult::waiting:  return "waiting for callbacks to finish";
    case ReconfigureResult::deferred: return "deferred until the first prepare";
    case ReconfigureResult::prepared: return "prepared";
    case ReconfigureResult::restored: return "failed; previous configuration restored";
    case ReconfigureResult::failed:   return "failed; restore failed too";
    case ReconfigureResult::stopped:  return "stopped";
    }
    return "unknown";
}

const char* to_string(ServiceResult result) noexcept
{
    switch (result) {
    case ServiceResult::idle:                   return "idle";
    case ServiceResult::waiting_for_quiescence: return "waiting for callbacks to finish";
    case ServiceResult::prepared:               return "prepared";
    case ServiceResult::prepare_failed:         return "prepare failed";
    }
    return "unknown";
}

StereoBridge::StereoBridge()
    : scratch_left_(max_frames, 0.0F)
    , scratch_right_(max_frames, 0.0F)
    , hold_left_(hold_capacity, 0.0F)
    , hold_right_(hold_capacity, 0.0F)
{
}

CallbackStatus StereoBridge::process(PortBuffer in_left, PortBuffer in_right,
                                     PortBuffer out_left, PortBuffer out_right,
                                     std::uint64_t n_samples, std::uint32_t rate_num,
                                     std::uint32_t rate_denom) noexcept
{
    relaxed_increment(counters_.callbacks);

    // Subnormal floats (e.g. a fade-out's tail) are flushed to zero for this
    // callback: on x86 they take a slow path that made one cycle with the
    // 8191-tap EQ take ~4x its period, so the real-time thread never slept and
    // the kernel's RLIMIT_RTTIME killed the engine. The caller's mode is
    // restored on return.
    const dsp::DenormalGuard no_denormals;

    constexpr std::uint64_t limit = std::uint64_t{1} << 31;
    if (n_samples == 0 || n_samples > limit || rate_num != 1 || rate_denom == 0) {
        relaxed_increment(counters_.invalid_duration);
        return CallbackStatus::invalid_duration;
    }

    const auto n = static_cast<std::uint32_t>(n_samples);
    const std::uint32_t rate = rate_denom;

    observed_rate_.store(rate, std::memory_order_relaxed);
    if (n > max_observed_frames_.load(std::memory_order_relaxed))
        max_observed_frames_.store(n, std::memory_order_relaxed);

    if (in_left.data == nullptr)
        relaxed_increment(counters_.missing_input);
    else if (in_left.frames < n)
        relaxed_increment(counters_.short_input);
    if (in_right.data == nullptr)
        relaxed_increment(counters_.missing_input);
    else if (in_right.frames < n)
        relaxed_increment(counters_.short_input);
    if (out_left.data == nullptr || out_right.data == nullptr)
        relaxed_increment(counters_.missing_output);
    if ((out_left.data != nullptr && out_left.frames < n)
        || (out_right.data != nullptr && out_right.frames < n))
        relaxed_increment(counters_.small_output);

    const CallbackScope scope(*this);

    CallbackStatus status = CallbackStatus::processed;
    if (!scope.ready())
        status = CallbackStatus::not_ready;
    else if (rate != prepared_rate_)
        status = CallbackStatus::rate_mismatch;

    if (status != CallbackStatus::processed) {
        relaxed_increment(status == CallbackStatus::not_ready ? counters_.not_ready
                                                              : counters_.rate_mismatch);
        latch_confirmed_ = 0;   // R4 needs consecutive processed cycles
        hold_clear();           // never released after a gap (M20)
        zero(out_left.data, std::min(n, out_left.frames));
        zero(out_right.data, std::min(n, out_right.frames));
        return status;
    }

    const dsp::RtScope rt;   // marks the audio path for the ownership assertions

    // Acknowledge a quiescent prepare (published before ready_ = true and
    // acquired with it), then apply queued live updates, whole batches only.
    std::uint64_t applied = applied_seq_.load(std::memory_order_relaxed);
    const std::uint64_t prepared_through = prepared_through_seq_;
    const std::uint64_t last = drain_commands();
    const std::uint64_t confirmed = std::max({applied, prepared_through, last});

    process_frames(in_left, in_right, out_left, out_right, n, rate);
    if (latch_engaged_.load(std::memory_order_relaxed))
        apply_latch(out_left, out_right, n);

    if (confirmed != applied)
        applied_seq_.store(confirmed, std::memory_order_release);
    relaxed_increment(counters_.processed);
    return CallbackStatus::processed;
}

std::uint64_t StereoBridge::drain_commands() noexcept
{
    std::uint64_t last = 0;
    std::size_t count = 0;
    ControlCommand cmd;
    for (;;) {
        const ControlCommand* front = queue_.front();
        if (front == nullptr)
            break;
        const std::size_t batch = front->batch_size;
        if (count + batch > max_commands_per_cycle || queue_.size() < batch)
            break;   // the rest next cycle; never a partial batch
        for (std::size_t k = 0; k < batch; ++k) {
            if (!queue_.try_pop(cmd))
                break;   // unreachable: size() >= batch
            chain_.apply_live(cmd.update);
            last = cmd.seq;
        }
        count += batch;
    }
    return last;
}

bool StereoBridge::push_batch(const ControlCommand* commands, std::size_t n) noexcept
{
    if (n == 0 || n > max_batch || queue_.free_slots() < n)
        return false;
    for (std::size_t k = 0; k < n; ++k) {
        ControlCommand c = commands[k];
        c.batch_size = static_cast<std::uint16_t>(n);
        c.batch_index = static_cast<std::uint16_t>(k);
        static_cast<void>(queue_.try_push(c));   // cannot fail: free >= n, single producer
        note_accepted(c.seq);
    }
    return true;
}

std::uint64_t StereoBridge::discard_commands() noexcept
{
    std::uint64_t last = 0;
    ControlCommand cmd;
    while (queue_.try_pop(cmd))
        last = cmd.seq;
    return last;
}

bool StereoBridge::prepare_chain(std::uint32_t rate)
{
    if (injected_failures_ > 0) {
        --injected_failures_;
        return false;
    }
    return chain_.prepare(rate, max_frames);
}

ReconfigureResult StereoBridge::reconfigure(const std::function<void()>& restore)
{
    if (stopped_)
        return ReconfigureResult::stopped;
    if (prepared_rate_ == 0)
        return ReconfigureResult::deferred;

    ready_.store(false, std::memory_order_seq_cst);
    if (in_flight_.load(std::memory_order_seq_cst) != 0) {
        reconfigure_pending_ = true;   // service() defers to this reconfiguration
        return ReconfigureResult::waiting;
    }
    reconfigure_pending_ = false;

    // Quiescent: the control thread is the only user of the chain and of
    // the queue's consumer side.
    const std::uint32_t rate = prepared_rate_;
    static_cast<void>(discard_commands());
    if (prepare_chain(rate)) {
        prepared_through_seq_ = accepted_seq_;
        next_generation();
        ready_.store(true, std::memory_order_release);
        return ReconfigureResult::prepared;
    }
    if (restore)
        restore();
    if (prepare_chain(rate)) {
        prepared_through_seq_ = accepted_seq_;
        next_generation();
        ready_.store(true, std::memory_order_release);
        return ReconfigureResult::restored;
    }
    failed_rate_ = rate;
    prepared_rate_ = 0;
    return ReconfigureResult::failed;
}

bool StereoBridge::compact() noexcept
{
    if (stopped_ || !ready_.load(std::memory_order_relaxed))
        return false;
    ready_.store(false, std::memory_order_seq_cst);
    if (in_flight_.load(std::memory_order_seq_cst) != 0) {
        ready_.store(true, std::memory_order_release);   // nothing changed
        return false;
    }
    std::uint64_t last = 0;
    ControlCommand cmd;
    while (queue_.try_pop(cmd)) {
        chain_.apply_live(cmd.update);   // sole owner under quiescence
        last = cmd.seq;
    }
    if (last > prepared_through_seq_)
        prepared_through_seq_ = last;
    ready_.store(true, std::memory_order_release);
    return true;
}

void StereoBridge::process_frames(PortBuffer in_left, PortBuffer in_right,
                                  PortBuffer out_left, PortBuffer out_right,
                                  std::uint32_t n, std::uint32_t rate) noexcept
{
    // An output is usable only if it can hold the whole cycle; otherwise the
    // chain runs into scratch and that output receives zeros.
    const bool use_left = out_left.data != nullptr && out_left.frames >= n;
    const bool use_right = out_right.data != nullptr && out_right.frames >= n;

    if (n > max_frames)
        relaxed_increment(counters_.chunked);

    for (std::uint32_t offset = 0; offset < n; offset += max_frames) {
        const std::uint32_t count = std::min(max_frames, n - offset);
        float* left = use_left ? out_left.data + offset : scratch_left_.data();
        float* right = use_right ? out_right.data + offset : scratch_right_.data();

        copy_input(in_left, offset, count, left);
        copy_input(in_right, offset, count, right);

        const AudioBlock block{left, right, count, rate};
        if (chain_.accepts(block))
            chain_.process(block);
        else {
            zero(left, count);
            zero(right, count);
        }
    }

    if (!use_left)
        zero(out_left.data, std::min(n, out_left.frames));
    if (!use_right)
        zero(out_right.data, std::min(n, out_right.frames));
}

ServiceResult StereoBridge::service()
{
    const std::uint32_t rate = observed_rate_.load(std::memory_order_relaxed);
    if (rate == 0 || stopped_)
        return ServiceResult::idle;

    // A reconfiguration owns the stop request it made: it prepares (and
    // reports success or failure) itself. A rate change is handled after it.
    if (reconfigure_pending_)
        return ServiceResult::waiting_for_quiescence;

    if (ready_.load(std::memory_order_relaxed) && rate == prepared_rate_)
        return ServiceResult::idle;

    if (!ready_.load(std::memory_order_relaxed) && rate == failed_rate_)
        return ServiceResult::idle;   // do not retry a rejected rate every tick

    // Request stop, then check quiescence without waiting.
    ready_.store(false, std::memory_order_seq_cst);
    if (in_flight_.load(std::memory_order_seq_cst) != 0)
        return ServiceResult::waiting_for_quiescence;

    // No callback uses the chain now, and none can until ready_ is set.
    // Queued live updates are discarded: their values are already part of
    // the configuration being prepared (acknowledged via
    // prepared_through_seq_ by the first processed callback).
    static_cast<void>(discard_commands());
    if (!prepare_chain(rate)) {
        failed_rate_ = rate;
        prepared_rate_ = 0;
        return ServiceResult::prepare_failed;
    }

    prepared_rate_ = rate;
    failed_rate_ = 0;
    prepared_through_seq_ = accepted_seq_;
    next_generation();
    ready_.store(true, std::memory_order_release);
    return ServiceResult::prepared;
}

namespace {

bool all_finite(PortBuffer out, std::uint32_t n) noexcept
{
    if (out.data == nullptr || out.frames < n)
        return true;   // nothing of the chain's output reaches this port (zeros)
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!std::isfinite(out.data[i]))
            return false;
    }
    return true;
}

} // namespace

void StereoBridge::apply_latch(PortBuffer out_left, PortBuffer out_right, std::uint32_t n) noexcept
{
    if (std::uint32_t k = injected_nonfinite_.load(std::memory_order_relaxed);
        k > 0 && out_left.data != nullptr && out_left.frames >= n) {
        out_left.data[0] = std::numeric_limits<float>::quiet_NaN();
        injected_nonfinite_.store(k - 1, std::memory_order_relaxed);
    }

    const std::uint32_t generation = generation_.load(std::memory_order_acquire);
    const bool enabled = output_enabled_.load(std::memory_order_acquire);
    const bool finite = all_finite(out_left, n) && all_finite(out_right, n);
    bool open = latch_open_.load(std::memory_order_relaxed);

    const bool was_open = open;
    bool confirming = false;   // this cycle counts towards R4 (and may be held)
    if (generation != latch_generation_) {   // re-prepared: confirm again
        latch_generation_ = generation;
        open = false;
        latch_confirmed_ = 0;
        hold_clear();   // output of an older generation is never released
    }
    if (!finite) {
        relaxed_increment(counters_.nonfinite);
        open = false;
        latch_confirmed_ = 0;
        hold_clear();
    } else if (!enabled) {
        open = false;
        latch_confirmed_ = 0;
        hold_clear();
    } else if (!open) {
        if (latch_confirmed_ >= latch_confirm_cycles)
            open = true;          // R4: confirmed by the previous cycles
        else {
            ++latch_confirmed_;   // a confirming cycle, still muted
            confirming = true;
        }
    }
    latch_open_.store(open, std::memory_order_release);

    // The hold needs the chain's output of both channels for the whole cycle.
    const bool usable = out_left.data != nullptr && out_left.frames >= n && out_right.data != nullptr
                        && out_right.frames >= n;
    if (!open) {
        // R4 hold (M20): keep the PROCESSED output of a verified-so-far
        // confirming cycle. Leading all-silent cycles need no hold.
        // Only at startup (the latch has not opened since the engine became
        // ready): a re-prepare while audio flows keeps the legacy mute, so
        // the latency in normal operation is never changed by the hold.
        if (confirming && usable && !hold_blocked_ && !latch_ever_opened_) {
            bool silent = hold_count_ == 0;
            for (std::uint32_t i = 0; silent && i < n; ++i)
                silent = out_left.data[i] == 0.0F && out_right.data[i] == 0.0F;
            if (!silent) {
                if (hold_push(out_left.data, out_right.data, n))
                    relaxed_increment(counters_.hold_cycles);
                else {
                    hold_clear();
                    hold_blocked_ = true;   // until the next reset; this cycle stays muted
                    relaxed_increment(counters_.hold_overflow);
                }
            }
        }
        relaxed_increment(counters_.latch_muted);
        zero(out_left.data, std::min(n, out_left.frames));
        zero(out_right.data, std::min(n, out_right.frames));
    } else if (hold_count_ > 0) {
        // Open with held output: the device gets held ++ current, in order.
        const std::uint32_t held = hold_count_;
        if (usable && hold_push(out_left.data, out_right.data, n)) {
            if (!was_open)   // the cycle R4 opened at: the held output starts to play
                relaxed_increment(counters_.hold_releases);
            hold_emit(out_left.data, out_right.data, n, held);
        } else {
            // Cannot keep the order (overflow or an unusable port): drop the
            // held frames; this cycle's verified output passes as it is.
            hold_clear();
            relaxed_increment(counters_.hold_overflow);
        }
    }
    if (open) {
        latch_ever_opened_ = true;
        if (hold_count_ == 0)
            hold_blocked_ = false;
    }
    hold_frames_.store(hold_count_, std::memory_order_relaxed);
}

void StereoBridge::hold_clear() noexcept
{
    if (hold_count_ > 0)
        relaxed_add(counters_.hold_discarded_frames, hold_count_);
    hold_head_ = 0;
    hold_count_ = 0;
    hold_blocked_ = false;
    hold_frames_.store(0, std::memory_order_relaxed);
}

bool StereoBridge::hold_push(const float* left, const float* right, std::uint32_t n) noexcept
{
    if (n > hold_capacity - hold_count_)
        return false;
    std::uint32_t tail = (hold_head_ + hold_count_) % hold_capacity;
    std::uint32_t done = 0;
    while (done < n) {
        const std::uint32_t run = std::min(n - done, hold_capacity - tail);
        std::copy_n(left + done, run, hold_left_.data() + tail);
        std::copy_n(right + done, run, hold_right_.data() + tail);
        done += run;
        tail = (tail + run) % hold_capacity;
    }
    hold_count_ += n;
    return true;
}

void StereoBridge::hold_emit(float* left, float* right, std::uint32_t n, std::uint32_t drop_budget) noexcept
{
    // hold_count_ >= n + drop_budget' for any drop_budget' <= drop_budget:
    // the ring holds `held + n` frames and at most `held` are skipped.
    std::uint32_t written = 0;
    std::uint32_t dropped = 0;
    while (written < n) {
        const float l = hold_left_[hold_head_];
        const float r = hold_right_[hold_head_];
        hold_head_ = (hold_head_ + 1) % hold_capacity;
        --hold_count_;
        if (dropped < drop_budget && l == 0.0F && r == 0.0F) {
            ++dropped;   // exact digital silence: skipping it drains the delay
            continue;
        }
        left[written] = l;
        right[written] = r;
        ++written;
    }
    if (dropped > 0)
        relaxed_add(counters_.hold_drained_frames, dropped);
    if (hold_count_ == 0)
        hold_head_ = 0;
}

bool StereoBridge::stop() noexcept
{
    stopped_ = true;
    ready_.store(false, std::memory_order_seq_cst);
    return in_flight_.load(std::memory_order_seq_cst) == 0;
}

} // namespace ciayn::backend

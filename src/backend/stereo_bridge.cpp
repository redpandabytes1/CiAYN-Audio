#include <ciayn/backend/stereo_bridge.hpp>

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
{
}

CallbackStatus StereoBridge::process(PortBuffer in_left, PortBuffer in_right,
                                     PortBuffer out_left, PortBuffer out_right,
                                     std::uint64_t n_samples, std::uint32_t rate_num,
                                     std::uint32_t rate_denom) noexcept
{
    relaxed_increment(counters_.callbacks);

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
        zero(out_left.data, std::min(n, out_left.frames));
        zero(out_right.data, std::min(n, out_right.frames));
        return status;
    }

    process_frames(in_left, in_right, out_left, out_right, n, rate);
    relaxed_increment(counters_.processed);
    return CallbackStatus::processed;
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

    if (ready_.load(std::memory_order_relaxed) && rate == prepared_rate_)
        return ServiceResult::idle;

    if (!ready_.load(std::memory_order_relaxed) && rate == failed_rate_)
        return ServiceResult::idle;   // do not retry a rejected rate every tick

    // Request stop, then check quiescence without waiting.
    ready_.store(false, std::memory_order_seq_cst);
    if (in_flight_.load(std::memory_order_seq_cst) != 0)
        return ServiceResult::waiting_for_quiescence;

    // No callback uses the chain now, and none can until ready_ is set.
    if (!chain_.prepare(rate, max_frames)) {
        failed_rate_ = rate;
        prepared_rate_ = 0;
        return ServiceResult::prepare_failed;
    }

    prepared_rate_ = rate;
    failed_rate_ = 0;
    ready_.store(true, std::memory_order_release);
    return ServiceResult::prepared;
}

bool StereoBridge::stop() noexcept
{
    stopped_ = true;
    ready_.store(false, std::memory_order_seq_cst);
    return in_flight_.load(std::memory_order_seq_cst) == 0;
}

} // namespace ciayn::backend

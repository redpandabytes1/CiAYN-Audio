// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/eq_designer.hpp>

#include <chrono>
#include <new>
#include <system_error>

namespace ciayn::control {

bool EqDesigner::start(bool inject_start_failure)
{
    if (thread_.joinable())
        return true;
    if (inject_start_failure)
        return false;
    try {
        stop_ = false;
        thread_ = std::thread([this] { run(); });
    } catch (const std::system_error&) {
        return false;
    }
    return true;
}

bool EqDesigner::idle()
{
    const std::lock_guard lock(mutex_);
    return !job_ && !busy_ && !result_;
}

bool EqDesigner::submit(Job job)
{
    if (!thread_.joinable())
        return false;
    {
        const std::lock_guard lock(mutex_);
        job_ = std::move(job);
    }
    cv_.notify_one();
    return true;
}

std::optional<EqDesigner::Result> EqDesigner::poll()
{
    const std::lock_guard lock(mutex_);
    std::optional<Result> r = std::move(result_);
    result_.reset();
    return r;
}

void EqDesigner::inject(Injection injection)
{
    const std::lock_guard lock(mutex_);
    injection_ = injection;
}

void EqDesigner::stop()
{
    {
        const std::lock_guard lock(mutex_);
        stop_ = true;
        job_.reset();
    }
    cv_.notify_one();
    if (thread_.joinable())
        thread_.join();
    const std::lock_guard lock(mutex_);
    result_.reset();
    busy_ = false;
}

void EqDesigner::run()
{
    for (;;) {
        Job job;
        Injection injection = Injection::none;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stop_ || job_.has_value(); });
            if (stop_)
                return;
            job = std::move(*job_);
            job_.reset();
            busy_ = true;
            injection = injection_;
            injection_ = Injection::none;
        }

        Result result;
        result.job_id = job.job_id;
        result.epoch = job.epoch;
        const auto t0 = std::chrono::steady_clock::now();
        try {
            if (injection == Injection::throw_bad_alloc)
                throw std::bad_alloc();
            if (injection == Injection::slow)
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            std::vector<float> coefficients;
            const dsp::FirEqError e =
                dsp::design_fir_equalizer(job.config, job.sample_rate, coefficients);
            if (injection == Injection::fail) {
                result.error = "injected design failure";
            } else if (e != dsp::FirEqError::none) {
                result.error = std::string("design failed: ") + dsp::to_string(e);
            } else if (injection == Injection::wrong_length
                       || coefficients.size() != job.expected_taps) {
                result.error = "designed " + std::to_string(coefficients.size())
                    + " taps, prepared filter has " + std::to_string(job.expected_taps);
            } else {
                result.ok = true;
                result.coefficients = std::move(coefficients);
            }
        } catch (const std::bad_alloc&) {
            result.ok = false;
            result.error = "out of memory while designing";
        } catch (const std::exception& ex) {
            result.ok = false;
            result.error = std::string("design error: ") + ex.what();
        } catch (...) {
            result.ok = false;
            result.error = "unknown design error";
        }
        result.design_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - t0).count();

        {
            const std::lock_guard lock(mutex_);
            busy_ = false;
            if (!stop_)
                result_ = std::move(result);
        }
    }
}

} // namespace ciayn::control

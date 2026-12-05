#pragma once

// LiveController: the control thread's owner of the desired configuration
// (M15). Validates change requests, turns them into queued live updates or
// quiescent reconfigurations, runs the FIR design pipeline and resolves
// tickets strictly from what the audio thread has confirmed.
//
// Control thread only. Never blocks (the design worker is the only other
// thread it talks to).
//
// Acknowledgement rule (§4.2): a ticket is resolved only in a confirmation
// step observed from StereoBridge::applied_seq():
//   * normal step: applied_seq advanced from a to b -> tickets whose queued
//     commands have confirm_seq in (a, b];
//   * prepare step: applied_seq reached a prepare marker P (set before the
//     prepare, acknowledged by the first processed block) -> every open
//     ticket with accept_seq <= P.
// Within one step only the last write (by acceptance order) of each
// parameter is credited; a ticket is "applied" if all its parameters were
// credited to it, otherwise "superseded" (naming the credited tickets).

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/eq_designer.hpp>
#include <ciayn/control/event_loop.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/control/tickets.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ciayn::control {

struct ControllerOptions {
    std::string mode{"manual"};             // "manual" | "smart" | "simulator"
    bool inject_worker_start_failure{false};
    std::chrono::milliseconds suspended_after{100};   // no callbacks for this long = suspended
};

// Result of a change request.
struct RequestOutcome {
    bool ok{false};
    std::string code;                       // error code when !ok
    std::string message;
    std::vector<std::string> params;        // e.g. parameters needing reconfigure
    std::uint64_t ticket{0};                // when ok
};

using Change = std::pair<ParamId, ParamValue>;

class LiveController {
public:
    LiveController(backend::StereoBridge& bridge, backend::Preset preset,
                   ControllerOptions options = {});
    ~LiveController();
    LiveController(const LiveController&) = delete;
    LiveController& operator=(const LiveController&) = delete;

    // ---- requests -----------------------------------------------------
    RequestOutcome set_parameters(const std::vector<Change>& changes, bool allow_reconfigure);
    RequestOutcome load_preset(backend::Preset preset, bool allow_reconfigure);

    [[nodiscard]] const Ticket* ticket(std::uint64_t id, bool* expired = nullptr);

    // ---- housekeeping (timer) -------------------------------------------
    struct TickReport {
        backend::ServiceResult service{backend::ServiceResult::idle};
        // A reconfiguration prepared (or failed) since the last tick - also
        // one that completed inside a request: latency may have changed.
        bool prepared{false};
    };
    TickReport tick(Clock::time_point now = Clock::now());

    // True while something needs the fast (5 ms) tick.
    [[nodiscard]] bool busy() const;

    // Shutdown: stops the design worker (joins) and cancels every open
    // ticket (shutting_down). Further requests get shutting_down.
    void shutdown();
    [[nodiscard]] bool shutting_down() const noexcept { return shutting_down_; }

    // ---- state for status / parameters ---------------------------------
    [[nodiscard]] const ChainConfig& desired() const noexcept { return desired_; }
    [[nodiscard]] std::string preset_name() const;
    // True once a request changed values after the last preset load.
    [[nodiscard]] bool preset_modified() const noexcept { return preset_modified_; }
    [[nodiscard]] bool eq_live() const noexcept { return eq_live_; }
    [[nodiscard]] ParamClass effective_class(ParamId id) const noexcept;
    [[nodiscard]] bool param_pending(ParamId id);
    [[nodiscard]] const std::string& mode() const noexcept { return options_.mode; }
    [[nodiscard]] backend::StereoBridge& bridge() noexcept { return bridge_; }
    [[nodiscard]] std::size_t open_tickets() const { return tickets_.open_count(); }
    [[nodiscard]] std::uint64_t tickets_issued() const noexcept { return tickets_.issued(); }

    struct Diagnostics {
        bool reconfigure_in_progress{false};
        double last_reconfigure_ms{-1.0};
        std::uint64_t reconfigures{0};
        std::uint64_t reconfigure_failures{0};
        std::uint64_t compactions{0};
        std::uint64_t busy_rejections{0};
        std::string eq_state{"idle"};
        double last_design_ms{-1.0};
        std::uint64_t designs{0};
        std::uint64_t design_failures{0};
        std::uint64_t stale_designs{0};
        std::uint64_t eq_publishes{0};
        bool engine_failed{false};
        bool suspended{false};
    };
    [[nodiscard]] Diagnostics diagnostics() const;

    // Test hooks.
    EqDesigner& designer() noexcept { return designer_; }

private:
    struct PendingReconfigure {
        std::uint64_t ticket{0};
        ChainConfig previous;
        std::string previous_preset;
        Clock::time_point started;
        bool started_quiescence{false};
    };

    struct EqRequest {
        std::uint64_t ticket{0};
        std::uint64_t job_id{0};
        dsp::FirEqualizerConfig design;
        enum class Stage { waiting, designing, ready, published } stage{Stage::waiting};
        int slot{-1};
        std::vector<float> coefficients;   // a finished design waiting for a free slot
    };

    std::uint64_t next_seq() noexcept { return ++seq_; }
    RequestOutcome reject(const char* code, std::string message, std::vector<std::string> params = {});
    RequestOutcome accept_reconfigure(const ChainConfig& candidate, std::vector<Change> writes,
                                      TicketKind kind, const std::string& preset);
    RequestOutcome accept_eq(const ChainConfig& candidate, std::vector<Change> writes);
    RequestOutcome accept_live(const ChainConfig& candidate, std::vector<Change> writes,
                               TicketKind kind, const std::string& preset);
    bool push_with_compaction(const backend::ControlCommand* cmds, std::size_t n);
    std::vector<dsp::LiveUpdate> live_updates(const ChainConfig& c, const std::vector<Change>& writes) const;

    void step_reconfigure(Clock::time_point now);
    void after_prepare(std::uint64_t prepared_through);
    void step_eq();
    void supersede_unpublished_eq(std::uint64_t by_ticket);
    void resolve(Clock::time_point now);
    void resolve_step(std::vector<Ticket*>& members, Clock::time_point now);
    void cancel_all(const char* reason, bool values_remain, std::uint64_t except = 0);
    void finish(Ticket& t, TicketState state, Clock::time_point now);
    void track_suspension(Clock::time_point now);
    [[nodiscard]] bool suspended() const noexcept { return suspended_; }

    backend::StereoBridge& bridge_;
    ControllerOptions options_;
    ChainConfig desired_;
    backend::Preset preset_;
    bool preset_modified_{false};

    TicketStore tickets_;
    std::uint64_t seq_{0};
    std::uint64_t last_applied_{0};
    std::vector<std::uint64_t> prepare_marks_;   // P values awaiting acknowledgement

    std::optional<PendingReconfigure> reconfigure_;

    EqDesigner designer_;
    bool eq_live_{false};
    std::uint64_t eq_epoch_{1};
    std::uint64_t next_job_id_{1};
    std::optional<EqRequest> eq_latest_;      // newest EQ request not yet published
    std::optional<std::uint64_t> eq_designing_job_;
    std::optional<std::uint64_t> eq_published_ticket_;
    dsp::FirEqualizerConfig eq_effective_;    // design in audio processing (or prepared)

    std::uint64_t last_callbacks_{0};
    Clock::time_point last_callback_change_{};
    bool suspended_{false};
    bool shutting_down_{false};
    bool reprepared_{false};   // reported (and cleared) by the next tick()
    Diagnostics diag_;
};

} // namespace ciayn::control

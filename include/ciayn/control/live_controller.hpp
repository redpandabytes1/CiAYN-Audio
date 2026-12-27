// SPDX-License-Identifier: GPL-3.0-or-later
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
#include <ciayn/control/secure_dir.hpp>
#include <ciayn/control/tickets.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <memory>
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

// What the running configuration is called (M17). Display information:
// the engine validates every value; the label of a custom preset comes
// from the client that loaded or saved it.
struct PresetIdentity {
    enum class Source { factory, custom, unsaved };
    Source source{Source::factory};
    std::string name{"neutral"};   // factory name, custom name, or "unsaved"
    std::string id;                // custom: the preset id
    std::uint64_t revision{0};     // custom
    // unsaved: the custom preset it was detached from
    std::string detached_id;
    std::string detached_name;
    std::string detached_reason;   // "deleted" | "missing" | "replaced"

    static PresetIdentity factory(std::string name)
    {
        PresetIdentity p;
        p.name = std::move(name);
        return p;
    }
    static PresetIdentity custom(std::string id, std::string name, std::uint64_t revision)
    {
        PresetIdentity p;
        p.source = Source::custom;
        p.id = std::move(id);
        p.name = std::move(name);
        p.revision = revision;
        return p;
    }
};

[[nodiscard]] const char* to_string(PresetIdentity::Source s) noexcept;

// Looks at the active custom preset's stored file (M18 §4.7). Implemented
// by the preset library (presets::StoreProbe) and injected by the engine;
// called on the control thread only, at most once per second.
class ActivePresetProbe {
public:
    enum class Verdict {
        unchanged,   // the file is as last verified (not read again)
        changed,     // read and valid: name, revision and config filled in
        invalid,     // present but unreadable, corrupt or incompatible
        missing,     // deleted
        busy,        // the library is being changed: check again later
        unknown      // cannot tell now (an interrupted restore): check again later
    };
    struct Result {
        Verdict verdict{Verdict::unknown};
        std::string name;
        std::uint64_t revision{0};
        ChainConfig config;
    };
    virtual ~ActivePresetProbe() = default;
    virtual Result check(const std::string& id) = 0;
};

// How the startup configuration was chosen (reported by get_status).
struct StartupReport {
    bool present{false};
    std::string requested;   // "startup", "neutral", "custom:<id>", ...
    std::string loaded;      // "neutral" | "demo" | "custom:<id>"
    std::string error;       // why it fell back to neutral
};

class LiveController {
public:
    LiveController(backend::StereoBridge& bridge, backend::Preset preset,
                   ControllerOptions options = {});
    // The chain already holds the configuration named by `identity` (a
    // custom startup preset, M17).
    LiveController(backend::StereoBridge& bridge, PresetIdentity identity, ControllerOptions options = {});
    ~LiveController();
    LiveController(const LiveController&) = delete;
    LiveController& operator=(const LiveController&) = delete;

    // ---- requests -----------------------------------------------------
    RequestOutcome set_parameters(const std::vector<Change>& changes, bool allow_reconfigure);
    RequestOutcome load_preset(backend::Preset preset, bool allow_reconfigure);
    // A complete configuration, applied as one unit (M17): see
    // load_candidate() for the three all-or-nothing paths.
    RequestOutcome load_config(const ChainConfig& config, PresetIdentity identity, bool allow_reconfigure);
    // Identity only, no audio change, no ticket (M17). With `parameters`,
    // they must equal the configured values exactly (else "conflict");
    // without, only the name/revision of the active custom preset change.
    RequestOutcome adopt_preset(PresetIdentity identity, const ChainConfig* parameters);
    // The active custom preset `id` was deleted: the identity becomes
    // "unsaved". Idempotent; an explicit "deleted" replaces the self-check's
    // "missing" for the same id. Any other id: "conflict".
    RequestOutcome detach_preset(const std::string& id, const std::string& reason = "deleted");

    // Self-check (M17): with a preset directory, an active custom preset
    // whose file disappeared is detached ("missing"). At most once per
    // second; call it when serving status.
    void set_preset_dir(Fd dir) noexcept { preset_dir_ = std::move(dir); }
    // With a probe (M18), the self-check also detects a replaced or changed
    // file: content different from what was loaded -> detached
    // ("replaced"); the running values saved elsewhere, or only the name /
    // revision changed -> the identity is refreshed. The audio is never
    // touched. Without one, only deletion is detected (M17).
    void set_preset_probe(std::unique_ptr<ActivePresetProbe> probe) noexcept { probe_ = std::move(probe); }
    void check_active_preset(Clock::time_point now = Clock::now());
    void set_startup_report(StartupReport r) { startup_ = std::move(r); }
    [[nodiscard]] const StartupReport& startup_report() const noexcept { return startup_; }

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
    [[nodiscard]] std::string preset_name() const { return identity_.name; }
    [[nodiscard]] const PresetIdentity& identity() const noexcept { return identity_; }
    // True when the configured values differ (exactly) from the preset
    // loaded or adopted last; always true for an unsaved configuration.
    [[nodiscard]] bool preset_modified() const;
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
        PresetIdentity previous_identity;
        ChainConfig previous_loaded;
        bool previous_first_check{false};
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
    RequestOutcome load_candidate(const ChainConfig& candidate, const PresetIdentity& identity,
                                  bool allow_reconfigure);
    RequestOutcome accept_reconfigure(const ChainConfig& candidate, std::vector<Change> writes,
                                      TicketKind kind, const PresetIdentity* identity);
    RequestOutcome accept_eq(const ChainConfig& candidate, std::vector<Change> writes);
    RequestOutcome accept_live(const ChainConfig& candidate, std::vector<Change> writes,
                               TicketKind kind, const PresetIdentity* identity);
    RequestOutcome accept_composite(const ChainConfig& candidate, std::vector<Change> writes,
                                    const PresetIdentity& identity);
    void step_composite();
    void drop_composite();
    void first_prepare_check();
    void set_identity(const PresetIdentity& identity, const ChainConfig& loaded);
    void label_ticket(Ticket& t, const PresetIdentity& identity) const;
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
    PresetIdentity identity_;
    ChainConfig loaded_;                 // configuration of the preset loaded / adopted last
    StartupReport startup_;
    bool first_prepare_checked_{false};
    Fd preset_dir_;
    std::unique_ptr<ActivePresetProbe> probe_;
    Clock::time_point last_preset_check_{};

    // A preset whose EQ differs, staged until its design is ready (M17):
    // then the EQ switch and every live update go out as one batch.
    struct PendingComposite {
        std::uint64_t ticket{0};
        ChainConfig candidate;
        PresetIdentity identity;
        std::uint64_t job_id{0};
        enum class Stage { waiting, designing, ready } stage{Stage::waiting};
        int slot{-1};
        std::vector<float> coefficients;
    };
    std::optional<PendingComposite> composite_;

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

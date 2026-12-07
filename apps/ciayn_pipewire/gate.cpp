// SPDX-License-Identifier: GPL-3.0-or-later
#include "gate.hpp"

#include <pipewire/pipewire.h>

#include <spa/utils/dict.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <thread>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace ciayn::app::gate {

namespace {

constexpr int kTimeoutSeconds = 5;

class FileLock {
public:
    bool acquire(const std::string& path, int timeout_s)
    {
        fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0)
            return false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
        while (flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            if (errno != EWOULDBLOCK || std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return true;
    }
    ~FileLock()
    {
        if (fd_ >= 0)
            close(fd_);
    }

private:
    int fd_{-1};
};

Props to_props(const spa_dict* dict)
{
    Props out;
    if (dict == nullptr)
        return out;
    const spa_dict_item* item;
    spa_dict_for_each(item, dict) {
        if (item->key != nullptr && item->value != nullptr)
            out[item->key] = item->value;
    }
    return out;
}

// One PipeWire connection listing the nodes named ciayn-audio-sink with
// their info properties (ciayn.gate is an info property, not a global one).
class Client {
public:
    Client()
    {
        loop_ = pw_main_loop_new(nullptr);
        if (loop_ == nullptr)
            return;
        context_ = pw_context_new(pw_main_loop_get_loop(loop_), nullptr, 0);
        if (context_ != nullptr) {
            errno = 0;
            core_ = pw_context_connect(context_, nullptr, 0);
            if (core_ == nullptr)
                connect_errno_ = errno;
        }
        if (core_ == nullptr)
            return;
        static constexpr pw_core_events core_events = [] {
            pw_core_events e{};
            e.version = PW_VERSION_CORE_EVENTS;
            e.done = on_done;
            e.error = on_error;
            return e;
        }();
        pw_core_add_listener(core_, &core_listener_, &core_events, this);
        registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
        static constexpr pw_registry_events registry_events = [] {
            pw_registry_events e{};
            e.version = PW_VERSION_REGISTRY_EVENTS;
            e.global = on_global;
            e.global_remove = on_global_remove;
            return e;
        }();
        pw_registry_add_listener(registry_, &registry_listener_, &registry_events, this);
        timer_ = pw_loop_add_timer(pw_main_loop_get_loop(loop_), on_timeout, this);
    }

    ~Client()
    {
        nodes_.clear();   // proxies (and their listeners) before the core
        if (registry_ != nullptr) {
            spa_hook_remove(&registry_listener_);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
        }
        if (core_ != nullptr) {
            spa_hook_remove(&core_listener_);
            pw_core_disconnect(core_);   // created gates linger (object.linger)
        }
        if (context_ != nullptr)
            pw_context_destroy(context_);
        if (loop_ != nullptr)
            pw_main_loop_destroy(loop_);
    }

    bool connected() const { return core_ != nullptr && registry_ != nullptr && timer_ != nullptr; }
    const std::string& error() const { return error_; }
    int connect_errno() const { return connect_errno_; }
    bool disconnected() const { return disconnected_; }
    bool timed_out() const { return timed_out_; }

    // Waits for the server to process everything sent so far (and for the
    // events that result); two rounds also cover bind + info.
    bool roundtrip(int rounds = 2)
    {
        for (int i = 0; i < rounds; ++i) {
            pending_ = pw_core_sync(core_, PW_ID_CORE, pending_);
            done_ = false;
            timespec timeout{};
            timeout.tv_sec = kTimeoutSeconds;
            timespec zero{};
            pw_loop_update_timer(pw_main_loop_get_loop(loop_), timer_, &timeout, &zero, false);
            pw_main_loop_run(loop_);
            pw_loop_update_timer(pw_main_loop_get_loop(loop_), timer_, &zero, &zero, false);
            if (!done_)
                return false;
        }
        return !failed_;
    }

    std::vector<Node> gates() const
    {
        std::vector<Node> out;
        for (const auto& n : nodes_) {
            if (n->have_info && is_gate(n->props))
                out.push_back({n->id, n->serial, n->props});
        }
        return out;
    }

    bool create(const std::vector<std::pair<std::string, std::string>>& props)
    {
        std::vector<spa_dict_item> items;
        items.reserve(props.size());
        for (const auto& [k, v] : props)
            items.push_back(SPA_DICT_ITEM_INIT(k.c_str(), v.c_str()));
        const spa_dict dict = SPA_DICT_INIT(items.data(), static_cast<std::uint32_t>(items.size()));
        created_ = static_cast<pw_proxy*>(
            pw_core_create_object(core_, "adapter", PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &dict, 0));
        return created_ != nullptr;
    }

    void destroy(std::uint32_t id) { pw_registry_destroy(registry_, id); }

private:
    struct NodeRef {
        Client* owner{nullptr};
        std::uint32_t id{0};
        std::uint64_t serial{0};
        Props props;
        bool have_info{false};
        pw_proxy* proxy{nullptr};
        spa_hook listener{};
        ~NodeRef()
        {
            if (proxy != nullptr) {
                spa_hook_remove(&listener);
                pw_proxy_destroy(proxy);
            }
        }
    };

    static void on_done(void* data, std::uint32_t id, int seq)
    {
        auto* c = static_cast<Client*>(data);
        if (id == PW_ID_CORE && seq == c->pending_) {
            c->done_ = true;
            pw_main_loop_quit(c->loop_);
        }
    }

    static void on_error(void* data, std::uint32_t id, int /*seq*/, int res, const char* message)
    {
        auto* c = static_cast<Client*>(data);
        c->failed_ = true;
        c->error_ = std::string(message != nullptr ? message : "PipeWire error") + " (object "
                    + std::to_string(id) + ", " + std::strerror(-res) + ")";
        if (id == PW_ID_CORE && (res == -EPIPE || res == -ECONNRESET || res == -ENOTCONN))
            c->disconnected_ = true;
        if (id == PW_ID_CORE)
            pw_main_loop_quit(c->loop_);
    }

    static void on_timeout(void* data, std::uint64_t)
    {
        auto* c = static_cast<Client*>(data);
        c->error_ = "PipeWire did not answer within " + std::to_string(kTimeoutSeconds) + " s";
        c->timed_out_ = true;
        pw_main_loop_quit(c->loop_);
    }

    static void on_node_info(void* data, const pw_node_info* info)
    {
        auto* n = static_cast<NodeRef*>(data);
        if (info == nullptr || (info->change_mask & PW_NODE_CHANGE_MASK_PROPS) == 0)
            return;
        n->props = to_props(info->props);
        n->have_info = true;
        const auto it = n->props.find("object.serial");
        if (it != n->props.end())
            n->serial = std::strtoull(it->second.c_str(), nullptr, 10);
    }

    static void on_global(void* data, std::uint32_t id, std::uint32_t /*permissions*/, const char* type,
                          std::uint32_t /*version*/, const spa_dict* props)
    {
        auto* c = static_cast<Client*>(data);
        if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || props == nullptr)
            return;
        const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (name == nullptr || std::strcmp(name, kName) != 0)
            return;
        auto ref = std::make_unique<NodeRef>();
        ref->owner = c;
        ref->id = id;
        if (const char* serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL))
            ref->serial = std::strtoull(serial, nullptr, 10);
        ref->proxy = static_cast<pw_proxy*>(
            pw_registry_bind(c->registry_, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
        if (ref->proxy == nullptr)
            return;
        static constexpr pw_node_events node_events = [] {
            pw_node_events e{};
            e.version = PW_VERSION_NODE_EVENTS;
            e.info = on_node_info;
            return e;
        }();
        pw_proxy_add_object_listener(ref->proxy, &ref->listener, &node_events, ref.get());
        c->nodes_.push_back(std::move(ref));
    }

    static void on_global_remove(void* data, std::uint32_t id)
    {
        auto* c = static_cast<Client*>(data);
        std::erase_if(c->nodes_, [id](const std::unique_ptr<NodeRef>& n) { return n->id == id; });
    }

    pw_main_loop* loop_{nullptr};
    pw_context* context_{nullptr};
    pw_core* core_{nullptr};
    pw_registry* registry_{nullptr};
    spa_hook core_listener_{};
    spa_hook registry_listener_{};
    spa_source* timer_{nullptr};
    pw_proxy* created_{nullptr};
    std::vector<std::unique_ptr<NodeRef>> nodes_;
    int pending_{0};
    bool done_{false};
    bool failed_{false};
    bool disconnected_{false};
    bool timed_out_{false};
    int connect_errno_{0};
    std::string error_;
};

std::string json_escape(const std::string& s)
{
    std::string out;
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += ch;
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else {
            out += ch;
        }
    }
    return out;
}

std::string gate_json(const Node& n)
{
    return "{\"id\":" + std::to_string(n.id) + ",\"serial\":" + std::to_string(n.serial) + ",\"instance\":\""
           + json_escape(n.props.count("ciayn.gate.instance") ? n.props.at("ciayn.gate.instance") : "")
           + "\",\"valid\":" + (valid(n.props) ? "true" : "false") + ",\"target\":\""
           + json_escape(target_of(n.props)) + "\"}";
}

} // namespace

std::string lock_path()
{
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime != nullptr && runtime[0] == '/')
        return std::string(runtime) + "/ciayn-audio-gate.lock";
    return "/tmp/ciayn-audio-gate-" + std::to_string(getuid()) + ".lock";
}

namespace {

std::string connect_reason(const Client& c)
{
    if (!c.error().empty())
        return c.error();
    if (c.connect_errno() != 0)
        return std::string("cannot connect to the PipeWire server (") + std::strerror(c.connect_errno()) + ")";
    return "cannot connect to the PipeWire server";
}

// Connects and syncs, retrying only transient "PipeWire not ready yet"
// failures (gate_model.hpp: classify_connect, next_delay). Nothing is
// changed and no lock is held while waiting.
std::unique_ptr<Client> connect_with_retry(EnsureResult& r)
{
    const Backoff backoff;
    const auto start = std::chrono::steady_clock::now();
    for (int attempt = 1;; ++attempt) {
        r.attempts = attempt;
        auto client = std::make_unique<Client>();
        const bool connected = client->connected();
        const bool synced = connected && client->roundtrip();
        const Failure f = classify_connect(connected, client->connect_errno(), synced, client->disconnected(),
                                           client->timed_out());
        if (f == Failure::none)
            return client;
        const std::string reason = connect_reason(*client);
        const int elapsed_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::steady_clock::now() - start).count());
        if (f == Failure::genuine) {
            r.error = reason;
            return nullptr;
        }
        const std::optional<int> delay = next_delay(backoff, attempt, elapsed_ms);
        if (!delay) {
            char secs[32];
            std::snprintf(secs, sizeof(secs), "%.1f", elapsed_ms / 1000.0);
            r.error = "PipeWire not available after " + std::to_string(attempt) + " attempts in " + secs
                      + " s: " + reason;
            return nullptr;
        }
        std::fprintf(stderr, "[CiAYN] Gate: PipeWire not ready (%s); attempt %d, retrying in %d ms\n",
                     reason.c_str(), attempt, *delay);
        client.reset();
        std::this_thread::sleep_for(std::chrono::milliseconds(*delay));
    }
}

} // namespace

EnsureResult ensure(const std::optional<std::string>& smart_target)
{
    EnsureResult r;
    std::unique_ptr<Client> connection = connect_with_retry(r);
    if (!connection)
        return r;
    FileLock lock;
    if (!lock.acquire(lock_path(), 10)) {
        r.error = "cannot take the gate lock " + lock_path();
        return r;
    }
    Client& client = *connection;
    // Fresh state under the lock (another ensure may have changed the gates).
    // Nothing was changed yet: a failure here is reported, not retried (the
    // server answered a moment ago).
    if (!client.roundtrip()) {
        r.error = connect_reason(client);
        return r;
    }
    const Plan plan = plan_ensure(client.gates(), smart_target);
    for (const std::uint32_t id : plan.destroy)
        client.destroy(id);
    r.destroyed = plan.destroy;
    std::string instance;
    if (plan.create) {
        instance = new_instance();
        bool fault = false;
#ifdef CIAYN_TEST_HOOKS
        if (const char* f = std::getenv("CIAYN_TEST_FAULT"); f != nullptr && std::strcmp(f, "gate-create-fail") == 0) {
            std::fprintf(stderr, "[CiAYN] TEST HOOK: fault 'gate-create-fail' injected.\n");
            fault = true;
        }
#endif
        if (fault || !client.create(properties(instance, smart_target))) {
            r.error = "cannot create the gate";
            return r;
        }
        r.created = true;
    }
    if (!client.roundtrip()) {
        r.error = client.error().empty() ? "the gate could not be created" : client.error();
        return r;
    }
    // Verify: exactly one valid gate, the kept or the new one.
    const auto now = client.gates();
    if (now.size() != 1 || !valid(now.front().props) || target_of(now.front().props) != smart_target.value_or("")
        || (plan.keep && now.front().id != *plan.keep)
        || (plan.create && now.front().props.at("ciayn.gate.instance") != instance)) {
        r.error = "gate verification failed (" + std::to_string(now.size()) + " gates)";
        return r;
    }
    r.ok = true;
    r.id = now.front().id;
    r.serial = now.front().serial;
    r.instance = now.front().props.at("ciayn.gate.instance");
    return r;
}

int run_gate_command(const std::string& command, const std::optional<std::string>& smart_target)
{
    if (command == "ensure") {
        const EnsureResult r = ensure(smart_target);
        if (!r.ok) {
            std::printf("{\"ok\":false,\"error\":\"%s\",\"attempts\":%d}\n", json_escape(r.error).c_str(),
                        r.attempts);
            std::fprintf(stderr, "[CiAYN] Gate: %s\n", r.error.c_str());
            return 1;
        }
        std::string destroyed;
        for (const auto id : r.destroyed)
            destroyed += (destroyed.empty() ? "" : ",") + std::to_string(id);
        std::printf("{\"ok\":true,\"id\":%u,\"serial\":%llu,\"instance\":\"%s\",\"created\":%s,\"destroyed\":[%s],"
                    "\"attempts\":%d}\n",
                    r.id, static_cast<unsigned long long>(r.serial), r.instance.c_str(),
                    r.created ? "true" : "false", destroyed.c_str(), r.attempts);
        return 0;
    }
    if (command != "remove" && command != "status") {
        std::fprintf(stderr, "--gate needs ensure, remove or status\n");
        return 2;
    }
    FileLock lock;
    if (command == "remove" && !lock.acquire(lock_path(), 10)) {
        std::printf("{\"ok\":false,\"error\":\"cannot take the gate lock\"}\n");
        return 1;
    }
    Client client;
    if (!client.connected() || !client.roundtrip()) {
        const std::string e = client.error().empty() ? "cannot connect to the PipeWire server" : client.error();
        std::printf("{\"ok\":false,\"error\":\"%s\"}\n", json_escape(e).c_str());
        return 1;
    }
    if (command == "remove") {
        const auto found = client.gates();
        for (const Node& n : found)
            client.destroy(n.id);
        if (!client.roundtrip() || !client.gates().empty()) {
            std::printf("{\"ok\":false,\"error\":\"gate removal failed\"}\n");
            return 1;
        }
        std::printf("{\"ok\":true,\"removed\":%zu}\n", found.size());
        return 0;
    }
    std::string list;
    const auto found = client.gates();
    for (const Node& n : found)
        list += (list.empty() ? "" : ",") + gate_json(n);
    std::printf("{\"ok\":true,\"count\":%zu,\"gates\":[%s]}\n", found.size(), list.c_str());
    return 0;
}

} // namespace ciayn::app::gate

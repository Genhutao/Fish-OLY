#include <oly/app/startup_config.hpp>
#include <oly/app/supervisor_config.hpp>
#include <oly/app/supervisor_policy.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace sup = oly::app::supervisor;
using sup::ActionKind;
using sup::Role;

using Env = std::map<std::string, std::string, std::less<>>;

struct Lookup {
    const Env& values;
    std::optional<std::string_view> operator()(const std::string_view name) const {
        const auto it = values.find(name);
        if (it == values.end()) return std::nullopt;
        return std::string_view{it->second};
    }
};

sup::PolicyConfig test_policy() {
    sup::PolicyConfig policy;
    policy.backoff_base_ms = 100;
    policy.backoff_max_ms = 250;
    policy.stable_after_ms = 1000;
    policy.shutdown_grace_ms = 200;
    policy.max_consecutive_failures = 4;
    return policy;
}

bool same_action(const sup::Action& action, const ActionKind kind, const Role role) {
    return action.kind == kind && action.role == role;
}

std::vector<sup::Action> tick(sup::Supervisor& supervisor, const std::uint64_t now,
                              const std::vector<sup::ChildExit>& exits = {}) {
    return supervisor.tick(now, exits);
}

// Starts both roles at t=1000 (worker first, then server) and asserts the normal shape.
void start_both(sup::Supervisor& supervisor) {
    auto actions = tick(supervisor, 1000);
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::start, Role::worker));
    supervisor.note_spawned(Role::worker, 1000);
    actions = tick(supervisor, 1000);
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::start, Role::server));
    supervisor.note_spawned(Role::server, 1000);
    REQUIRE(tick(supervisor, 1000).empty());
}

} // namespace

TEST_CASE("supervisor policy starts worker before server and stays quiet when healthy",
          "[unit][app][supervisor]") {
    sup::Supervisor supervisor{test_policy()};
    REQUIRE_FALSE(supervisor.finished());
    REQUIRE_FALSE(supervisor.stopping());
    REQUIRE_FALSE(supervisor.next_deadline_ms().has_value());
    REQUIRE(supervisor.exit_code() == 0);

    auto actions = tick(supervisor, 1000);
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::start, Role::worker));

    // A spawn in flight blocks the next start even if ticked again.
    REQUIRE(tick(supervisor, 1001).empty());
    supervisor.note_spawned(Role::worker, 1001);

    actions = tick(supervisor, 1002);
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::start, Role::server));
    supervisor.note_spawned(Role::server, 1002);

    REQUIRE(tick(supervisor, 50000).empty());
    REQUIRE_FALSE(supervisor.finished());
    REQUIRE_FALSE(supervisor.next_deadline_ms().has_value());
    // An unexpected exit 0 is still an anomaly: it schedules a bounded restart.
    REQUIRE(tick(supervisor, 50001, {{Role::worker, 0}}).empty());
    REQUIRE(supervisor.consecutive_failures(Role::worker) == 1);
    REQUIRE_FALSE(supervisor.stopping());
    REQUIRE(supervisor.next_deadline_ms() == std::optional<std::uint64_t>{50101});
}

TEST_CASE("supervisor policy restarts crashes with capped exponential backoff",
          "[unit][app][supervisor]") {
    auto policy = test_policy();
    policy.max_consecutive_failures = 16;
    sup::Supervisor supervisor{policy};
    start_both(supervisor);

    // First failure: delay = 100 ms.
    auto actions = tick(supervisor, 1500, {{Role::server, 1}});
    REQUIRE(actions.empty());
    REQUIRE(supervisor.consecutive_failures(Role::server) == 1);
    REQUIRE(supervisor.next_deadline_ms() == std::optional<std::uint64_t>{1600});
    REQUIRE(tick(supervisor, 1599).empty());
    actions = tick(supervisor, 1600);
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::start, Role::server));
    supervisor.note_spawned(Role::server, 1600);

    // Second failure after an unstable run: delay = 200 ms.
    actions = tick(supervisor, 1601, {{Role::server, 1}});
    REQUIRE(actions.empty());
    REQUIRE(supervisor.consecutive_failures(Role::server) == 2);
    REQUIRE(supervisor.next_deadline_ms() == std::optional<std::uint64_t>{1801});
    actions = tick(supervisor, 1801);
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::start, Role::server));
    supervisor.note_spawned(Role::server, 1801);

    // Third failure: delay capped at 250 ms (not 400).
    actions = tick(supervisor, 1802, {{Role::server, 1}});
    REQUIRE(actions.empty());
    REQUIRE(supervisor.consecutive_failures(Role::server) == 3);
    REQUIRE(supervisor.next_deadline_ms() == std::optional<std::uint64_t>{2052});
    actions = tick(supervisor, 2052);
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::start, Role::server));
    supervisor.note_spawned(Role::server, 2052);

    // A run lasting the stability window resets the failure streak before counting.
    actions = tick(supervisor, 3052, {{Role::server, 1}});
    REQUIRE(actions.empty());
    REQUIRE(supervisor.consecutive_failures(Role::server) == 1);
    REQUIRE(supervisor.next_deadline_ms() == std::optional<std::uint64_t>{3152});
    REQUIRE_FALSE(supervisor.stopping());

    // Duplicate exit notifications after the child is already pending do not re-count.
    actions = tick(supervisor, 3060, {{Role::server, 1}});
    REQUIRE(actions.empty());
    REQUIRE(supervisor.consecutive_failures(Role::server) == 1);
}

TEST_CASE("supervisor policy stops with runtime failure after the crash-loop limit",
          "[unit][app][supervisor]") {
    auto policy = test_policy();
    policy.max_consecutive_failures = 3;
    sup::Supervisor supervisor{policy};
    start_both(supervisor);

    // Failure 1 at 1100 -> restart at 1200.
    REQUIRE(tick(supervisor, 1100, {{Role::server, 1}}).empty());
    REQUIRE(tick(supervisor, 1200).size() == 1);
    supervisor.note_spawned(Role::server, 1200);
    // Failure 2 at 1201 -> restart at 1401.
    REQUIRE(tick(supervisor, 1201, {{Role::server, 1}}).empty());
    REQUIRE(tick(supervisor, 1401).size() == 1);
    supervisor.note_spawned(Role::server, 1401);
    // Failure 3 at 1402 reaches the limit: stop the worker, keep the failure exit code.
    const auto actions = tick(supervisor, 1402, {{Role::server, 1}});
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));
    REQUIRE(supervisor.stopping());
    REQUIRE(supervisor.exit_code() == 1);

    // Grace expiry kills the unresponsive worker.
    REQUIRE(tick(supervisor, 1601).empty());
    const auto kill = tick(supervisor, 1602);
    REQUIRE(kill.size() == 1);
    REQUIRE(same_action(kill[0], ActionKind::kill, Role::worker));
    REQUIRE(supervisor.exit_code() == 1);

    // Once the killed worker is observed exiting, the supervisor finishes.
    REQUIRE(tick(supervisor, 1700, {{Role::worker, 1}}).empty());
    REQUIRE(supervisor.finished());
    REQUIRE(supervisor.exit_code() == 1);
}

TEST_CASE("supervisor policy treats child configuration rejection as fatal without restart",
          "[unit][app][supervisor]") {
    SECTION("worker rejects configuration while server runs") {
        sup::Supervisor supervisor{test_policy()};
        start_both(supervisor);
        const auto actions = tick(supervisor, 1100, {{Role::worker, sup::config_rejected_exit}});
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::stop, Role::server));
        REQUIRE(supervisor.stopping());
        REQUIRE(supervisor.exit_code() == 2);

        REQUIRE(tick(supervisor, 1200, {{Role::server, 0}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 2);
    }
    SECTION("server rejects configuration while worker runs") {
        sup::Supervisor supervisor{test_policy()};
        start_both(supervisor);
        const auto actions = tick(supervisor, 1100, {{Role::server, sup::config_rejected_exit}});
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));
        REQUIRE(supervisor.exit_code() == 2);
        REQUIRE(tick(supervisor, 1200, {{Role::worker, 0}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 2);
    }
    SECTION("grace expiry after configuration rejection keeps exit code 2") {
        sup::Supervisor supervisor{test_policy()};
        start_both(supervisor);
        REQUIRE(tick(supervisor, 1100, {{Role::worker, sup::config_rejected_exit}}).size() == 1);
        REQUIRE(tick(supervisor, 1299).empty());
        const auto kill = tick(supervisor, 1300);
        REQUIRE(kill.size() == 1);
        REQUIRE(same_action(kill[0], ActionKind::kill, Role::server));
        REQUIRE(tick(supervisor, 1400, {{Role::server, 1}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 2);
    }
}

TEST_CASE("supervisor policy stops server before worker and reports clean shutdown",
          "[unit][app][supervisor]") {
    sup::Supervisor supervisor{test_policy()};
    start_both(supervisor);

    supervisor.request_stop(1500);
    REQUIRE(supervisor.stopping());
    supervisor.request_stop(1550); // idempotent, does not reset timers
    auto actions = tick(supervisor, 1500);
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::stop, Role::server));

    // Server has the full grace window from 1500; a later request does not move it.
    REQUIRE(tick(supervisor, 1699).empty());
    actions = tick(supervisor, 1700, {{Role::server, 0}});
    REQUIRE(actions.size() == 1);
    REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));

    REQUIRE(tick(supervisor, 1800, {{Role::worker, 0}}).empty());
    REQUIRE(supervisor.finished());
    REQUIRE(supervisor.exit_code() == 0);
    REQUIRE(supervisor.next_deadline_ms() == std::nullopt);
    REQUIRE(tick(supervisor, 99999).empty());
}

TEST_CASE("supervisor policy enforces grace windows, kill confirmation and unclean exits",
          "[unit][app][supervisor]") {
    SECTION("grace expiry kills the role and marks failure") {
        sup::Supervisor supervisor{test_policy()};
        start_both(supervisor);
        supervisor.request_stop(1500);
        REQUIRE(tick(supervisor, 1500).size() == 1);
        REQUIRE(tick(supervisor, 1699).empty());
        auto actions = tick(supervisor, 1700);
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::kill, Role::server));
        REQUIRE(supervisor.next_deadline_ms() == std::optional<std::uint64_t>{6700});

        actions = tick(supervisor, 1800, {{Role::server, 1}});
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));
        REQUIRE(tick(supervisor, 1900, {{Role::worker, 0}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 1);
    }
    SECTION("unresponsive killed role is confirmed after the bounded window") {
        sup::Supervisor supervisor{test_policy()};
        start_both(supervisor);
        supervisor.request_stop(1500);
        REQUIRE(tick(supervisor, 1500).size() == 1);
        REQUIRE(tick(supervisor, 1700).size() == 1); // kill server
        REQUIRE(tick(supervisor, 6699).empty());
        auto actions = tick(supervisor, 6700); // kill confirmation window elapsed
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));
        REQUIRE(tick(supervisor, 6800, {{Role::worker, 0}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 1);
    }
    SECTION("nonzero exit during requested shutdown reports failure") {
        sup::Supervisor supervisor{test_policy()};
        start_both(supervisor);
        supervisor.request_stop(1500);
        REQUIRE(tick(supervisor, 1500).size() == 1);
        auto actions = tick(supervisor, 1600, {{Role::server, 1}});
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));
        REQUIRE(tick(supervisor, 1700, {{Role::worker, 0}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 1);
    }
    SECTION("stop request during a restart backoff skips the pending role") {
        sup::Supervisor supervisor{test_policy()};
        start_both(supervisor);
        REQUIRE(tick(supervisor, 1500, {{Role::server, 1}}).empty());
        REQUIRE(supervisor.next_deadline_ms() == std::optional<std::uint64_t>{1600});
        supervisor.request_stop(1550);
        const auto actions = tick(supervisor, 1550);
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));
        REQUIRE(tick(supervisor, 1600).empty()); // never restarts the pending server
        REQUIRE(tick(supervisor, 1650, {{Role::worker, 0}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 0);
    }
    SECTION("stop before initial start finishes cleanly with no children") {
        sup::Supervisor supervisor{test_policy()};
        supervisor.request_stop(900);
        REQUIRE(tick(supervisor, 900).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 0);
    }
}

TEST_CASE("supervisor policy handles spawn failures as runtime failures",
          "[unit][app][supervisor]") {
    SECTION("first child fails to spawn") {
        sup::Supervisor supervisor{test_policy()};
        auto actions = tick(supervisor, 1000);
        REQUIRE(actions.size() == 1);
        supervisor.note_spawn_failed(Role::worker, 1001);
        REQUIRE(supervisor.stopping());
        REQUIRE(supervisor.exit_code() == 1);
        REQUIRE(tick(supervisor, 1002).empty()); // server never starts
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 1);
    }
    SECTION("second child fails to spawn after the first is running") {
        sup::Supervisor supervisor{test_policy()};
        auto actions = tick(supervisor, 1000);
        REQUIRE(actions.size() == 1);
        supervisor.note_spawned(Role::worker, 1000);
        actions = tick(supervisor, 1001);
        REQUIRE(actions.size() == 1);
        supervisor.note_spawn_failed(Role::server, 1001);
        REQUIRE(supervisor.exit_code() == 1);
        actions = tick(supervisor, 1002);
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));
        REQUIRE(tick(supervisor, 1010, {{Role::worker, 0}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 1);
    }
    SECTION("late spawn confirmation after a stop request still gets stopped") {
        sup::Supervisor supervisor{test_policy()};
        auto actions = tick(supervisor, 1000);
        REQUIRE(actions.size() == 1);
        supervisor.request_stop(1001);
        // Spawn had already been issued; the child is now running and must be drained.
        supervisor.note_spawned(Role::worker, 1001);
        actions = tick(supervisor, 1001);
        REQUIRE(actions.size() == 1);
        REQUIRE(same_action(actions[0], ActionKind::stop, Role::worker));
        REQUIRE(tick(supervisor, 1010, {{Role::worker, 0}}).empty());
        REQUIRE(supervisor.finished());
        REQUIRE(supervisor.exit_code() == 0);
    }
}

TEST_CASE("supervisor configuration defaults and overrides are strict",
          "[unit][app][supervisor]") {
    const Env empty;
    auto config = sup::parse_config(Lookup{empty});
    REQUIRE(config.policy.backoff_base_ms == 250);
    REQUIRE(config.policy.backoff_max_ms == 30000);
    REQUIRE(config.policy.stable_after_ms == 10000);
    REQUIRE(config.policy.shutdown_grace_ms == 30000);
    REQUIRE(config.policy.max_consecutive_failures == 8);
    REQUIRE_FALSE(config.child_dir.has_value());

    const Env custom{
        {"OLY_SUPERVISOR_CHILD_DIR", "C:/opt/oly/bin"},
        {"OLY_SUPERVISOR_BACKOFF_BASE_MS", "20"},
        {"OLY_SUPERVISOR_BACKOFF_MAX_MS", "400"},
        {"OLY_SUPERVISOR_STABLE_MS", "100"},
        {"OLY_SUPERVISOR_GRACE_MS", "1000"},
        {"OLY_SUPERVISOR_MAX_FAILURES", "1"},
    };
    config = sup::parse_config(Lookup{custom});
    REQUIRE(config.policy.backoff_base_ms == 20);
    REQUIRE(config.policy.backoff_max_ms == 400);
    REQUIRE(config.policy.stable_after_ms == 100);
    REQUIRE(config.policy.shutdown_grace_ms == 1000);
    REQUIRE(config.policy.max_consecutive_failures == 1);
    REQUIRE(config.child_dir.has_value());
    REQUIRE(config.child_dir->generic_string() == "C:/opt/oly/bin");

    const Env extremes{
        {"OLY_SUPERVISOR_BACKOFF_BASE_MS", "10"},
        {"OLY_SUPERVISOR_BACKOFF_MAX_MS", "600000"},
        {"OLY_SUPERVISOR_STABLE_MS", "3600000"},
        {"OLY_SUPERVISOR_GRACE_MS", "600000"},
        {"OLY_SUPERVISOR_MAX_FAILURES", "64"},
    };
    config = sup::parse_config(Lookup{extremes});
    REQUIRE(config.policy.backoff_base_ms == 10);
    REQUIRE(config.policy.backoff_max_ms == 600000);
    REQUIRE(config.policy.stable_after_ms == 3600000);
    REQUIRE(config.policy.shutdown_grace_ms == 600000);
    REQUIRE(config.policy.max_consecutive_failures == 64);
}

TEST_CASE("supervisor configuration rejects out-of-range and contradictory values",
          "[unit][app][supervisor]") {
    const auto reject = [](const Env& env) {
        REQUIRE_THROWS_AS(sup::parse_config(Lookup{env}), std::invalid_argument);
    };
    for (const char* const value : {"", "abc", "9", "10x", "-1", "60001"}) {
        INFO("base=" << value);
        reject({{"OLY_SUPERVISOR_BACKOFF_BASE_MS", value}});
    }
    for (const char* const value : {"", "abc", "9", "600001"}) {
        INFO("max=" << value);
        reject({{"OLY_SUPERVISOR_BACKOFF_MAX_MS", value}});
    }
    reject({{"OLY_SUPERVISOR_BACKOFF_BASE_MS", "500"},
            {"OLY_SUPERVISOR_BACKOFF_MAX_MS", "400"}});
    for (const char* const value : {"", "99", "3600001"}) {
        INFO("stable=" << value);
        reject({{"OLY_SUPERVISOR_STABLE_MS", value}});
    }
    for (const char* const value : {"", "99", "600001"}) {
        INFO("grace=" << value);
        reject({{"OLY_SUPERVISOR_GRACE_MS", value}});
    }
    for (const char* const value : {"", "0", "65"}) {
        INFO("failures=" << value);
        reject({{"OLY_SUPERVISOR_MAX_FAILURES", value}});
    }
    reject({{"OLY_SUPERVISOR_CHILD_DIR", ""}});
    // Diagnostics carry the key name and never the rejected value.
    try {
        (void)sup::parse_config(Lookup{{{"OLY_SUPERVISOR_GRACE_MS", "12"}}});
        FAIL("expected rejection");
    } catch (const std::invalid_argument& error) {
        const std::string message{error.what()};
        REQUIRE(message.find("OLY_SUPERVISOR_GRACE_MS") != std::string::npos);
        REQUIRE(message.find("12") == std::string::npos);
    }
}

TEST_CASE("supervisor usage selectors reuse strict startup parsing with its own name",
          "[unit][app][supervisor]") {
    using oly::app::startup::parse_options;
    std::vector<std::string_view> args{"--demo", "9090", "data-root"};
    const auto options = parse_options(args, nullptr, "oly-supervisor");
    REQUIRE(options.demo);
    REQUIRE(options.port == 9090);
    REQUIRE(options.root_dir == "data-root");
    try {
        std::vector<std::string_view> bad{"--bogus"};
        (void)parse_options(bad, nullptr, "oly-supervisor");
        FAIL("expected rejection");
    } catch (const std::invalid_argument& error) {
        const std::string message{error.what()};
        REQUIRE(message.find("oly-supervisor") != std::string::npos);
    }
    try {
        std::vector<std::string_view> conflict{"--demo"};
        (void)parse_options(conflict, "0", "oly-supervisor");
        FAIL("expected rejection");
    } catch (const std::invalid_argument& error) {
        REQUIRE(std::string{error.what()}.find("OLY_DEMO") != std::string::npos);
    }
    std::vector<std::string_view> help{"--help"};
    REQUIRE(parse_options(help, nullptr, "oly-supervisor").help);
}

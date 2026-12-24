// OLY · app —— 双进程编排的纯策略状态机（无 OS/线程/IO 依赖）。
//
// `oly-supervisor` 托管 `oly-task-worker` 与 `oly-server` 两个子进程：
//   · 启动序 worker → server；停机序 server → worker（先停新受理，再收束执行车道）。
//   · 子进程异常退出按指数退避重启；连续失败达到上限视为崩溃循环并整体停机。
//   · 子进程以退出码 2 拒绝配置（`startup configuration rejected` / invalid config）
//     时不重启，停止另一子进程并以 2 退出。
//   · 停机请求幂等；server 与 worker 各自在宽限期内优雅退出，超时则强制终止并记失败。
// 状态机只接收单调毫秒时钟、退出事件与显式调用，返回要执行的动作；OS 进程、
// 信号与控制台事件由入口层负责，便于单元测试穷举时序而不启动真实进程。
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace oly::app::supervisor {

enum class Role : std::size_t { worker = 0, server = 1 };
inline constexpr std::size_t role_count = 2;
inline constexpr std::array<Role, role_count> start_order{Role::worker, Role::server};
inline constexpr std::array<Role, role_count> stop_order{Role::server, Role::worker};

// 子进程以该退出码表示"配置非法"（与 `oly-server`/`oly-task-worker` 入口一致）。
inline constexpr std::uint32_t config_rejected_exit = 2;

// 强制终止后等待内核回收退出状态的确认窗口；超时视为已退出并继续收尾。
inline constexpr std::uint64_t kill_confirm_ms = 5000;

[[nodiscard]] constexpr const char* role_name(const Role role) noexcept {
    return role == Role::worker ? "worker" : "server";
}

[[nodiscard]] constexpr std::size_t role_index(const Role role) noexcept {
    return static_cast<std::size_t>(role);
}

struct PolicyConfig {
    std::uint64_t backoff_base_ms{250};
    std::uint64_t backoff_max_ms{30000};
    std::uint64_t stable_after_ms{10000};
    std::uint64_t shutdown_grace_ms{30000};
    std::uint32_t max_consecutive_failures{8};
};

enum class ActionKind { start, stop, kill };
struct Action {
    ActionKind kind;
    Role role;
};
struct ChildExit {
    Role role;
    std::uint32_t code;
};

class Supervisor final {
public:
    explicit Supervisor(PolicyConfig config) : config_(config) {}

    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;

    // 推进状态机：先吸收子进程退出，再处理到时重启或停机动作。
    // 返回的动作由调用方执行；一次 tick 至多发出一个 start 或一个 stop/kill。
    [[nodiscard]] std::vector<Action> tick(std::uint64_t now_ms,
                                           std::span<const ChildExit> exits) {
        std::vector<Action> actions;
        if (phase_ == Phase::finished) return actions;
        for (const auto& exit : exits) handle_exit(exit, now_ms);
        if (phase_ == Phase::running) schedule_starts(now_ms, actions);
        if (phase_ == Phase::stopping) advance_stops(now_ms, actions);
        return actions;
    }

    // 请求整体停机；幂等，重复请求不重置正在执行的宽限期限。
    void request_stop(std::uint64_t /*now_ms*/) {
        if (phase_ == Phase::finished) return;
        if (phase_ == Phase::running) {
            phase_ = Phase::stopping;
            stop_index_ = 0;
        }
    }

    // 启动动作已成功创建进程；记录该角色进入运行态与本次运行的起点。
    void note_spawned(const Role role, const std::uint64_t now_ms) {
        auto& child = children_[role_index(role)];
        if (child.status != Status::starting) return;
        child.status = Status::running;
        child.started_at_ms = now_ms;
    }

    // 启动动作执行失败（如资源不足）；按运行时失败整体停机。
    void note_spawn_failed(const Role role, const std::uint64_t /*now_ms*/) {
        auto& child = children_[role_index(role)];
        if (child.status != Status::starting) return;
        child.status = Status::exited;
        child.exit_code = 0;
        raise_exit_code(runtime_failure_exit);
        if (phase_ == Phase::running) {
            phase_ = Phase::stopping;
            stop_index_ = 0;
        }
    }

    [[nodiscard]] bool finished() const noexcept { return phase_ == Phase::finished; }
    [[nodiscard]] bool stopping() const noexcept { return phase_ != Phase::running; }
    [[nodiscard]] int exit_code() const noexcept { return exit_code_; }
    [[nodiscard]] std::uint32_t consecutive_failures(const Role role) const noexcept {
        return children_[role_index(role)].consecutive_failures;
    }

    // 下一次需要主动唤醒的时间（重启退避、优雅停止宽限、强杀确认窗口）。
    [[nodiscard]] std::optional<std::uint64_t> next_deadline_ms() const noexcept {
        if (phase_ == Phase::finished) return std::nullopt;
        std::optional<std::uint64_t> best;
        const auto consider = [&best](const std::uint64_t value) {
            if (!best || value < *best) best = value;
        };
        if (phase_ == Phase::running) {
            for (const auto& child : children_) {
                if (child.status == Status::pending && child.restart_at_ms.has_value()) {
                    consider(*child.restart_at_ms);
                }
            }
        } else {
            for (const auto& child : children_) {
                if (child.status != Status::stopping) continue;
                if (!child.kill_issued) {
                    if (child.stop_at_ms.has_value()) {
                        consider(*child.stop_at_ms + config_.shutdown_grace_ms);
                    }
                } else {
                    consider(child.kill_at_ms + kill_confirm_ms);
                }
            }
        }
        return best;
    }

private:
    enum class Phase { running, stopping, finished };
    enum class Status { pending, starting, running, stopping, exited };
    static constexpr int runtime_failure_exit = 1;

    struct Child {
        Status status{Status::pending};
        std::uint64_t started_at_ms{0};
        std::uint32_t consecutive_failures{0};
        std::optional<std::uint64_t> restart_at_ms;
        std::optional<std::uint64_t> stop_at_ms;
        bool kill_issued{false};
        std::uint64_t kill_at_ms{0};
        std::uint32_t exit_code{0};
    };

    [[nodiscard]] std::uint64_t backoff_delay(const std::uint32_t failures) const noexcept {
        std::uint64_t delay = config_.backoff_base_ms;
        for (std::uint32_t i = 1; i < failures && delay < config_.backoff_max_ms; ++i) {
            if (delay > config_.backoff_max_ms / 2) {
                delay = config_.backoff_max_ms;
                break;
            }
            delay *= 2;
        }
        return delay > config_.backoff_max_ms ? config_.backoff_max_ms : delay;
    }

    void raise_exit_code(const int code) noexcept {
        if (code > exit_code_) exit_code_ = code;
    }

    void handle_exit(const ChildExit& exit, const std::uint64_t now_ms) {
        auto& child = children_[role_index(exit.role)];
        if (child.status != Status::running && child.status != Status::stopping) return;
        child.status = Status::exited;
        child.exit_code = exit.code;
        if (phase_ == Phase::running) {
            if (exit.code == config_rejected_exit) {
                raise_exit_code(static_cast<int>(config_rejected_exit));
                phase_ = Phase::stopping;
                stop_index_ = 0;
                return;
            }
            if (now_ms >= child.started_at_ms + config_.stable_after_ms) {
                child.consecutive_failures = 0;
            }
            ++child.consecutive_failures;
            if (child.consecutive_failures >= config_.max_consecutive_failures) {
                raise_exit_code(runtime_failure_exit);
                phase_ = Phase::stopping;
                stop_index_ = 0;
                return;
            }
            child.status = Status::pending;
            child.restart_at_ms = now_ms + backoff_delay(child.consecutive_failures);
            return;
        }
        // stopping/finished: 强杀或非零退出均视为非干净收尾。
        if (child.kill_issued || exit.code != 0) raise_exit_code(runtime_failure_exit);
    }

    void schedule_starts(const std::uint64_t now_ms, std::vector<Action>& actions) {
        for (const Role role : start_order) {
            auto& child = children_[role_index(role)];
            if (child.status == Status::starting) return;
            if (child.status != Status::pending) continue;
            if (child.restart_at_ms.has_value() && now_ms < *child.restart_at_ms) continue;
            child.status = Status::starting;
            child.restart_at_ms.reset();
            actions.push_back(Action{ActionKind::start, role});
            return;
        }
    }

    void advance_stops(const std::uint64_t now_ms, std::vector<Action>& actions) {
        while (stop_index_ < stop_order.size()) {
            const Role role = stop_order[stop_index_];
            auto& child = children_[role_index(role)];
            switch (child.status) {
                case Status::pending:
                case Status::exited:
                    ++stop_index_;
                    continue;
                case Status::starting:
                    return;
                case Status::running:
                    child.status = Status::stopping;
                    child.stop_at_ms = now_ms;
                    child.kill_issued = false;
                    actions.push_back(Action{ActionKind::stop, role});
                    return;
                case Status::stopping:
                    if (!child.kill_issued) {
                        if (child.stop_at_ms.has_value() &&
                            now_ms >= *child.stop_at_ms + config_.shutdown_grace_ms) {
                            child.kill_issued = true;
                            child.kill_at_ms = now_ms;
                            raise_exit_code(runtime_failure_exit);
                            actions.push_back(Action{ActionKind::kill, role});
                        }
                        return;
                    }
                    if (now_ms >= child.kill_at_ms + kill_confirm_ms) {
                        // 强制终止后仍未观察到退出：保守记为已退出并由 OS 回收。
                        child.status = Status::exited;
                        child.exit_code = static_cast<std::uint32_t>(runtime_failure_exit);
                        ++stop_index_;
                        continue;
                    }
                    return;
            }
        }
        for (const auto& child : children_) {
            if (child.status == Status::running || child.status == Status::starting ||
                child.status == Status::stopping) {
                return;
            }
        }
        phase_ = Phase::finished;
    }

    PolicyConfig config_;
    std::array<Child, role_count> children_{};
    Phase phase_{Phase::running};
    std::size_t stop_index_{0};
    int exit_code_{0};
};

} // namespace oly::app::supervisor

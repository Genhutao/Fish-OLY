// OLY · gateway —— E3.2 异步网关通道（docs/04-engineering.md）：submit/pump 的 awaitable
// 形态 + reply channel。会话 loop 只 co_await，不再同步驱动 provider（B2）；
// provider 调用发生在绑定的网关 io_context（独立 loop），会话 loop 零阻塞。
// P12 取消矩阵基础：每次异步操作带 cancellation_slot——取消/断连/pause 可打断
// 队列等待；已投递给 provider 的操作不伪造完成（结果丢弃 + 预留由 deadline 回收）。
#pragma once

#include "oly/gateway/gateway.hpp"
#include "oly/log/log.hpp"

#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/system_error.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace oly::gateway {

// 异步网关门面：绑定一个 io_context（网关域 loop），所有 submit/pump 在该 loop 上
// 串行执行（单写者：Ledger/Gateway 状态无需额外锁，D8/B10 快照供读侧）。
// 调用方可在任意 loop 上 co_await；reply 经有界 channel（capacity=1）回投。
class GatewayAsync {
public:
    using ErrorCode = boost::system::error_code;

    // 网关域闭包：在 exec 上串行驱动 Gateway；返回 reply channel 的接收端。
    // 用 shared_ptr 捕获，保证取消后闭包存活到网关执行完毕（不悬挂）。
    //
    // timeout_ms != 0 时启动 deadline timer 竞速。调用方必须
    // "deadline 兜底等待上界 8s"，但实现里根本没有 timer——网关 loop 若卡住，
    // 会话协程永久挂起。现在显式实现；0 = 不限（保留旧调用方行为）。
    // deadline 用 shared_ptr 定时器 + 普通 handler（**不是**协程 lambda）：
    //   · 协程 lambda 捕获的 timer 属于临时 lambda 对象，co_spawn 表达式结束后即悬垂
    //     （C++20 协程 lambda 的经典生命周期坑，O2 下会踩内存）；
    //   · handler 形态把 timer 的存活交给 shared_ptr，语义更直白；
    //   · 应答到达后**必须 cancel**——否则定时器还会持有 io_context 工作整整 8s，
    //     空转排队（实测：同 loop 连续两次决策被硬生生拉开 8 秒）。
    // 到期只 close channel（不内联 resume 主协程）——对齐参考网关的 resume 纪律。
    template <typename T>
    static boost::asio::awaitable<std::pair<ErrorCode, T>> drive(
        boost::asio::any_io_executor gw_exec, std::function<T()> op,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{0}) {
        auto ex = co_await boost::asio::this_coro::executor;
        using Reply = boost::asio::experimental::channel<void(ErrorCode, T)>;
        auto ch = std::make_shared<Reply>(ex, 1);
        auto expired = std::make_shared<bool>(false);

        boost::asio::post(gw_exec, [ch, op = std::move(op)]() mutable {
            T value = op();
            // ⚠️ asio `experimental::channel` 不是线程安全的：投递值必须发生在
            // channel 自己的 executor（调用方 loop）上。在网关线程直接 try_send 会
            // 与调用方的 async_receive 登记竞态 → 偶发丢唤醒（协程永远等不到回复，
            // 表现为"5s 才回"或整例挂起）。计算仍在网关 loop，只有发送回投一次。
            boost::asio::post(ch->get_executor(), [ch, value = std::move(value)]() mutable {
                ErrorCode ec;
                (void)ch->try_send(ec, std::move(value));   // 满/取消关闭 → 丢弃
            });
        });

        std::shared_ptr<boost::asio::steady_timer> timer;
        if (timeout.count() > 0) {
            timer = std::make_shared<boost::asio::steady_timer>(ex, timeout);
            timer->async_wait([timer, ch, expired](const ErrorCode& tec) {
                if (!tec) {
                    *expired = true;
                    ch->close();   // 唤醒 receive；绝不在这里 resume 主协程
                }
            });
        }

        ErrorCode ec;
        T value{};
        const auto t0 = std::chrono::steady_clock::now();   // R8 埋点：等待耗时归因
        try {
            // channel<void(ErrorCode,T)> + redirect_error：第一个参数（ErrorCode）
            // 被重定向到 ec，use_awaitable 的返回值即 T（真正的 reply 值）。
            value = co_await ch->async_receive(boost::asio::redirect_error(
                boost::asio::use_awaitable, ec));
        } catch (const boost::system::system_error&) {
            // cancellation_slot 触发：asio 抛 operation_aborted；转为错误返回
            if (timer) timer->cancel();
            note_wait(t0, timeout, "aborted");
            co_return std::make_pair(ErrorCode(boost::asio::error::operation_aborted), T{});
        }
        // 应答/取消已收口：撤销 deadline，别让它继续持有 loop 的工作。
        if (timer) timer->cancel();
        note_wait(t0, timeout, *expired ? "timed_out" : "done");
        if (*expired) {
            co_return std::make_pair(ErrorCode(boost::asio::error::timed_out), T{});
        }
        if (ec) co_return std::make_pair(ec, T{});
        co_return std::make_pair(ErrorCode{}, std::move(value));
    }

    // 埋点：记录一次异步往返的等待时长，便于定位长尾调用。
    // 体感没有证据——不知道是网关 loop 被占、caller loop 饿死，还是 deadline 没生效。
    // 超过 kSlowTripMs 记一条 WARN（含 timeout 配置与收口原因），把猜测变成可查的日志；
    // 计数器供诊断读面/后续断言使用。埋点只在慢路径写日志，正常路径零额外开销。
    static constexpr std::int64_t kSlowTripMs = 1000;
    static std::uint64_t slow_trips() noexcept {
        return slow_trips_.load(std::memory_order_relaxed);
    }

    // 异步受理：返回 (ec, ref)；ref==0 表示网关拒绝（同同步语义）
    static boost::asio::awaitable<std::pair<ErrorCode, uint64_t>> async_submit(
        boost::asio::any_io_executor gw_exec, Gateway& gw, CompletionRequest req,
        uint64_t now_ms,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{0}) {
        co_return co_await drive<uint64_t>(std::move(gw_exec),
                                           [&gw, req = std::move(req), now_ms]() mutable {
                                               return gw.submit(std::move(req), now_ms);
                                           }, timeout);
    }

    // 异步驱动一件：返回 (ec, optional<Completion>)
    static boost::asio::awaitable<std::pair<ErrorCode, std::optional<Completion>>> async_pump(
        boost::asio::any_io_executor gw_exec, Gateway& gw, uint64_t now_ms,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{0}) {
        co_return co_await drive<std::optional<Completion>>(
            std::move(gw_exec), [&gw, now_ms] { return gw.pump(now_ms); }, timeout);
    }

    struct RoundTrip {
        ErrorCode ec;                     // caller wait timeout/cancellation
        bool rejected = false;            // admission rejected, not a transport error
        std::optional<Completion> result; // terminal gateway result, including request expiry
        uint64_t request_ref = 0;          // accepted id, when known
    };

    // Submit on the owner and await only this request. Both executors must be
    // serialized, and must outlive the operations they host.
    static boost::asio::awaitable<RoundTrip> async_complete(
        boost::asio::any_io_executor gw_exec, Gateway& gw, CompletionRequest req,
        uint64_t now_ms,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{0}) {
        using Reply = boost::asio::experimental::channel<void(ErrorCode, RoundTrip)>;
        struct AdmissionSlot {
            std::shared_ptr<std::atomic_size_t> count;
            explicit AdmissionSlot(std::shared_ptr<std::atomic_size_t> c) : count(std::move(c)) {}
            AdmissionSlot(AdmissionSlot&&) noexcept = default;
            ~AdmissionSlot() { release(); }
            void release() {
                if (count) count->fetch_sub(1, std::memory_order_relaxed);
                count.reset();
            }
        };
        struct Control {
            std::atomic<bool> detached{false};
            std::atomic<uint64_t> ref{0};
            bool claimed = false;  // caller executor only: reply vs timer vs cancellation
        };
        const auto t0 = Clock::now();
        auto caller = co_await boost::asio::this_coro::executor;
        auto pending = gw.pending_admissions_;
        const auto limit = Gateway::keyed_limit(*gw.compiled(), true);
        AdmissionSlot slot(pending);
        if (pending->fetch_add(1, std::memory_order_relaxed) >= limit) {
            co_return RoundTrip{{}, true, std::nullopt, 0};
        }
        auto ch = std::make_shared<Reply>(caller, 1);
        auto control = std::make_shared<Control>();
        const auto weak_gw = std::weak_ptr<Gateway::Lifetime>(gw.lifetime_);
        const auto detach = [control, weak_gw, gw_exec] {
            control->detached.store(true, std::memory_order_release);
            boost::asio::post(gw_exec, [control, weak_gw] {
                if (auto live = weak_gw.lock()) {
                    live->owner->abandon_keyed(control->ref.load(std::memory_order_relaxed));
                }
            });
        };
        std::optional<boost::asio::steady_timer> timer;
        if (timeout.count() > 0) {
            timer.emplace(caller, t0 + timeout);
            timer->async_wait([ch, control, detach](const ErrorCode ec) {
                if (ec || control->claimed) return;
                control->claimed = true;
                RoundTrip out;
                out.ec = boost::asio::error::timed_out;
                out.request_ref = control->ref.load(std::memory_order_acquire);
                detach();
                (void)ch->try_send(ErrorCode{}, std::move(out));
            });
        }

        boost::asio::post(gw_exec,
            [weak_gw, gw_exec, caller, ch = std::weak_ptr<Reply>(ch), control, t0,
             now_ms, req = std::move(req), slot = std::move(slot)]() mutable {
                slot.release();
                if (control->detached.load(std::memory_order_acquire)) return;
                const auto send = [caller, ch, control](RoundTrip out) {
                    if (control->detached.load(std::memory_order_acquire) || ch.expired()) return;
                    boost::asio::post(caller, [ch, control, out = std::move(out)]() mutable {
                        if (control->claimed) return;
                        if (auto reply = ch.lock()) {
                            control->claimed = true;
                            (void)reply->try_send(ErrorCode{}, std::move(out));
                        }
                    });
                };
                if (auto live = weak_gw.lock()) {
                    const auto ref = live->owner->submit_keyed(gw_exec, std::move(req), now_ms, t0,
                        [send](ErrorCode ec, uint64_t id, std::optional<Completion> result) {
                            send(RoundTrip{ec, !ec && id == 0, std::move(result), id});
                        });
                    control->ref.store(ref, std::memory_order_release);
                    if (control->detached.load(std::memory_order_acquire)) {
                        live->owner->abandon_keyed(ref);
                    }
                } else {
                    send(RoundTrip{boost::asio::error::operation_aborted, false, std::nullopt, 0});
                }
            });

        RoundTrip out;
        ErrorCode ec;
        try {
            out = co_await ch->async_receive(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        } catch (const boost::system::system_error& e) {
            ec = e.code();
        }
        if (timer) (void)timer->cancel();
        if (ec) {
            control->claimed = true;
            detach();
            out.ec = boost::asio::error::operation_aborted;
            out.request_ref = control->ref.load(std::memory_order_acquire);
        }
        ch->close();
        note_wait(t0, timeout, !out.ec ? "done" :
                  (out.ec == boost::asio::error::timed_out ? "timed_out" : "aborted"));
        co_return out;
    }

    // Compatibility name. Unlike the old unkeyed pump, never returns another request's result.
    static auto async_submit_pump(boost::asio::any_io_executor gw_exec, Gateway& gw,
                                  CompletionRequest req, uint64_t now_ms,
                                  std::chrono::milliseconds timeout = std::chrono::milliseconds{0}) {
        return async_complete(std::move(gw_exec), gw, std::move(req), now_ms, timeout);
    }

private:
    using Clock = std::chrono::steady_clock;

    static void note_wait(const Clock::time_point t0, const std::chrono::milliseconds timeout,
                          const char* how) {
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
        if (ms < kSlowTripMs) return;
        slow_trips_.fetch_add(1, std::memory_order_relaxed);
        OLY_LOG_WARN(gateway, "gw async trip slow ms={} timeout_ms={} how={}", ms,
                     static_cast<long long>(timeout.count()), how);
    }

    inline static std::atomic<std::uint64_t> slow_trips_{0};
};

}   // namespace oly::gateway

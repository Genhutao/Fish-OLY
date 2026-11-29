// OLY · gateway —— E3.2 异步网关通道（docs/14 §2）：submit/pump 的 awaitable
// 形态 + reply channel。会话 loop 只 co_await，不再同步驱动 provider（B2）；
// provider 调用发生在绑定的网关 io_context（独立 loop），会话 loop 零阻塞。
// P12 取消矩阵基础：每次异步操作带 cancellation_slot——取消/断连/pause 可打断
// 队列等待；已投递给 provider 的操作不伪造完成（结果丢弃 + 预留由 deadline 回收）。
#pragma once

#include "oly/gateway/gateway.hpp"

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
    // A-EX：timeout_ms != 0 时启动 deadline timer 竞速。此前调用方注释声称
    // "deadline 兜底等待上界 8s"，但实现里根本没有 timer——网关 loop 若卡住，
    // 会话协程永久挂起。现在显式实现；0 = 不限（保留旧调用方行为）。
    // timer 协程独立 co_spawn，到期只 close channel（不内联 resume 主协程）——
    // 对齐参考网关的 resume 纪律。
    template <typename T>
    static boost::asio::awaitable<std::pair<ErrorCode, T>> drive(
        boost::asio::any_io_executor gw_exec, std::function<T()> op,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{0}) {
        auto ex = co_await boost::asio::this_coro::executor;
        using Reply = boost::asio::experimental::channel<void(ErrorCode, T)>;
        auto ch = std::make_shared<Reply>(ex, 1);
        auto expired = std::make_shared<bool>(false);

        boost::asio::post(gw_exec, [ch, op = std::move(op)]() mutable {
            ErrorCode ec;
            T value = op();
            (void)ch->try_send(ec, value);   // 满/取消关闭 → 丢弃（不伪造完成）
        });

        if (timeout.count() > 0) {
            boost::asio::co_spawn(
                ex,
                [timer = boost::asio::steady_timer(ex, timeout), ch, expired]() mutable
                    -> boost::asio::awaitable<void> {
                    ErrorCode tec;
                    co_await timer.async_wait(boost::asio::redirect_error(
                        boost::asio::use_awaitable, tec));
                    if (!tec) {
                        *expired = true;
                        ch->close();   // 唤醒 receive；绝不在这里 resume 主协程
                    }
                },
                boost::asio::detached);
        }

        ErrorCode ec;
        T value{};
        try {
            // channel<void(ErrorCode,T)> + redirect_error：第一个参数（ErrorCode）
            // 被重定向到 ec，use_awaitable 的返回值即 T（真正的 reply 值）。
            value = co_await ch->async_receive(boost::asio::redirect_error(
                boost::asio::use_awaitable, ec));
        } catch (const boost::system::system_error&) {
            // cancellation_slot 触发：asio 抛 operation_aborted；转为错误返回
            co_return std::make_pair(ErrorCode(boost::asio::error::operation_aborted), T{});
        }
        if (*expired) {
            co_return std::make_pair(ErrorCode(boost::asio::error::timed_out), T{});
        }
        if (ec) co_return std::make_pair(ec, T{});
        co_return std::make_pair(ErrorCode{}, std::move(value));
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
};

}   // namespace oly::gateway

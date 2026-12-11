// OLY · exec —— 拍泵协程（01 §2 / §6）：loop 上的周期心跳。
// 每拍到期回调宿主处理器（轮式调度摘槽 + 队列排空都在处理器内）。
// 监管者纪律（01 §6）：回调异常吞掉并继续（同步旁路 ERROR 记录——黑盒观测，
// docs/04-engineering.md E1.3）；取消/停止即退出。
//
// 单拍逻辑与等待逻辑分开：协程只做「等一拍 + 调一次」，拍内语义在纯同步的
// beat_once 里，这样用例可以不经 io_context 直接确定性驱动（免去假时钟/手工 poll
// 带来的第二套调度语义）。
#pragma once

#include <oly/log/log.hpp>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/system_error.hpp>

#include <chrono>
#include <cstdint>
#include <functional>

namespace oly::exec {

// 拍计数：beats 含异常拍（异常是「拍执行了但宿主失败」，不是「拍没发生」）。
struct BeatStats {
    std::uint64_t beats = 0;
    std::uint64_t faults = 0;
};

// 同步执行一拍：now_ms = now - t0 的毫秒数；回调抛异常只计 faults 并记 ERROR，不传播。
// 计数先于回调自增，异常路径下 beats / faults 仍能对账（总拍数 = 成功拍 + 异常拍）。
inline std::uint64_t beat_once(std::chrono::steady_clock::time_point t0,
                               std::chrono::steady_clock::time_point now,
                               const std::function<void(std::uint64_t)>& on_beat,
                               BeatStats& stats) {
    const std::uint64_t now_ms =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count());
    ++stats.beats;
    try {
        on_beat(now_ms);
    } catch (...) {
        // 监管者（01 §6）：领域异常不杀拍泵；同步旁路 ERROR（不丢）
        OLY_LOG_ERROR(session, "beat fault total={}", ++stats.faults);
    }
    return now_ms;
}

inline boost::asio::awaitable<void> beat_loop(
    std::chrono::steady_clock::duration period, std::function<void(uint64_t now_ms)> on_beat) {
    const auto t0 = std::chrono::steady_clock::now();
    boost::asio::steady_timer timer(co_await boost::asio::this_coro::executor);
    BeatStats stats;
    for (;;) {
        timer.expires_after(period);
        try {
            co_await timer.async_wait(boost::asio::use_awaitable);
        } catch (const boost::system::system_error&) {
            co_return;   // 取消 / io 停止
        }
        beat_once(t0, std::chrono::steady_clock::now(), on_beat, stats);
    }
}

}   // namespace oly::exec

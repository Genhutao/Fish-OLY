#include "oly/log/log.hpp"

#if defined(OLY_HAS_SPDLOG)
#include <spdlog/async_logger.h>
#include <spdlog/details/null_mutex.h>
#include <spdlog/details/thread_pool.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/dist_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/rotating_file_sink.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

namespace oly::log {
namespace {

// ── 基础设施（E1.1）──────────────────────────────────────────────────
//   一个手动 thread_pool（有界 + overrun_oldest）+ 一个 dist 后端 sink +
//   每模块一个 routing logger。故意进程常驻（不析构）：退出期日志路径安全，
//   err 旁路永不失效；shutdown() 显式排空并停 writer。
constexpr std::size_t kQueueCap = 8192;
constexpr std::size_t kWriterThreads = 1;

// 级别分流的模块 sink（E1.1 ERROR 同步旁路）：err+ 直写 direct sinks（调用线程），
// 其余投 thread_pool（writer 线格式化落盘）。自身无内部锁（调用侧 logger 已串行）。
class RoutingSink final : public spdlog::sinks::base_sink<spdlog::details::null_mutex> {
public:
    RoutingSink(std::shared_ptr<spdlog::details::thread_pool> pool,
                spdlog::details::async_logger_ptr worker, std::vector<spdlog::sink_ptr> direct)
        : pool_(std::move(pool)), worker_(std::move(worker)), direct_(std::move(direct)) {}

    void sink_it_(const spdlog::details::log_msg& msg) override {
        if (msg.level >= spdlog::level::err) {   // 同步旁路：不变量违例必达，不过队列
            for (const auto& s : direct_) s->log(msg);
            return;
        }
        if (pool_ != nullptr) {
            pool_->post_log(spdlog::details::async_logger_ptr{worker_}, msg,
                            spdlog::async_overflow_policy::overrun_oldest);
        }
    }

    void flush_() override {
        for (const auto& s : direct_) s->flush();
        if (worker_ != nullptr) worker_->flush();   // 排空异步残量（经队列，非阻塞）
    }

private:
    std::shared_ptr<spdlog::details::thread_pool> pool_;
    spdlog::details::async_logger_ptr worker_;
    std::vector<spdlog::sink_ptr> direct_;
};

struct Infra {
    std::shared_ptr<spdlog::details::thread_pool> pool;
    std::shared_ptr<spdlog::sinks::dist_sink_mt> backend;   // writer 线侧目标
    std::vector<spdlog::sink_ptr> direct;                   // err 旁路目标（调用线程侧）
    std::array<std::shared_ptr<spdlog::logger>, std::size_t(Module::Count)> loggers{};
};

Infra& infra() {
    static Infra* i = new Infra();   // 故意泄漏：见文件头注释
    return *i;
}

spdlog::level::level_enum to_spdlog(const Level l) noexcept {
    switch (l) {
        case Level::Trace: return spdlog::level::trace;
        case Level::Debug: return spdlog::level::debug;
        case Level::Info: return spdlog::level::info;
        case Level::Warn: return spdlog::level::warn;
        case Level::Error: return spdlog::level::err;
        case Level::Critical: return spdlog::level::critical;
        case Level::Off: return spdlog::level::off;
    }
    return spdlog::level::info;
}

constexpr const char* module_name(const Module m) noexcept {
    switch (m) {
        case Module::api: return "oly.api";
        case Module::session: return "oly.session";
        case Module::gateway: return "oly.gateway";
        case Module::identity: return "oly.identity";
        case Module::quota: return "oly.quota";
        case Module::memory: return "oly.memory";
        case Module::config: return "oly.config";
        case Module::logdb: return "oly.logdb";
        case Module::replay: return "oly.replay";
        case Module::tool: return "oly.tool";
        case Module::app: return "oly.app";
        case Module::remote: return "oly.remote";
        case Module::Count: break;   // 哨兵：不可达（default 兜底）
    }
    return "oly";
}

std::atomic<int> g_level{static_cast<int>(Level::Info)};
std::atomic<uint64_t> g_rate_blocked{0};

// 窗口限速（E1.4）：256 槽位，槽状态 = 窗口号<<32 | 本窗口已放行数
// 槽数是哈希表容量（定长、无锁、热路径零分配）；窗口长度是运维语义，init 可配。
constexpr std::size_t kRateSlots = 256;
constexpr uint64_t kRateWindowMsDefault = 1000;
std::array<std::atomic<uint64_t>, kRateSlots> g_rate_slots{};
std::atomic<uint64_t> g_rate_window_ms{kRateWindowMsDefault};

}   // namespace

bool allow(const uint64_t key, const uint32_t max_per_window) noexcept {
    const auto now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const uint64_t wms = g_rate_window_ms.load(std::memory_order_relaxed);
    const uint64_t window = now / wms;
    auto& slot = g_rate_slots[key % kRateSlots];
    uint64_t cur = slot.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t w = cur >> 32;
        const uint64_t n = cur & 0xFFFF'FFFFull;
        if (w != window) {   // 新窗口：CAS 占首格
            if (slot.compare_exchange_weak(cur, (window << 32) | 1, std::memory_order_relaxed)) {
                return true;
            }
            continue;
        }
        if (n >= max_per_window) {
            g_rate_blocked.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (slot.compare_exchange_weak(cur, cur + 1, std::memory_order_relaxed)) return true;
    }
}

Stats stats() noexcept {
    Stats s;
    s.queue_capacity = kQueueCap;
    s.queue_overruns = infra().pool != nullptr ? infra().pool->overrun_counter() : 0;
    s.queue_len = infra().pool != nullptr ? infra().pool->queue_size() : 0;
    s.rate_blocked = g_rate_blocked.load(std::memory_order_relaxed);
    s.rate_window_ms = g_rate_window_ms.load(std::memory_order_relaxed);
    s.rate_slots = kRateSlots;
    return s;
}

spdlog::logger* mlog(const Module m) noexcept {
    auto& in = infra();
    auto& l = in.loggers[static_cast<std::size_t>(m)];
    if (l == nullptr) {   // 懒初始化（默认 Info 控制台形态）：宏任意初始化序安全
        init(Level::Info);
        l = in.loggers[static_cast<std::size_t>(m)];
    }
    return l.get();
}

void init(const Level level, const char* file_path, const std::size_t queue_cap,
          const uint64_t window_ms) {
    auto& in = infra();
    const auto lvl = to_spdlog(level);
    g_level.store(static_cast<int>(level), std::memory_order_relaxed);
    g_rate_window_ms.store(window_ms == 0 ? kRateWindowMsDefault : window_ms,
                           std::memory_order_relaxed);

    // 重建基础设施（幂等：init 可重复调用；池换新，旧 writer 随旧对象析构排空）
    in.pool = std::make_shared<spdlog::details::thread_pool>(
        queue_cap == 0 ? kQueueCap : queue_cap, kWriterThreads);
    in.direct.clear();
    auto stderr_sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
    stderr_sink->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [t:%t] [%n] %^%l%$: %v");
    in.direct.push_back(std::move(stderr_sink));
    if (file_path != nullptr) {
        auto file_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            file_path, 5 * 1024 * 1024, 3);
        file_sink->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [t:%t] [%n] %^%l%$: %v");
        in.direct.push_back(std::move(file_sink));
    }
    in.backend = std::make_shared<spdlog::sinks::dist_sink_mt>();
    for (const auto& s : in.direct) in.backend->add_sink(s);

    // writer 线侧投递目标：仅作 post_log 的宿主（backend_sink_it_ → backend sink）
    auto worker = std::make_shared<spdlog::async_logger>(
        "oly.async", in.backend, in.pool, spdlog::async_overflow_policy::overrun_oldest);

    // 级别地板（E1.4）：Error 之下不可静默——除非显式 Off
    const auto eff = level == Level::Off
                         ? spdlog::level::off
                         : static_cast<spdlog::level::level_enum>(
                               std::min(static_cast<int>(lvl),
                                        static_cast<int>(spdlog::level::err)));

    for (std::size_t i = 0; i < in.loggers.size(); ++i) {
        const auto m = static_cast<Module>(static_cast<uint8_t>(i));
        auto routing = std::make_shared<RoutingSink>(in.pool, worker, in.direct);
        auto l = std::make_shared<spdlog::logger>(module_name(m), std::move(routing));
        l->set_level(eff);
        in.loggers[i] = std::move(l);
    }
}

void shutdown() noexcept {
    auto& in = infra();
    for (auto& l : in.loggers) l.reset();   // 宏 null 安全：此后静默丢弃
    in.backend.reset();
    in.direct.clear();
    if (in.pool != nullptr) in.pool.reset();   // 析构 = 排空 + join writer
}

void set_level(const Level level) noexcept {
    g_level.store(static_cast<int>(level), std::memory_order_relaxed);
    const auto eff = level == Level::Off
                         ? spdlog::level::off
                         : static_cast<spdlog::level::level_enum>(
                               std::min(static_cast<int>(to_spdlog(level)),
                                        static_cast<int>(spdlog::level::err)));
    auto& in = infra();
    for (auto& l : in.loggers) {
        if (l != nullptr) l->set_level(eff);
    }
}

Level level() noexcept { return static_cast<Level>(g_level.load(std::memory_order_relaxed)); }

}   // namespace oly::log

#else

namespace oly::log {
void init(Level, const char*) {}
void shutdown() noexcept {}
void set_level(Level) noexcept {}
Level level() noexcept { return Level::Off; }
Stats stats() noexcept { return {}; }
bool allow(uint64_t, uint32_t) noexcept { return false; }
}   // namespace oly::log

#endif

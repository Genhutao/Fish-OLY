// OLY · log —— 进程观测门面（E1 观测轨道，docs/14 §2；01 §1 观测 / 05 §8 归档的运维侧）。
//   结构（E1.1/E1.2）：每模块一个命名 logger（oly.{api,session,...}，宏实参绑定），
//   共享一个手动构造的 spdlog thread_pool（有界队列 + overrun_oldest：满即覆盖丢老、
//   永不阻塞调用方）；ERROR/CRITICAL 走同步旁路——自定义 routing sink 按级别分流，
//   err+ 直写 sink（不过队列），异步队列溢出时不变量违例仍必落盘。
//   flush 责任移交 writer 线（无 flush_on(warn)；err 旁路即写即达）。
//   纪律（E1.4）：热路径=TRACE、生命周期=DEBUG、denial/降级=WARN（带 code）、
//   不变量违例=ERROR（同步旁路）；高频位点过窗口限速（*_RATE 变体，key 为位点号）；
//   禁止逐帧/逐事件正文 dump。tick/sid/seq 一律走宏实参逐条携带。
//   级别运行时装载（M2-0：init/set_level；热调随 M2-1 P03 配置面接入）。
//   无 spdlog 时宏退化为空操作（裸构建仍可编译）。
#pragma once

#include <cstdint>
#include <string_view>

#if defined(OLY_HAS_SPDLOG)
#include <spdlog/spdlog.h>
#endif

namespace oly::log {

enum class Level : int { Trace = 0, Debug, Info, Warn, Error, Critical, Off };

// 模块化 logger 名单（E1.2）：OLY_LOG_*(mod, ...) 的 mod 实参映射到这里。
//   模块标签 = 归属观测面，不必与链接模块一一对应（如 config 的 admit 判定
//   在 session 运行时落点，仍标 config——按"读日志的人"归属）。
// 日志域。Count 是**末项哨兵**：所有按域索引的定长表一律以它定长——
// 新增域只需插在本行之前，不会出现"表比枚举短"的越界（历史坑：曾有表用
// Module::app + 1 定长，新域加在 app 之后就踩了边界）。
enum class Module : uint8_t {
    api, session, gateway, identity, quota, memory, config, logdb, replay, tool, app,
    remote,
    Count,
};

// 窗口限速放行判定（E1.4）：key = 位点编号（调用方字面量）；每窗口每 key
// 放行前 max_per_window 条，其余丢弃并计入 stats().rate_blocked。
// 分桶 256 固定槽位（哈希落槽，碰撞合流——日志专用粒度，无锁）。
// 窗口长度由 init(window_ms) 配置（默认 1000ms = "每秒"）。窗口是运维语义
// （噪声位点允许多频繁落一条），故可调；槽数 256 是哈希表容量而非语义参数，
// 保持定长——热路径不允许为此分配。固定槽位的代价是位点号撞槽时合流限速，
// 只会让日志更少不会更多，对观测安全。
bool allow(uint64_t key, uint32_t max_per_window = 1) noexcept;

struct Stats {
    std::size_t queue_len = 0;        // 异步队列当前深度
    std::size_t queue_capacity = 0;
    uint64_t queue_overruns = 0;      // 溢出覆盖丢老计数（overrun_oldest）
    uint64_t rate_blocked = 0;        // 限速丢弃计数
    uint64_t rate_window_ms = 0;      // 当前限速窗口长度（init 可配）
    std::size_t rate_slots = 0;       // 限速哈希槽数（定长 256）
};

// 全局初始化：stderr 控制台（着色）+ 可选轮转文件（5MB × 3）。幂等（重建日志器）。
// 级别地板：Error 之下不可被级别门静默（纪律：不变量违例必达）；Off = 全静默。
// queue_cap：异步队列容量（有界，满则 overrun_oldest 丢旧日志）。
// 0 = 用默认 8192。部署期可按日志量调大，避免洪峰丢日志。
// window_ms：限速窗口长度（0 = 默认 1000ms）。
void init(Level level = Level::Info, const char* file_path = nullptr,
          std::size_t queue_cap = 0, uint64_t window_ms = 0);
// 优雅收尾：排空异步队列并停 writer 线。之后日志静默丢弃（可再 init 复活）。
// 不调用则由进程退出回收——退出期日志静默、err 旁路不受影响（基础设施故意常驻）。
void shutdown() noexcept;
void set_level(Level level) noexcept;
Level level() noexcept;
Stats stats() noexcept;

#if defined(OLY_HAS_SPDLOG)

// 内部门面：模块 logger（async 池；err+ 在其内部 routing sink 分流直写）。
// 首用自动以 Info 控制台形态懒初始化——宏在任何初始化顺序下都安全。
spdlog::logger* mlog(Module m) noexcept;
// 限速位点的放行壳（先 allow 后打，两步宏展开）
inline bool rate_ok(const uint64_t key, const uint32_t max_per_window) noexcept {
    return allow(key, max_per_window);
}

#define OLY_LOG_TRACE(mod, ...)                                                                   \
    do {                                                                                          \
        if (auto* oly_l_ = ::oly::log::mlog(::oly::log::Module::mod)) oly_l_->trace(__VA_ARGS__);  \
    } while (0)
#define OLY_LOG_DEBUG(mod, ...)                                                                   \
    do {                                                                                          \
        if (auto* oly_l_ = ::oly::log::mlog(::oly::log::Module::mod)) oly_l_->debug(__VA_ARGS__);  \
    } while (0)
#define OLY_LOG_INFO(mod, ...)                                                                    \
    do {                                                                                          \
        if (auto* oly_l_ = ::oly::log::mlog(::oly::log::Module::mod)) oly_l_->info(__VA_ARGS__);   \
    } while (0)
#define OLY_LOG_WARN(mod, ...)                                                                    \
    do {                                                                                          \
        if (auto* oly_l_ = ::oly::log::mlog(::oly::log::Module::mod)) oly_l_->warn(__VA_ARGS__);   \
    } while (0)
// ERROR/CRITICAL：同步旁路。级别门不吞（Error 地板纪律）；队列满不影响落盘。
#define OLY_LOG_ERROR(mod, ...)                                                                   \
    do {                                                                                          \
        if (auto* oly_l_ = ::oly::log::mlog(::oly::log::Module::mod)) oly_l_->error(__VA_ARGS__);  \
    } while (0)
#define OLY_LOG_CRITICAL(mod, ...)                                                                \
    do {                                                                                          \
        if (auto* oly_l_ = ::oly::log::mlog(::oly::log::Module::mod))                              \
            oly_l_->critical(__VA_ARGS__);                                                         \
    } while (0)
// 高频位点限速变体（E1.4）：key = 位点号；per_window = 每窗口放行条数
#define OLY_LOG_WARN_RATE(key, per_window, mod, ...)                                              \
    do {                                                                                          \
        if (::oly::log::rate_ok((key), (per_window))) OLY_LOG_WARN(mod, __VA_ARGS__);              \
    } while (0)
#define OLY_LOG_DEBUG_RATE(key, per_window, mod, ...)                                             \
    do {                                                                                          \
        if (::oly::log::rate_ok((key), (per_window))) OLY_LOG_DEBUG(mod, __VA_ARGS__);             \
    } while (0)

#else   // 无 spdlog：全空操作（实参不取值）

#define OLY_LOG_TRACE(mod, ...) do {} while (0)
#define OLY_LOG_DEBUG(mod, ...) do {} while (0)
#define OLY_LOG_INFO(mod, ...) do {} while (0)
#define OLY_LOG_WARN(mod, ...) do {} while (0)
#define OLY_LOG_ERROR(mod, ...) do {} while (0)
#define OLY_LOG_CRITICAL(mod, ...) do {} while (0)
#define OLY_LOG_WARN_RATE(key, per_window, mod, ...) do {} while (0)
#define OLY_LOG_DEBUG_RATE(key, per_window, mod, ...) do {} while (0)

#endif

}   // namespace oly::log

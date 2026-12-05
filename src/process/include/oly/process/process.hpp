// OLY · process —— 进程流（docs/01-architecture.md §流分类）。
//
// 会话流/身份流之外的第三类 append-only 流：进程级事实（配置热调、包络下发、
// 成本台账…）。StreamKind::Process 枚举早已存在但零生产者/消费者——本模块是它的
// 基础设施：单一 store + 单写者 append + 读端 replay，哈希链与会话流同构
// （events::seal），因此同一套段存储/校验逻辑复用，不引入第二套真相源。
//
// 纪律：
//   ① 线程不膨胀：不建线程；append 用短临界区 mutex 串行（进程级低频写），
//      读侧打开独立只读 store 实例（见 read_only），无锁。
//   ② 事实不可变：config.patched 事实记录"谁在何时改了哪些键"，不记值
//      （值是配置内容，可能敏感；revision 是内容指纹锚）。重放只读事实，
//      绝不重新执行热调。
//   ③ 载荷前向兼容：追加字段在尾部，旧读端忽略尾字节。
#pragma once

#include "oly/codec/codec.hpp"
#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/domain/domain.hpp"
#include "oly/events/envelope.hpp"
#include "oly/logdb/store.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::process {

// config.patched 载荷：revision(u64) | actor(ulid) | scope(text) | keys(u32 + text…)
struct ConfigPatched {
    uint64_t revision = 0;
    domain::PrincipalId actor{};
    std::string scope;                 // "runtime" / "gateway"
    std::vector<std::string> keys;     // 本补丁触及的键名（不记值）
};

std::vector<std::byte> encode_config_patched(const ConfigPatched& v);
// 坏载荷返回 nullopt（宁缺不猜）；尾部追加字段由旧读端忽略。
std::optional<ConfigPatched> decode_config_patched(std::span<const std::byte> payload);

inline constexpr std::string_view kConfigPatched = "config.patched";

// 进程流：装配期打开一个 store（进程节点 ULID 作流 id）。
class ProcessStream {
public:
    // 只读打开（无写者）：用于独立读进程/测试复核；append 返回"NoWriter"。
    static Result<ProcessStream> open_read_only(const std::filesystem::path& dir);
    // 读写打开：append 写者实例（单进程内应仅一个）。
    static Result<ProcessStream> open(const std::filesystem::path& dir);

    // mutex 不可移动：自定义 move，只迁移状态字段（新对象自带全新 mutex）。
    ProcessStream(ProcessStream&& o) noexcept
        : store_(std::move(o.store_)), stream_(o.stream_), writable_(o.writable_),
          next_seq_(o.next_seq_) {}
    ProcessStream& operator=(ProcessStream&& o) noexcept {
        if (this != &o) {
            std::lock_guard<std::mutex> lk(append_mu_);
            store_ = std::move(o.store_);
            stream_ = o.stream_;
            writable_ = o.writable_;
            next_seq_ = o.next_seq_;
        }
        return *this;
    }
    ProcessStream(const ProcessStream&) = delete;
    ProcessStream& operator=(const ProcessStream&) = delete;

    // 追加一条 config.patched 事实，返回分配的 seq（写者实例才有）。
    Result<uint64_t> append_config_patched(const ConfigPatched& v);

    // 按位点读事件（含全链哈希校验，由 store 保证）；since 为起始 seq。
    Result<std::vector<events::EventEnvelope>> replay(uint64_t since, std::size_t limit) const;

    uint64_t committed_seq() const noexcept {
        return store_ != nullptr ? store_->committed_seq().value_or(0) : 0;
    }

private:
    ProcessStream() = default;
    std::unique_ptr<logdb::SegmentStore> store_;
    events::StreamRef stream_;
    bool writable_ = false;
    uint64_t next_seq_ = 0;          // 下一条 seq（open 时从流尾推导；空流 = 0）
    mutable std::mutex append_mu_;   // 单写者短临界区（门禁白名单登记）
};

}   // namespace oly::process

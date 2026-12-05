// OLY · process —— 进程流（docs/01-architecture.md §流分类）。
//
// 会话流/身份流之外的第三类 append-only 流：进程级事实（配置热调、包络下发、
// 成本台账…）。StreamKind::Process 枚举早已存在但零生产者/消费者——本模块是它的
// 基础设施：单一 store + 单写者 append + 读端 replay，哈希链与会话流同构
// （events::seal），因此同一套段存储/校验逻辑复用，不引入第二套真相源。
//
// 纪律：
//   ① 线程不膨胀：不建线程。**读写共用一把短临界区 mutex 串行**——同一个
//      SegmentStore 实例的 append 会修改内部 index_/head_seq_/committed_，
//      而 read_range/committed_seq 读它们；多线程 API io 池并发访问同一实例
//      会造成数据竞争 UB。故 replay/committed_seq 与 append 同锁（进程流是
//      低频运维面，串行代价可忽略；若将来需要高并发读，再拆独立只读实例）。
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

    // 仅工厂返回用 move：迁移后源对象置为不可写空壳，杜绝"移动后仍写"的误用。
    // move assignment 不需要（装配期用 unique_ptr 持有）且会引入源端竞态，故删除。
    ProcessStream(ProcessStream&& o) noexcept
        : store_(std::move(o.store_)), stream_(o.stream_), writable_(o.writable_) {
        o.writable_ = false;
    }
    ProcessStream& operator=(ProcessStream&&) = delete;
    ProcessStream(const ProcessStream&) = delete;
    ProcessStream& operator=(const ProcessStream&) = delete;

    // 追加一条 config.patched 事实，返回分配的 seq（写者实例才有）。
    Result<uint64_t> append_config_patched(const ConfigPatched& v);

    // 按位点读事件（含全链哈希校验，由 store 保证）；与 append 互斥。
    Result<std::vector<events::EventEnvelope>> replay(uint64_t since, std::size_t limit) const;

    // 已提交到的最后 seq（与 replay 同锁，避免读到 append 中途的 committed_）。
    uint64_t committed_seq() const;

private:
    ProcessStream() = default;
    std::unique_ptr<logdb::SegmentStore> store_;
    events::StreamRef stream_;
    bool writable_ = false;
    // 下一条 seq 直接取 store_->head_seq()——写端游标的唯一真相源在 store，
    // 本类不缓存，杜绝双源漂移（也无 open 时的 O(n) 全量读回）。
    mutable std::mutex append_mu_;   // 单写者短临界区（门禁白名单登记）
};

}   // namespace oly::process

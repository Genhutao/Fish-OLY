// OLY · logdb —— 组段模式门面（P0-4 S2）：每个分片一个 SharedJournal。
// 只做拓扑校验、尾恢复策略强制与 JournalDomain 写权/生命周期委托；
// 不引入新磁盘格式，也不在 logdb 内依赖 exec。
#pragma once

#include "oly/logdb/journal_domain.hpp"
#include "oly/logdb/stream_log.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

namespace oly::logdb {

// One shard's group-committed journal. The facade owns no write policy of its own:
// bootstrap commits, sealing and draining are delegated so the exec writer lane keeps
// the single-writer invariant. `bind` still returns JournalDomain::BoundStream.
class GroupSegmentLog {
public:
    struct Options {
        SharedJournal::Options journal;   // 容量/归档等；tail_recovery 由 open 强制覆盖
        std::uint32_t shard_index = 0;    // 必须 < journal_count
        std::uint32_t journal_count = 1;  // 本节点分片数（拓扑校验）
        // true 时 base journal 不存在则拒绝打开：启动期宁可失败，也不能静默新建
        // 一个空 journal 丢掉旧历史。
        bool require_existing = false;
    };

    static Result<std::unique_ptr<GroupSegmentLog>> open(std::filesystem::path path,
                                                         Options options);
    ~GroupSegmentLog();
    GroupSegmentLog(const GroupSegmentLog&) = delete;
    GroupSegmentLog& operator=(const GroupSegmentLog&) = delete;

    // 未知流会预留空游标（bootstrap 前允许先拿到可写句柄）。
    Result<std::shared_ptr<StreamLog>> bind(const events::StreamRef& stream);
    // 仅已确认流；未知流返回 logdb:not-found，不预留空游标。
    Result<std::shared_ptr<StreamLog>> bind_confirmed(const events::StreamRef& stream);
    bool contains(const events::StreamRef& stream) const;
    // 引导期多流同组一次同步；返回本组实际提交的 batch 数。
    Result<std::size_t> commit_bootstrap(std::span<JournalBatch> batches);
    // Confirmed streams at entry, for startup discovery. Grants no visibility by itself.
    std::vector<events::StreamRef> streams() const;

    // 写权/生命周期委托；Host 用 domain() 调 WriterSink::activate_journal。
    JournalDomain& domain() noexcept;
    std::shared_ptr<JournalDomain> share_domain() const noexcept;
    bool seal() noexcept;
    bool finish_drain() noexcept;
    std::uint64_t sync_attempts() const noexcept;
    SharedJournal::Status status() const;

    const std::filesystem::path& path() const noexcept;
    std::uint32_t shard_index() const noexcept;
    std::uint32_t journal_count() const noexcept;

private:
    GroupSegmentLog(std::shared_ptr<JournalDomain> domain, std::filesystem::path path,
                    std::uint32_t shard_index, std::uint32_t journal_count) noexcept;

    const std::shared_ptr<JournalDomain> domain_;
    const std::filesystem::path path_;   // 基段路径，仅用于状态面与诊断
    const std::uint32_t shard_index_;
    const std::uint32_t journal_count_;
};

}   // namespace oly::logdb

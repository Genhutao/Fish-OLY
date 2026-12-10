#include "oly/logdb/group_segment_log.hpp"

#include <algorithm>
#include <utility>

namespace oly::logdb {

GroupSegmentLog::GroupSegmentLog(std::shared_ptr<JournalDomain> domain,
                                 std::filesystem::path path, std::uint32_t shard_index,
                                 std::uint32_t journal_count) noexcept
    : domain_(std::move(domain)),
      path_(std::move(path)),
      shard_index_(shard_index),
      journal_count_(journal_count) {}

GroupSegmentLog::~GroupSegmentLog() = default;

Result<std::unique_ptr<GroupSegmentLog>> GroupSegmentLog::open(std::filesystem::path path,
                                                               Options options) {
    // 分片号越界说明装配把 journal 与 session loop 配错了。此时打开任何东西都可能
    // 把数据写到错误的分片，因此先于磁盘访问直接拒绝。
    if (options.journal_count == 0 || options.shard_index >= options.journal_count) {
        return unexpected(err("logdb:topology",
                              "shard_index must be below a positive journal_count"));
    }
    if (options.require_existing) {
        // 用 error_code 版本：调用方要求"历史必须存在"时，权限/IO 错误不能被当成
        // "不存在"而静默新建。
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) return unexpected(err("logdb:io", "cannot stat journal path"));
        if (!exists) {
            return unexpected(err("logdb:missing-journal",
                                  "base journal is missing and require_existing is set"));
        }
    }
    // Group 模式是这条策略的唯一所有者：活动段尾部不完整组从未对外确认，重开时
    // 只丢弃它；完整帧/坏 CRC/非活动段仍由 SharedJournal fail-closed。放在门面里
    // 强制覆盖，避免调用方误用默认 Reject 或自行放宽策略。
    options.journal.tail_recovery =
        SharedJournal::Options::TailRecovery::TruncateIncompleteActiveGroup;
    auto domain = JournalDomain::open(path, options.journal);
    if (!domain) return unexpected(domain.error());
    return std::unique_ptr<GroupSegmentLog>(
        new GroupSegmentLog(std::move(*domain), std::move(path), options.shard_index,
                            options.journal_count));
}

Result<std::shared_ptr<StreamLog>> GroupSegmentLog::bind(const events::StreamRef& stream) {
    return domain_->bind(stream);
}

Result<std::shared_ptr<StreamLog>> GroupSegmentLog::bind_confirmed(
    const events::StreamRef& stream) {
    // JournalDomain 只暴露已确认流快照；先查快照再 bind，避免 pin_cursor 为拼写
    // 错误的流预留一个空游标（那会把"未知流"伪装成可写的新流）。
    if (!contains(stream)) {
        return unexpected(err("logdb:not-found", "stream is not confirmed in the journal"));
    }
    return bind(stream);
}

bool GroupSegmentLog::contains(const events::StreamRef& stream) const {
    const auto confirmed = domain_->streams();
    return std::find(confirmed.begin(), confirmed.end(), stream) != confirmed.end();
}

Result<std::size_t> GroupSegmentLog::commit_bootstrap(std::span<JournalBatch> batches) {
    return domain_->commit_bootstrap(batches);
}

std::vector<events::StreamRef> GroupSegmentLog::streams() const {
    return domain_->streams();
}

JournalDomain& GroupSegmentLog::domain() noexcept {
    return *domain_;
}

std::shared_ptr<JournalDomain> GroupSegmentLog::share_domain() const noexcept {
    return domain_;
}

bool GroupSegmentLog::seal() noexcept {
    return domain_->seal();
}

bool GroupSegmentLog::finish_drain() noexcept {
    return domain_->finish_drain();
}

std::uint64_t GroupSegmentLog::sync_attempts() const noexcept {
    return domain_->sync_attempts();
}

SharedJournal::Status GroupSegmentLog::status() const {
    return domain_->status();
}

const std::filesystem::path& GroupSegmentLog::path() const noexcept {
    return path_;
}

std::uint32_t GroupSegmentLog::shard_index() const noexcept {
    return shard_index_;
}

std::uint32_t GroupSegmentLog::journal_count() const noexcept {
    return journal_count_;
}

}   // namespace oly::logdb

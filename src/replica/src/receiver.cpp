#include "oly/replica/replica.hpp"

#include <cstdio>
#include <utility>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace oly::replica {
namespace {

constexpr std::string_view kEpochFileName = "fence.epoch";
constexpr std::string_view kLeaseFileName = "fence.lease";

// 租约落盘记录：授予的是哪一代、有效期到哪个墙钟时刻。
// 只存这两个数：多余字段会变成"第二份真相"，而它只需要回答一个问题——
// "现在提升会不会与仍可写的旧主重叠"。
struct LeaseRecord {
    std::uint64_t epoch = 0;
    std::int64_t until_unix_ms = 0;
};

Result<std::optional<std::uint64_t>> read_epoch_file(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) return unexpected(err("replica:fence-io", "cannot stat epoch file"));
        return std::optional<std::uint64_t>{};
    }
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (f == nullptr) return unexpected(err("replica:fence-io", "cannot open epoch file"));
    std::uint64_t value = 0;
    const auto got = std::fread(&value, 1, sizeof(value), f);
    std::fclose(f);
    if (got != sizeof(value)) {
        return unexpected(err("replica:fence-corrupt", "epoch file is truncated"));
    }
    return value;
}

// 原子替换 + 真实 sync。epoch 与租约共用这一条路径：两者都是"重启后必须
// 仍然生效的拒绝依据"，弱任何一步都会让拒绝退化成进程内记忆。
Result<void> write_atomic(const std::filesystem::path& path, const void* data,
                          const std::size_t size) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return unexpected(err("replica:fence-io", "cannot create fence directory"));
    const auto temp = std::filesystem::path(path.string() + ".tmp");
    std::FILE* f = std::fopen(temp.string().c_str(), "wb");
    if (f == nullptr) return unexpected(err("replica:fence-io", "cannot create fence temp"));
    if (std::fwrite(data, 1, size, f) != size || std::fflush(f) != 0) {
        std::fclose(f);
        return unexpected(err("replica:fence-io", "cannot write fence record"));
    }
#ifdef _WIN32
    const bool synced = ::_commit(::_fileno(f)) == 0;
#else
    const bool synced = ::fsync(::fileno(f)) == 0;
#endif
    std::fclose(f);
    if (!synced) return unexpected(err("replica:fence-io", "cannot sync fence record"));
#ifdef _WIN32
    // std::filesystem::rename does not replace an existing destination on Windows;
    // MoveFileEx with WRITE_THROUGH is the atomic replacement primitive.
    if (!::MoveFileExW(temp.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(temp, ec);
        return unexpected(err("replica:fence-io", "cannot install fence record"));
    }
#else
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return unexpected(err("replica:fence-io", "cannot install fence record"));
    }
    // Persist the directory entry so the replacement survives a crash.
    const int dir_fd = ::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd >= 0) {
        (void)::fsync(dir_fd);
        (void)::close(dir_fd);
    }
#endif
    return {};
}

Result<std::optional<LeaseRecord>> read_lease_file(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) return unexpected(err("replica:fence-io", "cannot stat lease file"));
        return std::optional<LeaseRecord>{};
    }
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (f == nullptr) return unexpected(err("replica:fence-io", "cannot open lease file"));
    LeaseRecord rec;
    const auto got = std::fread(&rec, 1, sizeof(rec), f);
    std::fclose(f);
    if (got != sizeof(rec)) {
        return unexpected(err("replica:fence-corrupt", "lease file is truncated"));
    }
    // epoch 0 是合法的 legacy 形态：没有代次可比时，租约仍能回答"备份是否还在"。
    return rec;
}

}   // namespace

Receiver::Receiver(std::filesystem::path root, ReceiverOptions opt)
    : root_(std::move(root)), opt_(opt) {}

std::int64_t Receiver::wall_ms() const {
    if (opt_.wall_now) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   opt_.wall_now().time_since_epoch())
            .count();
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

Result<void> Receiver::ensure_epoch_loaded() {
    if (epoch_loaded_) return {};
    const auto path = root_ / kEpochFileName;
    auto stored = read_epoch_file(path);
    if (!stored) return unexpected(stored.error());
    if (stored.value().has_value()) epoch_ = *stored.value();
    // 租约与 epoch 同批加载：拒绝过早提升的依据必须在服务前就位，
    // 而不是"第一次提升时才去读盘"——那时已经晚了。
    auto lease = read_lease_file(root_ / kLeaseFileName);
    if (!lease) return unexpected(lease.error());
    if (lease.value().has_value()) {
        epoch_lease_ = lease.value()->epoch;
        lease_until_unix_ms_ = lease.value()->until_unix_ms;
    }
    // A configured epoch is an explicit promotion: persist it before serving.
    if (opt_.epoch > epoch_) {
        if (auto written = write_atomic(path, &opt_.epoch, sizeof(opt_.epoch)); !written) {
            return unexpected(written.error());
        }
        epoch_ = opt_.epoch;
        // 显式提升同样作废旧租约：新代次不该继承上一代的写窗口。
        if (auto cleared = persist_lease(0, 0); !cleared) return unexpected(cleared.error());
    }
    epoch_loaded_ = true;
    return {};
}

Result<void> Receiver::adopt_epoch(const std::uint64_t epoch) {
    const std::scoped_lock lk(fence_mu_);
    if (auto ready = ensure_epoch_loaded(); !ready) return unexpected(ready.error());
    // 0 = "load only" (normal backup restart). Any positive value is a promotion.
    if (epoch == 0) return {};
    if (epoch < epoch_) {
        return unexpected(err("replica:fenced",
                              "epoch " + std::to_string(epoch) +
                                  " is below persisted epoch " + std::to_string(epoch_)));
    }
    if (epoch == epoch_) return {};
    // P1-6 强制点：旧主可能仍在其租约内写本地。此刻提升 = 让两个节点同时对外
    // 服务，而副本本身完全干净——这种故障在观测面上看不出来。宁可让运维等一个
    // 窗口，也不允许"提升即接管"的默认假设。
    if (epoch_lease_ != 0) {
        const auto until = lease_until_unix_ms_;
        const auto now = wall_ms();
        if (until > now) {
            return unexpected(err("replica:lease-hold",
                                  "epoch " + std::to_string(epoch_lease_) + " may still write for " +
                                      std::to_string(until - now) + " ms"));
        }
    }
    if (auto written = persist_epoch(epoch); !written) return unexpected(written.error());
    return {};
}

Result<void> Receiver::persist_epoch(const std::uint64_t epoch) {
    if (auto written = write_atomic(root_ / kEpochFileName, &epoch, sizeof(epoch)); !written) {
        return unexpected(written.error());
    }
    epoch_ = epoch;
    // 提升完成即作废旧租约：下一份租约只能由新代次自己续得。
    if (auto cleared = persist_lease(0, 0); !cleared) return unexpected(cleared.error());
    return {};
}

Result<void> Receiver::persist_lease(const std::uint64_t epoch, const std::int64_t until_unix_ms) {
    const LeaseRecord rec{epoch, until_unix_ms};
    if (auto written = write_atomic(root_ / kLeaseFileName, &rec, sizeof(rec)); !written) {
        return unexpected(written.error());
    }
    epoch_lease_ = epoch;
    lease_until_unix_ms_ = until_unix_ms;
    return {};
}

Result<std::uint64_t> Receiver::renew_lease(const std::uint64_t epoch) {
    const std::scoped_lock lk(fence_mu_);
    if (auto ready = ensure_epoch_loaded(); !ready) return unexpected(ready.error());
    // 未启用租约：显式 0，调用方据此不得宣称 fencing（而不是假装成功）。
    if (opt_.lease_ms == 0) return std::uint64_t{0};
    if (epoch < epoch_) {
        return unexpected(err("replica:fenced",
                              "epoch " + std::to_string(epoch) +
                                  " is below persisted epoch " + std::to_string(epoch_)));
    }
    if (epoch > epoch_) {
        return unexpected(err("replica:epoch-not-owned",
                              "epoch " + std::to_string(epoch) +
                                  " has not been adopted by this node"));
    }
    const auto until = wall_ms() + static_cast<std::int64_t>(opt_.lease_ms);
    if (auto written = persist_lease(epoch, until); !written) {
        return unexpected(written.error());
    }
    return opt_.lease_ms;
}

std::int64_t Receiver::lease_until_unix_ms() {
    const std::scoped_lock lk(fence_mu_);
    (void)ensure_epoch_loaded();
    return lease_until_unix_ms_;
}

Result<void> Receiver::promise(const std::uint64_t epoch) {
    const std::scoped_lock lk(fence_mu_);
    if (auto ready = ensure_epoch_loaded(); !ready) return unexpected(ready.error());
    if (epoch == 0) {
        return unexpected(err("replica:bad-promise", "promise epoch must be positive"));
    }
    if (epoch < epoch_) {
        return unexpected(err("replica:fenced",
                              "epoch " + std::to_string(epoch) +
                                  " is below persisted epoch " + std::to_string(epoch_)));
    }
    // 幂等：同一代重复承诺直接成功（多数派重试不该被当成新事件）。
    if (epoch == epoch_) return {};
    // 承诺 = 抬升代次 + 作废旧租约。这里**不**做 lease-hold：单个 voter 拒绝
    // 或接受都不构成接管决定，它只承诺"不再接受更低代次"（Raft RequestVote 语义）；
    // 而在旧租约窗口内仍然对外可写，属于新主必须自己等完的那段时间。
    if (auto written = persist_epoch(epoch); !written) return unexpected(written.error());
    return {};
}

std::uint64_t Receiver::epoch() {
    const std::scoped_lock lk(fence_mu_);
    (void)ensure_epoch_loaded();
    return epoch_;
}

Result<std::filesystem::path> Receiver::dir_of(const std::string_view stream) const {
    const auto ref = events::parse_stream_key(stream);
    if (!ref) return unexpected(ref.error());
    if (ref.value().kind != events::StreamKind::Session) {
        // 本批只复制会话流（接管对象）。进程流/身份流各有自己的装配路径，
        // 显式拒绝好过"以为复制了、接管时才发现没有"。
        return unexpected(err("replica:unsupported-stream",
                              "only session streams are replicated in this slice"));
    }
    // 目录命名 = 段存储原样（<root>/<sid>）：接管 = 用 root 当 store_root 起恢复。
    return root_ / encode_ulid(ref.value().id);
}

Result<std::shared_ptr<Receiver::Entry>> Receiver::entry_for(const std::string_view stream) {
    const std::string key{stream};
    // 持表锁跨 open：建流是一次性动作（会话创建时的登记），而"两个收包并发打开
    // 同一目录"会得到两个 SegmentStore 写同一 FILE*——那是不可接受的形态，宁可
    // 让后来的流登记多等一次磁盘扫描。
    const std::scoped_lock lk(map_mu_);
    const auto it = entries_.find(key);
    if (it != entries_.end()) return it->second;

    const auto dir = dir_of(key);
    if (!dir) return unexpected(dir.error());
    auto ref = events::parse_stream_key(key);
    if (!ref) return unexpected(ref.error());
    // open 会扫描既有段并重建索引：**重启即续接**（游标从盘上派生，不存第二份元数据）。
    auto st = logdb::SegmentStore::open(dir.value(), ref.value(), 0, opt_.store);
    if (!st) return unexpected(st.error());

    auto entry = std::make_shared<Entry>();
    entry->store = std::make_shared<logdb::SegmentStore>(std::move(st.value()));
    entries_.emplace(key, entry);
    return entry;
}

std::shared_ptr<Receiver::Entry> Receiver::entry_if_exists(const std::string_view stream) {
    if (const auto e = find(stream)) return e;
    const auto dir = dir_of(stream);
    if (!dir) return nullptr;
    std::error_code ec;
    if (!std::filesystem::exists(dir.value(), ec)) return nullptr;
    const auto opened = entry_for(stream);
    return opened.has_value() ? opened.value() : nullptr;
}

std::shared_ptr<Receiver::Entry> Receiver::find(const std::string_view stream) const {
    const std::scoped_lock lk(map_mu_);
    const auto it = entries_.find(stream);
    return it == entries_.end() ? nullptr : it->second;
}

Result<uint64_t> Receiver::append(const std::string_view stream, const std::string_view payload,
                                  const std::uint64_t epoch) {
    // Fencing gate precedes decode and every write: a stale primary must not even
    // reach idempotent-prefix handling, so its local head stays unchanged.
    {
        const std::scoped_lock lk(fence_mu_);
        if (auto ready = ensure_epoch_loaded(); !ready) return unexpected(ready.error());
        if (epoch < epoch_) {
            return unexpected(err("replica:fenced",
                                  "epoch " + std::to_string(epoch) +
                                      " is below persisted epoch " + std::to_string(epoch_)));
        }
        if (epoch > epoch_) {
            if (auto promoted = persist_epoch(epoch); !promoted) {
                return unexpected(promoted.error());
            }
        }
    }
    auto batch = decode_batch(payload);
    if (!batch) return unexpected(batch.error());
    auto entry = entry_for(stream);
    if (!entry) return unexpected(entry.error());
    const auto& e = entry.value();
    if (batch.value().empty()) return e->store->committed_seq().value_or(0);

    const std::scoped_lock lk(e->mu);
    const auto local = e->store->committed_seq();
    // 幂等：已有前缀跳过。跳过的这一段**不是未验证**——尾部首条的 prev_hash 必须接上
    // 本地链头（append_replicated 验），而链是逐条哈希的，边界一致即前缀一致。
    std::size_t skip = 0;
    while (skip < batch.value().size() && local.has_value() &&
           batch.value()[skip].seq <= *local) {
        ++skip;
    }
    if (skip == batch.value().size()) return local.value_or(0);
    const auto tail = std::span<events::EventEnvelope>(batch.value()).subspan(skip);
    if (auto r = e->store->append_replicated(tail, /*fsync_tail=*/false); !r) {
        return unexpected(r.error());
    }
    e->dirty = true;   // 页缓存可见 ≠ 持久：由复制线 sync_all 收口
    return e->store->committed_seq().value_or(0);
}

std::optional<uint64_t> Receiver::durable_cursor(const std::string_view stream) {
    const auto e = entry_if_exists(stream);
    if (e == nullptr) return std::nullopt;
    const std::scoped_lock lk(e->mu);
    return e->store->durable_seq();
}

Result<std::optional<uint64_t>> Receiver::durable_cursor(const std::string_view stream,
                                                         const std::uint64_t epoch) {
    {
        const std::scoped_lock lk(fence_mu_);
        if (auto ready = ensure_epoch_loaded(); !ready) return unexpected(ready.error());
        if (epoch < epoch_) {
            return unexpected(err("replica:fenced",
                                  "epoch " + std::to_string(epoch) +
                                      " is below persisted epoch " + std::to_string(epoch_)));
        }
        if (epoch > epoch_) {
            if (auto promoted = persist_epoch(epoch); !promoted) {
                return unexpected(promoted.error());
            }
        }
    }
    return durable_cursor(stream);
}

Result<std::size_t> Receiver::sync_all() {
    std::vector<std::shared_ptr<Entry>> list;
    {
        const std::scoped_lock lk(map_mu_);
        list.reserve(entries_.size());
        for (const auto& [k, e] : entries_) list.push_back(e);
    }
    std::size_t synced = 0;
    std::optional<Error> first;
    for (const auto& e : list) {
        const std::scoped_lock lk(e->mu);
        if (!e->dirty) continue;
        auto r = e->store->sync();
        if (!r) {
            if (!first.has_value()) first = r.error();
            continue;   // 保留脏标记：下轮重试，持久游标不前进
        }
        e->dirty = false;
        ++synced;
    }
    if (first.has_value()) return unexpected(std::move(first.value()));
    return synced;
}

std::shared_ptr<logdb::SegmentStore> Receiver::store(const std::string_view stream) {
    const auto e = entry_if_exists(stream);
    return e == nullptr ? nullptr : e->store;
}

std::vector<std::string> Receiver::streams() const {
    const std::scoped_lock lk(map_mu_);
    std::vector<std::string> out;
    out.reserve(entries_.size());
    for (const auto& [k, e] : entries_) out.push_back(k);
    return out;
}

std::filesystem::path Receiver::path_of(const std::string_view stream) const {
    const auto dir = dir_of(stream);
    return dir.has_value() ? dir.value() : std::filesystem::path{};
}

}   // namespace oly::replica

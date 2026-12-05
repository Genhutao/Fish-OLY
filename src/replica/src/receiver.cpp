#include "oly/replica/replica.hpp"

#include <utility>

namespace oly::replica {

Receiver::Receiver(std::filesystem::path root, ReceiverOptions opt)
    : root_(std::move(root)), opt_(opt) {}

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

Result<uint64_t> Receiver::append(const std::string_view stream, const std::string_view payload) {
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

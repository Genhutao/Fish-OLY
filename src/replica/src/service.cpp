#include "oly/replica/replica.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace oly::replica {

ReplicaService::ReplicaService(Shipper* ship, Options opt) : ship_(ship), opt_(std::move(opt)) {
    voters_ = opt_.voters;
    // 配置了租约窗口就等于承诺：没有一份有效租约在手时不得接受写。
    // 从构造起就是 pending，而不是"第一次续租失败后才想起来"。
    if ((ship_ != nullptr || !voters_.empty()) && opt_.lease_ms > 0) {
        lease_supported_.store(true, std::memory_order_release);
    }
    if (opt_.autostart) start();
}

std::size_t ReplicaService::quorum_need() const noexcept {
    // 自己算一票；多数派 = floor(total/2)+1。
    return (voters_.size() + 1) / 2 + 1;
}

ReplicaService::~ReplicaService() { stop(); }

void ReplicaService::attach(std::string stream, StreamSource src) {
    auto entry = std::make_shared<Entry>();
    entry->key = stream;
    entry->src = std::move(src);
    if (entry->src.durable_seq) entry->source = entry->src.durable_seq();
    // 备份游标**不在这里取**：attach 在分片 loop 上（建会话/恢复），一次网络往返
    // 会把网络故障变成"会话创建失败"。首轮 pass 取到即为对齐值。
    StreamStatus st;
    st.stream = stream;
    st.source = entry->source;
    if (st.source.has_value()) st.lag = *st.source + 1;   // 未确认 = 全部未镜像

    const std::scoped_lock lk(mu_);
    entries_.insert_or_assign(std::move(stream), std::move(entry));
    status_.insert_or_assign(st.stream, std::move(st));
}

bool ReplicaService::detach(const std::string_view stream) {
    const std::string key{stream};
    const std::scoped_lock lk(mu_);
    status_.erase(key);
    return entries_.erase(key) != 0;
}

std::size_t ReplicaService::run_once() {
    const std::scoped_lock pass(pass_mu_);

    // ① 备份角色：先把收到的页缓存收口成持久前缀（发送侧只认持久游标）。
    if (opt_.receiver != nullptr) {
        const auto r = opt_.receiver->sync_all();
        if (!r) note_error("receiver: " + r.error().code + " (" + r.error().message + ")");
    }

    // ② 主侧租约：每轮先续租。这是"活分区旧主"的唯一刹车——网络断了不会报错，
    // 只会让截止时刻不再前进；窗口耗尽即停写，不需要任何人来告知。
    // quorum 模式下先确保多数派承诺：没有它，续租窗口只是自己以为的窗口。
    if (!voters_.empty()) {
        (void)promise_quorum_pass(opt_.quorum_epoch);
    }
    renew_lease_pass();

    std::vector<std::shared_ptr<Entry>> list;
    {
        const std::scoped_lock lk(mu_);
        list.reserve(entries_.size());
        for (const auto& [key, e] : entries_) list.push_back(e);
    }
    std::size_t total = 0;
    std::string err;
    if (ship_ != nullptr) {
        for (const auto& e : list) {
            const auto r = ship_one(*e);
            if (!r.has_value()) {
                err = e->key + ": " + r.error().code + " (" + r.error().message + ")";
                // A stale epoch is terminal: the backup has seen a newer generation.
                // Latch it so the API can stop accepting writes on this node.
                if (err.find("fenced") != std::string::npos) {
                    fenced_.store(true, std::memory_order_release);
                }
                continue;
            }
            total += r.value();
        }
        if (!err.empty()) note_error(std::move(err));
    }
    refresh_status(list);
    return total;
}

Result<std::size_t> ReplicaService::ship_one(Entry& e) {
    if (ship_ == nullptr) return 0;   // 备份角色：本节点没有发送面
    if (!e.src.read_range) return unexpected(err("replica:no-source", "stream has no read face"));
    // 先要游标：备份是唯一真相源（纪律②）。本地不存游标，也就没有"本地游标该不该
    // 前进"这类需要跨端协商的状态。
    const auto cursor = ship_->durable_cursor(e.key);
    if (!cursor) return unexpected(cursor.error());
    e.mirrored = cursor.value();
    if (e.src.durable_seq) e.source = e.src.durable_seq();
    if (!e.source.has_value()) return 0;   // 源尚无持久记录

    if (e.mirrored.has_value() && *e.mirrored > *e.source) {
        // 备份比源还新：分叉（两侧各自写过）或对端接错了节点。不猜、不下传。
        return unexpected(err("replica:cursor-ahead",
                              "backup mirrored " + std::to_string(*e.mirrored) + " > source " +
                                  std::to_string(*e.source)));
    }
    const uint64_t from = e.mirrored.has_value() ? *e.mirrored + 1 : 0;
    if (from > *e.source) return 0;   // 已追平

    const auto rows = e.src.read_range(from, opt_.batch_rows);
    if (!rows) return unexpected(rows.error());
    if (rows.value().empty()) return 0;

    const auto payload = encode_batch(rows.value());
    if (auto r = ship_->append(e.key, payload); !r) return unexpected(r.error());
    return rows.value().size();
}

void ReplicaService::refresh_status(const std::vector<std::shared_ptr<Entry>>& pass) {
    const std::scoped_lock lk(mu_);
    for (const auto& e : pass) {
        const auto it = entries_.find(e->key);
        if (it == entries_.end() || it->second.get() != e.get()) continue;   // 已被替换/摘除
        StreamStatus st;
        st.stream = e->key;
        st.source = e->source;
        st.mirrored = e->mirrored;
        if (st.source.has_value()) {
            const uint64_t seen = st.mirrored.has_value() ? *st.mirrored + 1 : 0;
            st.lag = *st.source + 1 > seen ? *st.source + 1 - seen : 0;
        }
        status_.insert_or_assign(e->key, std::move(st));
    }
}

void ReplicaService::note_error(std::string text) {
    const std::scoped_lock lk(err_mu_);
    last_error_ = std::move(text);
}

std::int64_t ReplicaService::now_ms() const {
    const auto tp = opt_.now ? opt_.now() : std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

void ReplicaService::renew_lease_pass() {
    if (opt_.lease_ms == 0) return;
    if (voters_.empty()) {
        // 旧单 peer 形态：数据面对端就是唯一授予方。
        if (ship_ == nullptr) return;
        const auto ttl = ship_->renew_lease();
        if (!ttl) {
            // fenced 是终局（备份已见过更新的代次），其余错误只是"这次没续上"：
            // 截止时刻保持不动，窗口自然耗尽——短暂抖动不该立刻停写。
            if (ttl.error().code == "replica:fenced") {
                fenced_.store(true, std::memory_order_release);
            }
            note_error("lease: " + ttl.error().code + " (" + ttl.error().message + ")");
            return;
        }
        if (ttl.value() == 0) {
            // 对端不授予租约：显式降级为"无 fencing 承诺"，装配方必须能看见。
            lease_supported_.store(false, std::memory_order_release);
            lease_until_ms_.store(0, std::memory_order_release);
            note_error("lease: peer does not grant leases");
            return;
        }
        lease_supported_.store(true, std::memory_order_release);
        const auto window = std::min<std::uint64_t>(ttl.value(), opt_.lease_ms);
        lease_until_ms_.store(now_ms() + static_cast<std::int64_t>(window),
                              std::memory_order_release);
        return;
    }

    // quorum 形态：自己一票 + 成功授予的 voter。多数派缺一不可——
    // 少数派的同意只能证明"还有几个节点活着"，不能证明"没有别人也能写"。
    std::size_t granted = 1;
    std::uint64_t window = 0;
    bool saw_fenced = false;
    for (auto* v : voters_) {
        const auto ttl = v->renew_lease();
        if (!ttl) {
            if (ttl.error().code == "replica:fenced") saw_fenced = true;
            continue;
        }
        if (ttl.value() == 0) continue;   // 该节点不授予租约
        ++granted;
        window = std::max(window, ttl.value());
    }
    if (saw_fenced) {
        // 多数派里已有节点承诺了更高代次：这是"被推翻"的明确信号，
        // 不必等窗口自然耗尽（能通信就不该拖到 TTL）。
        fenced_.store(true, std::memory_order_release);
        note_error("lease: quorum member reports a newer epoch");
        return;
    }
    if (granted < quorum_need() || window == 0) {
        note_error("lease: quorum " + std::to_string(granted) + "/" +
                   std::to_string(quorum_need()));
        return;
    }
    lease_supported_.store(true, std::memory_order_release);
    const auto w = std::min<std::uint64_t>(window, opt_.lease_ms);
    lease_until_ms_.store(now_ms() + static_cast<std::int64_t>(w), std::memory_order_release);
}

bool ReplicaService::promise_quorum_pass(const std::uint64_t epoch) {
    if (voters_.empty() || epoch == 0) return false;
    if (quorum_epoch_.load(std::memory_order_acquire) >= epoch) return true;
    std::size_t promised = 1;   // 自己：本节点已按该代次启动/提升
    std::string first_err;
    for (auto* v : voters_) {
        const auto r = v->promise(epoch);
        if (r) {
            ++promised;
            continue;
        }
        if (first_err.empty()) first_err = r.error().code;
    }
    if (promised < quorum_need()) {
        note_error("quorum: promised " + std::to_string(promised) + "/" +
                   std::to_string(quorum_need()) +
                   (first_err.empty() ? std::string{} : " (" + first_err + ")"));
        return false;
    }
    quorum_epoch_.store(epoch, std::memory_order_release);
    // 多数派已承诺仍不能立刻写：活分区的旧主可能仍在自己的旧窗内写。
    // 这段等待是新主的责任——voter 无从知道何时凑够多数派。
    promotion_hold_until_ms_.store(
        now_ms() + static_cast<std::int64_t>(opt_.lease_ms), std::memory_order_release);
    return true;
}

Result<std::size_t> ReplicaService::promise_quorum(const std::uint64_t epoch) {
    const std::scoped_lock pass(pass_mu_);
    if (voters_.empty()) {
        return unexpected(err("replica:no-quorum", "no voters configured"));
    }
    if (epoch == 0) {
        return unexpected(err("replica:bad-quorum-epoch", "epoch must be positive"));
    }
    if (!promise_quorum_pass(epoch)) {
        return unexpected(err("replica:quorum-unavailable", last_error()));
    }
    return quorum_need();
}

std::string_view ReplicaService::write_block_reason() const {
    if (fenced_.load(std::memory_order_acquire)) return "fenced";
    // 刚取得多数派：等满一个旧窗，避免与仍在旧窗内的旧主同时对外可写。
    const auto hold = promotion_hold_until_ms_.load(std::memory_order_acquire);
    if (hold != 0 && now_ms() < hold) return "promotion-hold";
    if (!lease_supported_.load(std::memory_order_acquire)) return {};
    const auto until = lease_until_ms_.load(std::memory_order_acquire);
    if (until == 0) return "lease-pending";
    if (now_ms() >= until) return "lease-expired";
    return {};
}

bool ReplicaService::writes_blocked() const { return !write_block_reason().empty(); }

std::uint64_t ReplicaService::lease_remaining_ms() const {
    if (!lease_supported_.load(std::memory_order_acquire)) return 0;
    const auto until = lease_until_ms_.load(std::memory_order_acquire);
    if (until == 0) return 0;
    const auto now = now_ms();
    return until > now ? static_cast<std::uint64_t>(until - now) : 0;
}

Result<std::uint64_t> ReplicaService::renew_now() {
    const std::scoped_lock pass(pass_mu_);
    renew_lease_pass();
    if (!lease_supported_.load(std::memory_order_acquire)) {
        return unexpected(err("replica:lease-unsupported", "peer does not grant leases"));
    }
    if (lease_until_ms_.load(std::memory_order_acquire) == 0) {
        return unexpected(err("replica:lease-unavailable", last_error()));
    }
    return lease_remaining_ms();
}

void ReplicaService::start() {
    if (opt_.interval_ms == 0) return;
    {
        const std::scoped_lock lk(wait_mu_);
        if (worker_.joinable()) return;
        stopping_ = false;
    }
    worker_ = std::thread([this] { run_loop(); });
}

void ReplicaService::stop() noexcept {
    {
        const std::scoped_lock lk(wait_mu_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void ReplicaService::run_loop() {
    for (;;) {
        {
            std::unique_lock lk(wait_mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(opt_.interval_ms),
                         [this] { return stopping_; });
            if (stopping_) return;
        }
        (void)run_once();
    }
}

std::vector<StreamStatus> ReplicaService::status() const {
    const std::scoped_lock lk(mu_);
    std::vector<StreamStatus> out;
    out.reserve(status_.size());
    for (const auto& [key, st] : status_) out.push_back(st);
    return out;
}

std::string ReplicaService::last_error() const {
    const std::scoped_lock lk(err_mu_);
    return last_error_;
}

std::size_t ReplicaService::streams() const noexcept {
    const std::scoped_lock lk(mu_);
    return entries_.size();
}

}   // namespace oly::replica

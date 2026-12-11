#include "oly/tier/service.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace oly::tier {

TierService::TierService(PgSink& sink, Options opt) : sink_(sink), opt_(opt) {
    if (opt_.autostart) start();
}

TierService::~TierService() { stop(); }

void TierService::attach(std::string stream, EventSource src) {
    auto entry = std::make_shared<Entry>();
    entry->key = stream;
    entry->tierer = std::make_unique<Tierer>(src, sink_, stream, opt_.tierer);
    entry->src = std::move(src);
    StreamStatus st;
    st.stream = stream;
    st.committed = entry->src.committed_seq ? entry->src.committed_seq() : std::nullopt;
    st.mirrored = sink_.last_mirrored_seq(stream);
    st.cold_uploaded = entry->tierer->cold_uploaded();
    if (st.committed.has_value()) {
        const uint64_t seen = st.mirrored.has_value() ? *st.mirrored + 1 : 0;
        st.lag = *st.committed + 1 > seen ? *st.committed + 1 - seen : 0;
    }
    const std::scoped_lock lk(mu_);
    entries_.insert_or_assign(std::move(stream), std::move(entry));
    status_.insert_or_assign(st.stream, std::move(st));
}

bool TierService::detach(const std::string_view stream) {
    const std::string key{stream};
    const std::scoped_lock lk(mu_);
    status_.erase(key);
    return entries_.erase(key) != 0;
}

std::size_t TierService::run_once() {
    const std::scoped_lock pass(pass_mu_);
    std::vector<std::shared_ptr<Entry>> list;
    {
        const std::scoped_lock lk(mu_);
        list.reserve(entries_.size());
        for (const auto& [key, e] : entries_) list.push_back(e);
    }
    std::size_t total = 0;
    std::string err;
    for (const auto& e : list) {
        const auto r = e->tierer->mirror();
        if (!r.has_value()) {
            // 只记最新一条：lag 是持续指标，错误文本用于定位"哪个 sink/流"。
            err = e->key + ": " + r.error().code + " (" + r.error().message + ")";
        } else {
            total += r.value();
        }
        // 冷段与事件镜像同属一轮归档；源的 cold_segments 为空 = 空操作。
        const auto cold = e->tierer->mirror_cold_segments();
        if (!cold.has_value()) {
            err = e->key + ": " + cold.error().code + " (" + cold.error().message + ")";
        }
    }
    if (!err.empty()) {
        const std::scoped_lock lk(err_mu_);
        last_error_ = err;
    }
    refresh_status(list);
    return total;
}

void TierService::refresh_status(const std::vector<std::shared_ptr<Entry>>& pass) {
    const std::scoped_lock lk(mu_);
    for (const auto& e : pass) {
        const auto it = entries_.find(e->key);
        if (it == entries_.end() || it->second.get() != e.get()) continue;   // 已被替换/摘除
        StreamStatus st;
        st.stream = e->key;
        st.mirrored = e->tierer->mirrored_seq();
        st.committed = e->src.committed_seq ? e->src.committed_seq() : std::nullopt;
        st.lag = e->tierer->lag();
        st.cold_uploaded = e->tierer->cold_uploaded();
        status_.insert_or_assign(e->key, std::move(st));
    }
}

void TierService::start() {
    if (opt_.interval_ms == 0) return;
    {
        const std::scoped_lock lk(wait_mu_);
        if (worker_.joinable()) return;
        stopping_ = false;
    }
    worker_ = std::thread([this] { run_loop(); });
}

void TierService::stop() noexcept {
    {
        const std::scoped_lock lk(wait_mu_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void TierService::run_loop() {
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

std::vector<StreamStatus> TierService::status() const {
    const std::scoped_lock lk(mu_);
    std::vector<StreamStatus> out;
    out.reserve(status_.size());
    for (const auto& [key, st] : status_) out.push_back(st);
    return out;
}

std::string TierService::last_error() const {
    const std::scoped_lock lk(err_mu_);
    return last_error_;
}

std::size_t TierService::streams() const noexcept {
    const std::scoped_lock lk(mu_);
    return entries_.size();
}

}   // namespace oly::tier

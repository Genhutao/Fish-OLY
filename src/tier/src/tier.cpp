#include "oly/tier/tier.hpp"

#include "oly/codec/codec.hpp"

#include <algorithm>

namespace oly::tier {

namespace {
constexpr char kHex[] = "0123456789abcdef";
}   // namespace

std::string stream_key(const events::StreamRef& stream) {
    std::string out;
    out.reserve(4 + stream.id.size() * 2);
    out += std::to_string(static_cast<int>(stream.kind));
    out.push_back(':');
    for (const auto b : stream.id) {
        const auto v = std::to_integer<uint8_t>(b);
        out.push_back(kHex[v >> 4]);
        out.push_back(kHex[v & 0x0F]);
    }
    return out;
}

Tierer::Tierer(EventSource src, PgSink& sink, std::string stream, const TiererOptions opts)
    : src_(std::move(src)), sink_(sink), stream_(std::move(stream)), opts_(opts) {}

Result<void> Tierer::sync_from_sink() {
    const auto remote = sink_.last_mirrored_seq(stream_);
    if (!remote.has_value()) {
        // sink 尚无该流镜像：保持本地游标（本地是属主状态，sink 只是投影）。
        return {};
    }
    // 对齐：取 max(本地, sink)——sink 落后（commit 未收口）时从本地续推；
    // 本地丢失（重启）时从 sink 恢复。两端都空 = 从零开始。
    if (!mirrored_.has_value() || *remote > *mirrored_) mirrored_ = remote;
    return {};
}

MirrorRow to_row(const events::EventEnvelope& e) {
    // payload 文本化：canonical 字节逐字节十六进制（PG text 列安全；解析由
    // 查询侧负责——归档镜像保持"原样保存、不做 schema 投影"的边界纪律）。
    MirrorRow r;
    r.seq = e.seq;
    r.stream = stream_key(e.stream);
    r.type = e.type;
    r.ts_ms = static_cast<uint64_t>(e.wall_ms);
    const auto canon = events::canonical_bytes(e);
    r.payload.reserve(canon.size() * 2);
    for (const auto b : canon) {
        const auto v = static_cast<uint8_t>(b);
        r.payload.push_back(kHex[v >> 4]);
        r.payload.push_back(kHex[v & 0x0F]);
    }
    return r;
}

Result<std::size_t> Tierer::mirror() {
    (void)sync_from_sink();
    const auto committed = src_.committed_seq();
    if (!committed.has_value()) return 0;   // 尚无已持久记录

    // seq 域从 0 起（会话/进程流创世即 seq=0）：空游标 → 从 0 读。
    if (mirrored_.has_value() && *committed < *mirrored_) {
        return unexpected(err("tier:committed-behind",
                              "持久游标落后于镜像游标（源被回滚？宁拒勿猜）"));
    }
    const uint64_t from = mirrored_.has_value() ? *mirrored_ + 1 : 0;
    // 未镜像记录数：seq 连续无空洞 → committed - 已镜像上界。
    const uint64_t seen = mirrored_.has_value() ? *mirrored_ + 1 : 0;
    const uint64_t lag_now = *committed + 1 - seen;
    if (lag_now < opts_.min_lag_to_run) return 0;

    auto records = src_.read_range(from, opts_.batch_rows);
    if (!records.has_value()) return unexpected(records.error());
    // completed-cursor 纪律：源可能返回超过持久游标的记录（读面未裁剪）——
    // 只镜像已收口前缀（未收口记录对 tierer 不可见：drain ≠ 已提交）。
    std::vector<events::EventEnvelope> visible;
    visible.reserve(records->size());
    for (auto& e : *records) {
        if (e.seq > *committed) break;
        visible.push_back(std::move(e));
    }
    records->swap(visible);
    if (records->empty()) return 0;

    std::vector<MirrorRow> rows;
    rows.reserve(records->size());
    for (const auto& e : *records) rows.push_back(to_row(e));

    // 批量 COPY 三段式；任一步失败 → 整批丢弃、游标不动（05 §8：归档不可用
    // 只影响归档，镜像重试等价——源记录不可变，重投幂等）。
    if (const auto b = sink_.begin_copy(); !b.has_value()) return unexpected(b.error());
    if (const auto c = sink_.copy(rows); !c.has_value()) return unexpected(c.error());
    if (const auto k = sink_.commit(); !k.has_value()) return unexpected(k.error());

    mirrored_ = rows.back().seq;
    return rows.size();
}

std::size_t Tierer::mirror_cold_segments() {
    if (!src_.cold_segments) return 0;
    std::size_t n = 0;
    for (const auto& [name, bytes] : src_.cold_segments()) {
        // 去重下界 = 本轮计数；真实 sink 幂等（同名段重复上传覆盖同键）。
        if (sink_.attach_cold_segment(stream_, name,
                                      std::span{bytes.data(), bytes.size()})
                .has_value()) {
            ++n;
        }
    }
    cold_uploaded_ += n;
    return n;
}

uint64_t Tierer::lag() const noexcept {
    const auto committed = src_.committed_seq();
    if (!committed.has_value()) return 0;
    const uint64_t seen = mirrored_.has_value() ? *mirrored_ + 1 : 0;
    return *committed + 1 > seen ? *committed + 1 - seen : 0;
}

}   // namespace oly::tier

#include "oly/replica/replica.hpp"

#include "oly/codec/codec.hpp"

namespace oly::replica {

namespace {
std::span<const std::byte> as_bytes(const std::string_view s) {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}
}   // namespace

std::string encode_batch(const std::span<const events::EventEnvelope> batch) {
    codec::Encoder enc;
    enc.u32(static_cast<uint32_t>(batch.size()));
    for (const auto& e : batch) {
        const auto wire = events::encode_envelope(e);
        enc.u32(static_cast<uint32_t>(wire.size()));
        enc.raw(wire);
    }
    const auto buf = std::move(enc).take();
    return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
}

Result<std::vector<events::EventEnvelope>> decode_batch(const std::string_view payload) {
    codec::Decoder d(as_bytes(payload));
    const uint32_t count = d.u32();
    if (!d.ok()) return unexpected(err("replica:bad-batch", "short header"));
    if (count > kMaxBatchFrames) {
        return unexpected(err("replica:bad-batch", "batch too large: " + std::to_string(count)));
    }
    // 分配前先用剩余长度做上界：每条至少有 4 字节长度前缀。坏包不能放大成内存炸弹。
    if (static_cast<std::size_t>(count) * 4 > d.remaining()) {
        return unexpected(err("replica:bad-batch", "count exceeds payload"));
    }
    std::vector<events::EventEnvelope> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t len = d.u32();
        if (!d.ok() || len == 0 || static_cast<std::size_t>(len) > d.remaining()) {
            return unexpected(err("replica:bad-batch", "record " + std::to_string(i) +
                                                          " framing broken"));
        }
        const auto wire = d.raw(len);
        if (!d.ok()) return unexpected(err("replica:bad-batch", "truncated record"));
        auto e = events::decode_envelope(wire);
        if (!e) return unexpected(e.error());   // 逐帧 hash 已被 decode 校验
        out.push_back(std::move(e.value()));
    }
    if (d.remaining() != 0) {
        return unexpected(err("replica:bad-batch", "trailing bytes after last record"));
    }
    return out;
}

}   // namespace oly::replica

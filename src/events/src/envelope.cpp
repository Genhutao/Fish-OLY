#include "oly/events/envelope.hpp"

#include "oly/core/hash.hpp"

namespace oly::events {

std::vector<std::byte> canonical_bytes(const EventEnvelope& e) {
    codec::Encoder enc;
    enc.u8(static_cast<uint8_t>(e.kind));
    enc.u8(static_cast<uint8_t>(e.stream.kind));
    enc.ulid(e.stream.id);
    enc.u64(e.seq);
    enc.u64(e.tick);
    enc.i64(e.wall_ms);
    enc.ulid(e.command.bytes());
    enc.u32(static_cast<uint32_t>(e.causes.size()));
    for (const auto& c : e.causes) enc.ulid(c);
    enc.ulid(e.actor.bytes());
    enc.ulid(e.on_behalf_of.bytes());
    enc.text(e.type);
    enc.u16(e.schema_ver);
    enc.bytes(e.payload_bin);
    enc.content(e.prev_hash.bytes);
    return std::move(enc).take();
}

void seal(EventEnvelope& e) { e.hash = chain_hash(e.prev_hash, canonical_bytes(e)); }

void seal_with_canonical(EventEnvelope& e, std::vector<std::byte>& canonical_out) {
    canonical_out = canonical_bytes(e);
    e.hash = chain_hash(e.prev_hash, canonical_out);
}

std::vector<std::byte> encode_envelope(const EventEnvelope& e) {
    codec::Encoder enc;
    enc.raw(canonical_bytes(e));
    enc.content(e.hash.bytes);
    return std::move(enc).take();
}

std::vector<std::byte> encode_envelope(const EventEnvelope& e,
                                       const std::span<const std::byte> canonical) {
    codec::Encoder enc;
    enc.raw(canonical);
    enc.content(e.hash.bytes);
    return std::move(enc).take();
}

Result<EventEnvelope> decode_envelope(const std::span<const std::byte> wire) {
    codec::Decoder d(wire);
    EventEnvelope e;
    e.kind = static_cast<EventKind>(d.u8());
    e.stream.kind = static_cast<StreamKind>(d.u8());
    e.stream.id = d.ulid();
    e.seq = d.u64();
    e.tick = d.u64();
    e.wall_ms = d.i64();
    e.command = CommandId::from_bytes(d.ulid());
    const uint32_t cause_count = d.u32();
    if (!d.ok()) return unexpected(d.error());
    // Two IDs, two length prefixes, schema version and two hashes must still fit.
    constexpr std::size_t kTailMinBytes = 2 * 16 + 2 * 4 + 2 + 2 * 32;
    if (d.remaining() < kTailMinBytes || cause_count > (d.remaining() - kTailMinBytes) / 16) {
        return unexpected(err("events:framing", "cause count exceeds record bounds"));
    }
    e.causes.reserve(cause_count);
    for (uint32_t i = 0; i < cause_count; ++i) e.causes.push_back(d.ulid());
    e.actor = PrincipalId::from_bytes(d.ulid());
    e.on_behalf_of = PrincipalId::from_bytes(d.ulid());
    e.type = d.text();
    e.schema_ver = d.u16();
    e.payload_bin = d.bytes();
    e.prev_hash = ContentId::from_bytes(d.content());
    e.hash = ContentId::from_bytes(d.content());

    if (!d.ok()) return unexpected(d.error());
    if (d.remaining() != 0) return unexpected(err("events:framing", "trailing envelope bytes"));

    // 精确消费后，原线格式去掉末尾 hash 就是规范字节，不必解码后重新编码。
    if (chain_hash(e.prev_hash, wire.first(wire.size() - e.hash.bytes.size())) != e.hash) {
        return unexpected(err("events:hash-mismatch", "envelope hash verification failed"));
    }
    return e;
}

namespace {
constexpr char kHex[] = "0123456789abcdef";

int hex_val(const char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
}   // namespace

std::string stream_key(const StreamRef& stream) {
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

Result<StreamRef> parse_stream_key(const std::string_view key) {
    const auto colon = key.find(':');
    if (colon == std::string_view::npos || colon != 1) {
        return unexpected(err("events:bad-stream-key", "stream key must be kind:hex-id"));
    }
    const int k = key[0] - '0';
    if (k != static_cast<int>(StreamKind::Session) && k != static_cast<int>(StreamKind::Identity) &&
        k != static_cast<int>(StreamKind::Process)) {
        return unexpected(err("events:bad-stream-key", "unknown stream kind"));
    }
    const auto hex = key.substr(colon + 1);
    if (hex.size() != 32) {
        return unexpected(err("events:bad-stream-key", "stream id must be 32 hex chars"));
    }
    StreamRef out;
    out.kind = static_cast<StreamKind>(k);
    for (std::size_t i = 0; i < out.id.size(); ++i) {
        const int hi = hex_val(hex[2 * i]);
        const int lo = hex_val(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return unexpected(err("events:bad-stream-key", "stream id is not hex"));
        }
        out.id[i] = static_cast<std::byte>((hi << 4) | lo);
    }
    return out;
}

}   // namespace oly::events

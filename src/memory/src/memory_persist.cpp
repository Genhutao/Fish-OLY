#include "oly/memory/memory_persist.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"
#include "oly/log/log.hpp"

#include <bit>
#include <cstdio>
#include <cstring>
#include <memory>
#include <utility>

namespace oly::memory {
namespace {

constexpr char kMagic[8] = {'O', 'L', 'Y', 'M', 'E', 'M', '0', '1'};
constexpr uint16_t kFormatVer = 1;
constexpr uint16_t kMinReadableVer = 1;
// magic(8) + ver(2) + body_len(4) + sha256(32)
constexpr std::size_t kFrameHeader = 8 + 2 + 4 + 32;

struct FileCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f != nullptr) std::fclose(f);
    }
};

void encode_entry(codec::Encoder& e, const StoredEntry& se) {
    e.content(se.first.bytes);
    const auto& x = se.second;
    e.ulid(x.id.bytes());
    e.ulid(x.owner.bytes());
    e.ulid(x.persona.bytes());
    e.ulid(x.session.bytes());
    e.u32(static_cast<uint32_t>(x.source_seqs.size()));
    for (const auto s : x.source_seqs) e.u64(s);
    e.i64(x.card_version);
    e.u8(static_cast<uint8_t>(x.kind));
    e.text(x.content);
    e.u64(std::bit_cast<uint64_t>(x.importance));
    e.u64(x.valid.from_seq);
    e.u64(x.valid.to_seq);
    e.i64(x.generation);
    e.u64(std::bit_cast<uint64_t>(x.confidence));
    e.u64(x.observed_seq);
    e.ulid(x.supersedes.bytes());
    e.u64(std::bit_cast<uint64_t>(x.initial_importance));
    e.u64(x.last_seq);
    e.u32(static_cast<uint32_t>(x.tags.size()));
    for (const auto& t : x.tags) e.text(t);
}

bool decode_entry(codec::Decoder& d, StoredEntry& se) {
    se.first = ContentId::from_bytes(d.content());
    auto& x = se.second;
    x.id = MemoryId::from_bytes(d.ulid());
    x.owner = PrincipalId::from_bytes(d.ulid());
    x.persona = PrincipalId::from_bytes(d.ulid());
    x.session = SessionId::from_bytes(d.ulid());
    const auto nseq = d.u32();
    if (!d.ok() || nseq > (1u << 20)) return false;   // 防御：坏长度不做巨量分配
    x.source_seqs.clear();
    x.source_seqs.reserve(nseq);
    for (uint32_t i = 0; i < nseq && d.ok(); ++i) x.source_seqs.push_back(d.u64());
    x.card_version = static_cast<int>(d.i64());
    x.kind = static_cast<EntryKind>(d.u8());
    x.content = d.text();
    x.importance = std::bit_cast<double>(d.u64());
    x.valid.from_seq = d.u64();
    x.valid.to_seq = d.u64();
    x.generation = static_cast<int>(d.i64());
    x.confidence = std::bit_cast<double>(d.u64());
    x.observed_seq = d.u64();
    x.supersedes = MemoryId::from_bytes(d.ulid());
    x.initial_importance = std::bit_cast<double>(d.u64());
    x.last_seq = d.u64();
    const auto ntags = d.u32();
    if (!d.ok() || ntags > (1u << 20)) return false;
    x.tags.clear();
    x.tags.reserve(ntags);
    for (uint32_t i = 0; i < ntags && d.ok(); ++i) x.tags.push_back(d.text());
    return d.ok();
}

}   // namespace

Result<void> save_memory_dump(const std::filesystem::path& file,
                              const std::span<const StoredEntry> items) {
    codec::Encoder body;
    body.u32(static_cast<uint32_t>(items.size()));
    for (const auto& se : items) encode_entry(body, se);
    const auto bytes = std::move(body).take();
    const auto hash = sha256(bytes);

    codec::Encoder head;
    head.raw({reinterpret_cast<const std::byte*>(kMagic), 8});
    head.u16(kFormatVer);
    head.u32(static_cast<uint32_t>(bytes.size()));
    head.content(hash.bytes);
    auto out = std::move(head).take();
    out.insert(out.end(), bytes.begin(), bytes.end());

    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec) return unexpected(err("memory:io", ec.message()));

    const auto tmp = file.string() + ".tmp";
    {
        const std::unique_ptr<std::FILE, FileCloser> f(std::fopen(tmp.c_str(), "wb"));
        if (f == nullptr) return unexpected(err("memory:io", "cannot create " + tmp));
        if (std::fwrite(out.data(), 1, out.size(), f.get()) != out.size()) {
            return unexpected(err("memory:io", "short write on memory dump"));
        }
        if (std::fflush(f.get()) != 0) return unexpected(err("memory:io", "fflush failed"));
    }
    std::filesystem::rename(tmp, file, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return unexpected(err("memory:io", "rename failed: " + ec.message()));
    }
    return {};
}

Result<std::optional<MemDump>> load_memory_dump(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return std::optional<MemDump>{};   // 首次启动

    const std::unique_ptr<std::FILE, FileCloser> f(std::fopen(file.string().c_str(), "rb"));
    if (f == nullptr) return std::optional<MemDump>{};

    std::vector<std::byte> frame(kFrameHeader);
    if (std::fread(frame.data(), 1, frame.size(), f.get()) != frame.size()) {
        OLY_LOG_WARN(memory, "mem dump truncated header file={}", file.filename().string());
        return std::optional<MemDump>{};
    }
    codec::Decoder hd(frame);
    if (std::memcmp(hd.raw(8).data(), kMagic, 8) != 0) {
        OLY_LOG_WARN(memory, "mem dump bad magic file={}", file.filename().string());
        return std::optional<MemDump>{};
    }
    const auto ver = hd.u16();
    if (ver < kMinReadableVer || ver > kFormatVer) {
        OLY_LOG_WARN(memory, "mem dump ver out of window ver={}", ver);
        return std::optional<MemDump>{};
    }
    const uint32_t body_len = hd.u32();
    const auto want_hash = hd.content();
    std::vector<std::byte> body(body_len);
    if (std::fread(body.data(), 1, body.size(), f.get()) != body.size()) {
        OLY_LOG_WARN(memory, "mem dump truncated body file={}", file.filename().string());
        return std::optional<MemDump>{};
    }
    if (sha256(body).bytes != want_hash) {
        OLY_LOG_WARN(memory, "mem dump hash mismatch file={}", file.filename().string());
        return std::optional<MemDump>{};
    }

    codec::Decoder d(body);
    const auto count = d.u32();
    if (!d.ok() || count > (1u << 24)) return std::optional<MemDump>{};
    MemDump out;
    out.ver = ver;
    out.items.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!decode_entry(d, out.items[i])) {
            OLY_LOG_WARN(memory, "mem dump entry decode failed at={}", i);
            return std::optional<MemDump>{};
        }
    }
    if (!d.ok()) return std::optional<MemDump>{};
    return std::optional<MemDump>{std::move(out)};
}

}   // namespace oly::memory

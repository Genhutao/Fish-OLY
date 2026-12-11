#include "oly/session/snapshot.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"
#include "oly/log/log.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace oly::session {
namespace {

constexpr char kMagic[8] = {'O', 'L', 'Y', 'S', 'N', 'A', 'P', '1'};
constexpr uint16_t kFormatVer = 5;   // v5: full PrincipalId presence/scoring keys
constexpr uint16_t kMinReadableVer = 1;   // 兼容窗下沿（v1 经 upcaster 读入）
// magic(8) + ver(2) + body_len(4) + hash(32)
constexpr std::size_t kFrameHeader = 8 + 2 + 4 + 32;

struct SnapCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f != nullptr) std::fclose(f);
    }
};

std::filesystem::path snap_path(const std::filesystem::path& dir, const uint64_t seq) {
    char name[32];
    std::snprintf(name, sizeof(name), "snap-%016llu.bin", static_cast<unsigned long long>(seq));
    return dir / name;
}

uint64_t parse_snap_seq(const std::filesystem::path& p) {
    const auto stem = p.stem().string();   // "snap-0000000000000042"
    uint64_t v = 0;
    if (stem.size() == 21 && stem.starts_with("snap-")) {
        std::from_chars(stem.data() + 5, stem.data() + 21, v);
    }
    return v;
}

std::vector<std::byte> encode_body(const SnapshotData& s) {
    codec::Encoder e;
    e.u64(s.seq);
    e.u64(s.ticks);
    e.u32(static_cast<uint32_t>(s.messages.size()));
    for (const auto& m : s.messages) {
        e.u64(m.seq);
        e.ulid(m.actor.bytes());
        e.text(m.text);
    }
    // v5：在场模式键为完整 ULID；v3/v4 的前缀键只在旧版解码分支消费。
    e.u32(static_cast<uint32_t>(s.presence.size()));
    for (const auto& [key, pr] : s.presence) {
        e.ulid(key.bytes());
        e.u8(static_cast<uint8_t>(pr.mode));
        e.u64(pr.since_tick);
    }
    // v4：角色驱动态（P2）。浮点用 IEEE754 位型直写（不引入新的编码约定，
    // 也不参与事件哈希链——快照只做恢复加速，写读两端同一编译器族）。
    e.u32(static_cast<uint32_t>(s.scoring.size()));
    for (const auto& [key, st] : s.scoring) {
        e.ulid(key.bytes());
        e.u32(std::bit_cast<uint32_t>(st.energy));
        e.u32(std::bit_cast<uint32_t>(st.streak));
        e.u32(st.cooldown);
        e.u32(std::bit_cast<uint32_t>(st.activity_ema));
    }
    return std::move(e).take();
}

// 相邻 upcaster：v1 投影 (seq,text) → v2 (seq,actor,text)。
// v1 无 actor；置 nil——recover 侧 nil-actor 消息不回感知窗口，
// 投影/REST 读端不受影响（快照仅加速恢复，事实链本就携带 actor）。
domain::Msg upcast_v1_message(const uint64_t seq, std::string text) {
    return domain::Msg{seq, domain::PrincipalId{}, std::move(text)};
}

// 解析 body：损坏可回退更旧快照；无法无损升级的身份状态必须显式报错。
Result<void> decode_body(const uint16_t ver, const std::vector<std::byte>& body, SnapshotData& s) {
    codec::Decoder bd(body);
    s.seq = bd.u64();
    s.ticks = bd.u64();
    const uint32_t count = bd.u32();
    if (count > bd.remaining() / (ver >= 2 ? 28 : 12)) {
        return unexpected(err("snapshot:corrupt", "invalid message count"));
    }
    s.messages.clear();
    s.messages.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto seq = bd.u64();
        if (ver >= 2) {
            const auto actor = bd.ulid();
            auto text = bd.text();
            if (!bd.ok()) break;
            s.messages.push_back(domain::Msg{seq, domain::PrincipalId::from_bytes(actor), std::move(text)});
        } else {
            auto text = bd.text();
            if (!bd.ok()) break;
            s.messages.push_back(upcast_v1_message(seq, std::move(text)));
        }
    }
    s.presence.clear();
    if (ver >= 3 && bd.ok()) {
        const uint32_t pcount = bd.u32();
        if (pcount > bd.remaining() / (ver >= 5 ? 25 : 17)) {
            return unexpected(err("snapshot:corrupt", "invalid presence count"));
        }
        if (ver >= 5) s.presence.reserve(pcount);
        for (uint32_t i = 0; i < pcount && bd.ok(); ++i) {
            domain::PrincipalId key;
            if (ver >= 5) key = domain::PrincipalId::from_bytes(bd.ulid());
            else (void)bd.u64();   // 不从旧前缀猜身份；全流事件重建 presence。
            const auto mode = bd.u8();
            const auto since = bd.u64();
            if (!bd.ok()) break;
            if (ver >= 5) {
                s.presence.emplace_back(
                    key, domain::Presence{static_cast<domain::PresenceMode>(mode), since});
            }
        }
        if (ver < 5 && pcount != 0) {
            OLY_LOG_WARN(session, "session.snapshot.presence-cache-discard from=v{} count={} rebuild=events",
                         ver, pcount);
        }
    }
    s.scoring.clear();
    bool legacy_scoring = false;
    if (ver >= 4 && bd.ok()) {
        const uint32_t scount = bd.u32();
        if (scount > bd.remaining() / (ver >= 5 ? 32 : 24)) {
            return unexpected(err("snapshot:corrupt", "invalid scoring count"));
        }
        legacy_scoring = ver < 5 && scount != 0;
        if (ver >= 5) s.scoring.reserve(scount);
        for (uint32_t i = 0; i < scount && bd.ok(); ++i) {
            domain::PrincipalId key;
            if (ver >= 5) key = domain::PrincipalId::from_bytes(bd.ulid());
            else (void)bd.u64();
            ScoringState st;
            st.energy = std::bit_cast<float>(bd.u32());
            st.streak = std::bit_cast<float>(bd.u32());
            st.cooldown = bd.u32();
            st.activity_ema = std::bit_cast<float>(bd.u32());
            if (!bd.ok()) break;
            if (ver >= 5) s.scoring.emplace_back(key, st);
        }
    }
    if (!bd.ok() || bd.remaining() != 0 || s.messages.size() != count) {
        return unexpected(err("snapshot:corrupt", "snapshot body framing mismatch"));
    }
    if (legacy_scoring) {
        return unexpected(err("snapshot:identity-upgrade",
                              "v4 scoring stores only principal prefixes; full identity upgrade required"));
    }
    return {};
}

}   // namespace

Result<ContentId> write_snapshot(const std::filesystem::path& dir, const SnapshotData& snap) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return unexpected(err("snapshot:io", ec.message()));

    const auto body = encode_body(snap);
    const auto hash = sha256(body);

    codec::Encoder head;
    head.raw({reinterpret_cast<const std::byte*>(kMagic), 8});
    head.u16(kFormatVer);
    head.u32(static_cast<uint32_t>(body.size()));
    head.content(hash.bytes);
    auto out = std::move(head).take();
    out.insert(out.end(), body.begin(), body.end());

    // P20 writer→finalized 两记录形态：先写 tmp（listing 不识别），后 rename 原子发布。
    // 半写崩溃只留 .tmp 孤儿（下次拍覆盖），.bin 永远是完整帧。
    const auto path = snap_path(dir, snap.seq);
    const auto tmp = path.string() + ".tmp";
    {
        const std::unique_ptr<std::FILE, SnapCloser> f(std::fopen(tmp.c_str(), "wb"));
        if (f == nullptr) return unexpected(err("snapshot:io", "cannot create " + tmp));
        if (std::fwrite(out.data(), 1, out.size(), f.get()) != out.size()) {
            return unexpected(err("snapshot:io", "short write on snapshot"));
        }
        std::fflush(f.get());
    }
    std::error_code rec;
    std::filesystem::rename(tmp, path, rec);
    if (rec) {
        std::filesystem::remove(tmp, rec);   // 目标存在（重拍同锚）等情形：放弃本次发布
    }
    return hash;
}

Result<std::optional<SnapshotData>> load_latest_snapshot(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    // 目录不存在 = 从未拍过快照 = 正常「无快照」，走全量重放。
    // 缺失目录不是 IO 错误，directory_iterator 的 ec 必须先判目录存在，
    // 导致任何尚未拍快照的会话都无法重启恢复（R9 回归取证）。
    if (std::filesystem::exists(dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".bin" &&
                entry.path().stem().string().starts_with("snap-")) {
                files.push_back(entry.path());
            }
        }
        if (ec) return unexpected(err("snapshot:io", ec.message()));
    }
    if (files.empty()) return std::optional<SnapshotData>{};   // 无快照：启动走全量重放

    // seq 降序取最新有效；损坏/半写跳过（异步拍允许，05 §5）
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return parse_snap_seq(a) > parse_snap_seq(b);
    });
    for (const auto& path : files) {
        const std::unique_ptr<std::FILE, SnapCloser> f(std::fopen(path.string().c_str(), "rb"));
        if (f == nullptr) continue;
        std::vector<std::byte> frame(kFrameHeader);
        if (std::fread(frame.data(), 1, frame.size(), f.get()) != frame.size()) continue;

        codec::Decoder d(frame);
        if (std::memcmp(d.raw(8).data(), kMagic, 8) != 0) continue;
        const auto ver = d.u16();
        if (ver < kMinReadableVer || ver > kFormatVer) continue;   // 兼容窗外 → 试更旧
        const uint32_t body_len = d.u32();
        const auto hash_bytes = d.content();
        std::vector<std::byte> body(body_len);
        if (std::fread(body.data(), 1, body.size(), f.get()) != body.size()) continue;
        if (sha256(body).bytes != hash_bytes) continue;   // 内容哈希锚不符 → 试更旧

        // 淘汰窗口可观测点：命中旧版即说明部署目录里还有旧格式。
        // 这条 WARN 不是"出了问题"，而是淘汰判据的取证渠道：
        // 连续一个发布周期为零 → 可以提高 kMinReadableVer 并删掉对应分支。
        if (ver < kFormatVer) {
            OLY_LOG_WARN(session, "session.snapshot.upcast from=v{} to=v{} path={}",
                         ver, kFormatVer, path.filename().string());
        }
        SnapshotData s;
        if (const auto decoded = decode_body(ver, body, s); !decoded) {
            if (decoded.error().code == "snapshot:identity-upgrade") {
                return unexpected(decoded.error());
            }
            continue;
        }
        s.body_hash = ContentId::from_bytes(hash_bytes);
        return s;
    }
    return std::optional<SnapshotData>{};   // 全部损坏 → 视同无快照
}

}   // namespace oly::session

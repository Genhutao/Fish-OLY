// 64 位桶键：唯一实现（core/id.hpp）+ 全部派生键收敛一致性（05 §R10）
//
// 历史：曾有「三份手写实现、两种字节序」——UlidId::key()/ContentId::key() 小端，
// domain::ulid_key 大端，SessionRuntime::key 大端。各体系内部自洽故不是活 bug，
// 但多份镜像必然漂移。本用例钉死：两种字节序各自正确，且所有派生键都走到唯一实现。
#include <oly/core/id.hpp>
#include <oly/domain/domain.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace {

// 可辨识字节序的样本：byte[0]=0x01 … byte[7]=0x08
oly::Ulid::Bytes sample_bytes() {
    oly::Ulid::Bytes b{};
    for (std::size_t i = 0; i < 8; ++i) b[i] = std::byte{static_cast<unsigned char>(i + 1)};
    return b;
}

constexpr uint64_t kLe = 0x0807060504030201ull;   // byte[0] 在最低位
constexpr uint64_t kBe = 0x0102030405060708ull;   // byte[0] 在最高位

}   // namespace

TEST_CASE("64 位键：两种字节序的取值各自正确", "[core][key]") {
    const auto b = sample_bytes();

    // 小端：byte[0] → bit 0..7；用于不要求保序的散列键
    REQUIRE(oly::le64_key(b.data()) == kLe);
    // 大端：byte[0] → bit 56..63；与字节串字典序同序
    REQUIRE(oly::be64_key(b.data()) == kBe);
    // 两种组装必然不同（样本可辨识），否则说明实现退化成同一份
    REQUIRE(oly::le64_key(b.data()) != oly::be64_key(b.data()));
}

TEST_CASE("64 位键：le64_key 与 be64_key 互为字节反转", "[core][key]") {
    const auto b = sample_bytes();
    const uint64_t le = oly::le64_key(b.data());
    uint64_t reversed = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        reversed = (reversed << 8) | ((le >> (8 * i)) & 0xffull);
    }
    REQUIRE(reversed == oly::be64_key(b.data()));
}

TEST_CASE("64 位键：UlidId::key 取 le64_key 约定", "[core][key]") {
    const auto b = sample_bytes();
    REQUIRE(oly::PrincipalId::from_bytes(b).key() == kLe);
    REQUIRE(oly::SessionId::from_bytes(b).key() == kLe);
    // nil 恒为 0（配额台账用 != 0 判断「是否启用」）
    REQUIRE(oly::PrincipalId{}.key() == 0);
    REQUIRE(oly::SessionId{}.key() == 0);
}

TEST_CASE("64 位键：ContentId::key 取 le64_key 约定", "[core][key]") {
    std::array<std::byte, 32> raw{};
    for (std::size_t i = 0; i < 8; ++i) raw[i] = std::byte{static_cast<unsigned char>(i + 1)};
    const auto id = oly::ContentId::from_bytes(raw);
    // 与 UlidId 前 8 字节相同时必须同键（同一套压缩约定）
    REQUIRE(id.key() == kLe);
    REQUIRE(id.key() == oly::SessionId::from_bytes(sample_bytes()).key());
    REQUIRE(oly::ContentId{}.key() == 0);
}

TEST_CASE("64 位键：身份散列键与配额/快照前缀键分离", "[core][key]") {
    const auto b = sample_bytes();
    const auto sid = oly::SessionId::from_bytes(b);
    const auto pid = oly::PrincipalId::from_bytes(b);

    // 配额/在场/快照派生状态沿用前 8 字节大端键（持久兼容）。
    REQUIRE(oly::domain::ulid_key(sid) == kBe);
    REQUIRE(oly::domain::ulid_key(pid) == kBe);

    // 身份主表、路由/轮式、ACL、API 缓存用完整 16 字节散列：
    // 同毫秒 ULID 的前缀相同，前缀键会让批量创建互撞。
    REQUIRE(oly::session::SessionRuntime::key(sid) == oly::domain::id_key(sid));
    REQUIRE(oly::session::SessionRuntime::key(sid) != oly::domain::ulid_key(sid));
    // 且与前缀散列键不同字节序（防止有人把两套约定误当同一套）
    REQUIRE(oly::domain::ulid_key(sid) != sid.key());
}

TEST_CASE("64 位键：be64_key 保字节序（定时器按 key 排序 == 按字节排序）", "[core][key]") {
    // 轮式定时器按 key 升序遍历；ULID 的时间前缀在高位字节。
    // 取字节串 A/B：A 仅在 byte[7] 大，B 仅在 byte[0] 大，且两侧都不为零。
    // BE 组装下 A > B（byte[7] 是低 bit？不——BE 下 byte[7] 落 bit0，故 A 反而小）；
    // 即字典序 A > B 而 BE 键序 A < B 会同时成立，故必须挑只在一侧有差的样本。
    oly::Ulid::Bytes a{};
    oly::Ulid::Bytes b{};
    a[7] = std::byte{0x02};   // 仅 byte[7]=2
    b[7] = std::byte{0x01};   // 仅 byte[7]=1
    // 字典序 a > b（首差在 byte[7]）；BE 键序同样 a > b（byte[7] 落 bit0，仍主导）
    REQUIRE(oly::be64_key(a.data()) > oly::be64_key(b.data()));
    REQUIRE(oly::le64_key(a.data()) > oly::le64_key(b.data()));

    // 真正的反证：把差异放在 byte[0]（字典序主导位）。
    // 字典序 a2 > b2；BE 键 a2 > b2（保序）；LE 键 a2 < b2（byte[0] 落 bit0，
    // a2 的增益在 bit0，b2 的增益在 bit56 —— 故 LE 反而 b2 大）。
    oly::Ulid::Bytes a2{};
    oly::Ulid::Bytes b2{};
    a2[0] = std::byte{0x01};   // 字典序更大
    b2[7] = std::byte{0x01};   // 字典序更小
    REQUIRE(oly::be64_key(a2.data()) > oly::be64_key(b2.data()));   // BE 保序
    REQUIRE(oly::le64_key(a2.data()) < oly::le64_key(b2.data()));   // LE 不保序
}

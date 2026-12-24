// OLY · api —— 外部身份映射与 OIDC 风格断言兑换（IdP 登录面）。
//
// 外部身份用 `(issuer, subject)` 定位，映射到本服务的唯一人类主体（User
// principal）。绑定表有界、持久、读侧无锁（RCU 快照），磁盘不保存 IdP 密钥或
// 断言明文。断言是 RFC 7519 紧凑 JWS（HS256），由部署显式配置受信任 issuer
// 的共享密钥、audience 与最大条数；校验严格（算法/签名/受众/时间/必填 claim/
// 一次性 jti），错误码稳定且不回显令牌或密钥内容。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::api {

inline constexpr std::size_t kMaxExternalIssuerChars = 256;
inline constexpr std::size_t kMaxExternalSubjectChars = 255;
inline constexpr std::size_t kMaxExternalJtiChars = 128;
inline constexpr std::size_t kMaxExternalIdentities = 65536;
inline constexpr std::size_t kMaxExternalIdentityFileBytes = 16u << 20;
inline constexpr std::size_t kMaxExternalIssuers = 32;
inline constexpr std::size_t kMaxExternalIssuerFileBytes = 1u << 20;
inline constexpr std::size_t kMinExternalSecretBytes = 32;
inline constexpr std::size_t kMaxExternalSecretBytes = 64;
inline constexpr std::size_t kMaxAssertionBytes = 8192;
inline constexpr std::uint64_t kExternalAssertionMaxTtlMs = 24ull * 3600 * 1000;
inline constexpr std::uint64_t kExternalAssertionFutureSkewMs = 60ull * 1000;
inline constexpr std::uint64_t kExternalAssertionNbfLeewayMs = 5000;

// issuer 是幂等定位字符串（常见为 HTTPS URL），subject 是 IdP 内不透明用户标识。
// 只接受可见 ASCII（0x21..0x7E），避免控制字符/空白进入日志、JSON 与 SQL 文本。
[[nodiscard]] bool valid_external_issuer(std::string_view value) noexcept;
[[nodiscard]] bool valid_external_subject(std::string_view value) noexcept;

struct ExternalIdentity {
    std::string issuer;
    std::string subject;
    PrincipalId principal;
    std::uint64_t bound_at_ms = 0;
};

// 受信任外部 issuer：一个 issuer 对应一个共享密钥与期望 audience。
// secret 只保存在装配内存中，从不写入映射快照或日志。
struct ExternalIssuer {
    std::string issuer;
    std::string audience;
    std::vector<std::byte> secret;
};

struct VerifiedExternalAssertion {
    std::string issuer;
    std::string subject;
    std::string jti;
    std::uint64_t expires_at_ms = 0;
};

// 绑定表：一个 `(issuer, subject)` 至多映射一个主体；一个主体可绑定多个外部身份
// （例如多个 IdP）。读侧原子快照无锁；写侧 COW + CAS 发布。
class ExternalIdentityDirectory {
public:
    struct BindOutcome {
        ExternalIdentity identity;
        bool created = false;
    };

    ExternalIdentityDirectory();
    ~ExternalIdentityDirectory();
    ExternalIdentityDirectory(const ExternalIdentityDirectory&) = delete;
    ExternalIdentityDirectory& operator=(const ExternalIdentityDirectory&) = delete;

    [[nodiscard]] std::optional<PrincipalId> resolve(std::string_view issuer,
                                                     std::string_view subject) const;
    [[nodiscard]] std::optional<ExternalIdentity> find(std::string_view issuer,
                                                       std::string_view subject) const;
    // 错误码：external_identity.issuer_invalid / subject_invalid / principal_invalid /
    // conflict / capacity。
    Result<BindOutcome> bind(std::string issuer, std::string subject, PrincipalId principal,
                             std::uint64_t now_ms);
    // 错误码：external_identity.issuer_invalid / subject_invalid / not_found。
    Result<ExternalIdentity> revoke(std::string_view issuer, std::string_view subject);
    // 可信装配/加载替换全表：校验并按 (issuer, subject) 排序去重；重复绑定同一主体
    // 视为损坏。错误码：external_identity.corrupt / capacity。
    Result<void> replace_entries(std::vector<ExternalIdentity> entries);
    [[nodiscard]] std::vector<ExternalIdentity> entries() const;
    [[nodiscard]] std::size_t size() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 外部身份快照（版本 1）：仅 issuer/subject/principal/bound_at_ms，按
// `(issuer, subject)` 升序确定性输出。加载严格校验；损坏/不可读/超限 fail closed。
Result<std::vector<ExternalIdentity>> load_external_identity_file(
    const std::filesystem::path& path);
Result<void> save_external_identity_file(const std::filesystem::path& path,
                                         std::vector<ExternalIdentity> entries);

// 受信任 issuer 配置文件（版本 1）：
//   {"version":1,"issuers":[{"issuer":"...","audience":"...","secret_hex":"..."}]}
// secret_hex 为 64..128 位十六进制（32..64 字节）。严格校验所有字段与重复 issuer，
// 错误码 external_issuer.* 且不回显密钥。
Result<std::vector<ExternalIssuer>> load_external_issuer_file(
    const std::filesystem::path& path);
Result<void> validate_external_issuers(std::span<const ExternalIssuer> issuers);

// 校验紧凑 JWS（HS256）。成功返回 issuer/subject/jti/expires_at_ms；失败错误码：
// external_assertion.malformed / issuer_unknown / signature_invalid / expired /
// not_yet_valid / audience_mismatch / claims_invalid（不泄露细节值）。
Result<VerifiedExternalAssertion> verify_external_assertion(
    std::string_view assertion, std::span<const ExternalIssuer> issuers,
    std::uint64_t now_ms);

// 一次性 jti 台账：已消费的 `(issuer, jti)` 保留至断言过期；容量满时先清理过期项，
// 仍满则拒绝新断言（external_assertion.replay_capacity），不驱逐未过期记录。
class ExternalReplayCache {
public:
    explicit ExternalReplayCache(std::size_t capacity = 65536);
    ~ExternalReplayCache();
    ExternalReplayCache(const ExternalReplayCache&) = delete;
    ExternalReplayCache& operator=(const ExternalReplayCache&) = delete;

    // 错误码：external_assertion.replay / replay_capacity。
    Result<void> consume(std::string_view issuer, std::string_view jti,
                         std::uint64_t expires_at_ms, std::uint64_t now_ms);
    void clear();
    [[nodiscard]] std::size_t size() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}   // namespace oly::api

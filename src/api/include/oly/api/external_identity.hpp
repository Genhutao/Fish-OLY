// OLY · api —— 外部身份映射与 OIDC 风格断言兑换（IdP 登录面）。
//
// 外部身份用 `(issuer, subject)` 定位，映射到本服务的唯一人类主体（User
// principal）。绑定表有界、持久、读侧无锁（RCU 快照），磁盘不保存 IdP 密钥或
// 断言明文。断言是 RFC 7519 紧凑 JWS：支持共享密钥 HS256，以及基于 JWKS 公钥
// 的 RS256/ES256（非对称 issuer 绝不接受 HS256，防止算法混淆）。校验严格
// （算法/密钥/签名/受众/时间/必填 claim/一次性 jti），错误码稳定且不回显令牌
// 或密钥内容。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <atomic>
#include <chrono>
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
inline constexpr std::size_t kMaxExternalKidChars = 128;
inline constexpr std::size_t kMaxExternalIdentities = 65536;
// Bounded admin listing (`GET /v1/auth/external/identities`): keyset by (issuer, subject).
inline constexpr std::uint32_t default_external_identity_list_limit = 64;
inline constexpr std::uint32_t max_external_identity_list_limit = 256;
inline constexpr std::size_t kMaxExternalIdentityFileBytes = 16u << 20;
inline constexpr std::size_t kMaxExternalIssuers = 32;
inline constexpr std::size_t kMaxExternalIssuerFileBytes = 1u << 20;
inline constexpr std::size_t kMinExternalSecretBytes = 32;
inline constexpr std::size_t kMaxExternalSecretBytes = 64;
inline constexpr std::size_t kMaxExternalJwksKeys = 64;
inline constexpr std::size_t kMaxExternalJwksBytes = 256u << 10;
inline constexpr std::size_t kMaxExternalJwksFileBytes = 1u << 20;
inline constexpr std::uint32_t kMinExternalRsaBits = 2048;
inline constexpr std::uint32_t kMaxExternalRsaBits = 4096;
inline constexpr std::size_t kMaxAssertionBytes = 8192;
inline constexpr std::size_t kMaxOidcIdTokenBytes = 16384;
inline constexpr std::size_t kMinOidcClientSecretBytes = 16;
inline constexpr std::size_t kMaxOidcClientSecretBytes = 128;
inline constexpr std::size_t kMaxOidcClientIdChars = 256;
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

// 解析后的不可变公钥集合（RS256/ES256），定义在实现文件，头文件只前向声明。
struct ExternalJwks;

// OIDC 授权码流程的客户端认证方式（OAuth 2.0 token endpoint 认证）。
enum class OidcClientAuthMethod : std::uint8_t {
    client_secret_basic,  // Authorization: Basic base64(form(id):form(secret))
    client_secret_post,   // 表单字段 client_id / client_secret
    none,                 // 公开客户端（仅 PKCE S256，无 client secret）
};
// 枚举对应的规范名称；非法枚举值返回 nullptr。
[[nodiscard]] const char* oidc_client_auth_method_name(OidcClientAuthMethod method) noexcept;

// 受信任 issuer 的登录客户端配置（配置文件版本 4 的 oidc_client）。
struct ExternalOidcClient {
    std::string client_id;
    std::vector<std::byte> client_secret;  // auth_method == none 时必须为空
    OidcClientAuthMethod auth_method{OidcClientAuthMethod::client_secret_basic};
    std::string redirect_uri;
};

// 受信任外部 issuer：一个 issuer 对应期望 audience，以及恰好一种验签材料——
// HS256 共享密钥（secret，32..64 字节）或非对称公钥集（jwks，RS256/ES256）。
// 验签材料只保存在装配内存中，从不写入映射快照或日志。jwks_file 记录公钥集
// 来源（若来自文件），供热重载监视；为空表示内联配置或共享密钥。
// 版本 3 配置可改用远程 OIDC discovery（oidc_discovery_url）：加载时仅记录来源，
// 由 ExternalIssuerRing 解析为公钥集后填入 jwks；运行期快照中的条目始终具备
// secret 或 jwks 之一。版本 4 可在 discovery 条目上附带 oidc_client（OAuth 授权码
// 登录客户端）：运行期由 discovery 填充 authorization_endpoint/token_endpoint；
// 配置文件从不直接携带端点（端点只来自受信任的 discovery 文档）。
struct ExternalIssuer {
    std::string issuer;
    std::string audience;
    std::vector<std::byte> secret;
    std::shared_ptr<const ExternalJwks> jwks;
    std::filesystem::path jwks_file;
    std::string oidc_discovery_url;
    std::optional<ExternalOidcClient> oidc_client;
    std::string authorization_endpoint;  // 运行期：discovery 的 authorization_endpoint
    std::string token_endpoint;          // 运行期：discovery 的 token_endpoint
};

struct VerifiedOidcIdToken {
    std::string issuer;
    std::string subject;
};

// 校验 OIDC ID Token（授权码换 token 的返回）：只接受该 issuer JWKS 公钥的
// RS256/ES256（共享密钥 issuer 或 HS256/none 一律拒绝），并校验 iss/sub/aud(+azp)/
// iat/exp/nbf 与必需的一次性 nonce。错误码：external_oidc.client_unconfigured /
// jwks_unavailable / id_token_malformed / algorithm_unsupported / key_unknown /
// signature_invalid / issuer_mismatch / audience_mismatch / claims_invalid /
// nonce_mismatch / expired / not_yet_valid（不回显令牌或密钥）。
Result<VerifiedOidcIdToken> verify_oidc_id_token(std::string_view id_token,
                                                  const ExternalIssuer& issuer,
                                                  std::string_view expected_nonce,
                                                  std::uint64_t now_ms);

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

// 受信任 issuer 配置文件（版本 1/2/3）。版本 1 只接受 HS256：
//   {"version":1,"issuers":[{"issuer":"...","audience":"...","secret_hex":"..."}]}
// 版本 2 的每个 issuer 可为共享密钥、内联 JWKS 或 JWKS 文件（相对配置文件目录）：
//   {"version":2,"issuers":[
//     {"issuer":"...","audience":"...","secret_hex":"<64..128 hex>"},
//     {"issuer":"...","audience":"...","jwks":{"keys":[...]}},
//     {"issuer":"...","audience":"...","jwks_file":"idp.jwks.json"}]}
// 版本 3 在版本 2 之外允许远程 OIDC discovery（抓取 discovery 文档与 jwks_uri）：
//   {"version":3,"issuers":[
//     {"issuer":"https://idp.example.test","audience":"oly-engine",
//      "oidc_discovery_url":"https://idp.example.test/.well-known/openid-configuration"}]}
// 版本 4 在版本 3 之外允许在 discovery 条目上附加授权码登录客户端：
//   {"version":4,"issuers":[
//     {"issuer":"https://idp.example.test","audience":"oly-engine",
//      "oidc_discovery_url":"https://idp.example.test/.well-known/openid-configuration",
//      "oidc_client":{"client_id":"oly-web","auth_method":"client_secret_basic",
//                     "client_secret_hex":"<32..256 hex>",
//                     "redirect_uri":"https://app.example.test/auth/callback"}}]}
// auth_method 为 client_secret_basic / client_secret_post / none；none 必须省略
// client_secret_hex，其余两种必须提供（16..128 字节）。oidc_client 只在 discovery
// 条目上允许；端点不在配置文件中声明，只由运行期 discovery 文档解析填充。
// secret_hex 为 64..128 位十六进制（32..64 字节）。严格校验所有字段、重复 issuer
// 与验签材料四选一（版本 3/4 的 discovery 条目在加载时不做网络 IO；由 Ring 解析），
// 错误码 external_issuer.* / external_jwks.* 且不回显密钥。
Result<std::vector<ExternalIssuer>> load_external_issuer_file(
    const std::filesystem::path& path);
Result<void> validate_external_issuers(std::span<const ExternalIssuer> issuers);

// 解析 JWKS 文档（RFC 7517 子集）：只接受 RSA 2048..4096 位（RS256）与 P-256
// （ES256）验签公钥；`use` 明确为非 sig 或 `key_ops` 不含 verify 的密钥被跳过。
// 至少需要一个可用密钥。错误码 external_jwks.*（corrupt / key_invalid /
// unsupported_key / empty / duplicate_kid）。
Result<std::shared_ptr<const ExternalJwks>> parse_external_jwks(std::string_view json_text);

// 校验紧凑 JWS（HS256/RS256/ES256）。非对称 issuer 只接受 RS256/ES256，共享
// 密钥 issuer 只接受 HS256，算法与 issuer 能力不匹配返回 algorithm_mismatch。
// 成功返回 issuer/subject/jti/expires_at_ms；失败错误码：
// external_assertion.malformed / issuer_unknown / algorithm_mismatch /
// key_unknown / signature_invalid / expired / not_yet_valid / audience_mismatch /
// claims_invalid（不泄露细节值）。
Result<VerifiedExternalAssertion> verify_external_assertion(
    std::string_view assertion, std::span<const ExternalIssuer> issuers,
    std::uint64_t now_ms);

// 远程 OIDC discovery 刷新参数。启动时同步解析一次（失败即 open 失败，不降级）；
// 之后由固定单后台线程按 refresh_interval 周期刷新，失败后按 retry_interval 重试
// 并保留上一份可用公钥集；损坏/不可达不阻断在途请求。
struct ExternalIssuerRingOptions {
    std::chrono::milliseconds min_reload_interval{1000};
    std::chrono::milliseconds oidc_refresh_interval{std::chrono::minutes{5}};
    std::chrono::milliseconds oidc_retry_interval{std::chrono::seconds{5}};
    std::chrono::milliseconds oidc_http_timeout{std::chrono::seconds{3}};
    // 出站 HTTPS 信任的 PEM CA 文件；空使用系统默认信任库。
    std::filesystem::path oidc_ca_file;
};

// 受信任 issuer 文件的热重载视图：启动时完整解析校验（远程 OIDC 条目同步抓取
// discovery/JWKS），之后按最小间隔检查配置文件及其引用的 jwks_file 是否变化；
// 变化后原子替换不可变快照。新文件损坏或不可读时保留上一份可用快照并累计
// reload_failures，不阻断在途请求。OIDC 条目由固定单后台线程周期刷新（仅当配置
// 含 OIDC issuer 时启动），刷新成功替换快照并累计 reload_generation 与
// oidc_refresh_successes；失败保留上一份公钥集并累计 oidc_refresh_failures。
class ExternalIssuerRing {
public:
    static Result<std::shared_ptr<ExternalIssuerRing>> open(
        const std::filesystem::path& path,
        std::chrono::milliseconds min_reload_interval = std::chrono::milliseconds{1000});
    static Result<std::shared_ptr<ExternalIssuerRing>> open(
        const std::filesystem::path& path, ExternalIssuerRingOptions options);
    ~ExternalIssuerRing();
    ExternalIssuerRing(const ExternalIssuerRing&) = delete;
    ExternalIssuerRing& operator=(const ExternalIssuerRing&) = delete;

    [[nodiscard]] std::shared_ptr<const std::vector<ExternalIssuer>> current() const;
    // 忽略间隔立即重新读取并校验（含远程 OIDC 刷新）；失败保留旧快照。
    Result<void> reload();
    // 提示验签失败可能来自密钥轮换：尽快刷新远程 OIDC 公钥集（受 retry_interval
    // 节流；无 OIDC issuer 时无操作）。不阻塞调用线程。
    void request_refresh() noexcept;
    // 返回当前生效的抓取/刷新配置副本（供授权码换 token 复用同一 CA 信任与总超时）。
    [[nodiscard]] ExternalIssuerRingOptions options() const;
    [[nodiscard]] std::uint64_t reload_generation() const noexcept;
    [[nodiscard]] std::uint64_t reload_failures() const noexcept;
    [[nodiscard]] std::uint64_t oidc_refresh_successes() const noexcept;
    [[nodiscard]] std::uint64_t oidc_refresh_failures() const noexcept;
    [[nodiscard]] std::size_t issuer_count() const;

private:
    struct Impl;
    explicit ExternalIssuerRing(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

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

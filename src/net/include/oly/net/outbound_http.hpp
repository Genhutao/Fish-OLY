// OLY · net —— 有界出站 HTTP(S) 客户端（OIDC discovery / JWKS 抓取与授权码换
// token 等可控外部往返）。
//
// 设计纪律：
//   · 同步阻塞接口，只允许在装配期或专用有界执行域调用；禁止在 reactor/IO 回调中调用。
//   · http:// 仅允许回环主机（localhost、127.0.0.0/8、::1）；其余必须是 https 且使用
//     OpenSSL 默认信任库或显式 CA 文件完成链与主机名校验，不提供跳过校验的开关。
//   · 每个跳有总超时（解析/连接/TLS/写/读统一计时）、头部与响应体字节上限、重定向
//     上限；重定向只允许同源或升级到 https，拒绝 https→http 降级。POST 不跟随重定向
//     （3xx 原样返回状态），且有请求体上限。
//   · 错误码稳定（net.http.*），消息不回显响应体、请求目标细节或任何凭据。
#pragma once

#include "oly/core/result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace oly::net {

inline constexpr std::size_t kMaxOutboundUrlChars = 2048;
inline constexpr std::size_t kMaxOutboundTargetChars = 1024;

struct OutboundUrl {
    std::string scheme;  // "http" | "https"
    std::string host;    // DNS name / IPv4 / IPv6 literal without brackets, lowercase
    std::uint16_t port{0};
    std::string target;  // origin-form path (+ query), always starts with '/'
    std::string host_header;
};

// 严格解析绝对 URL：拒绝 userinfo、控制字符、空白、非法端口与过长输入；
// 片段（#...）在解析前被丢弃，不参与请求。http:// 仅允许回环主机。
// 错误码：net.http.url_invalid / net.http.plaintext_forbidden。
Result<OutboundUrl> parse_outbound_url(std::string_view url);

struct OutboundHttpGetOptions {
    std::size_t max_response_bytes{256u << 10};
    std::size_t max_header_bytes{16u << 10};
    std::chrono::milliseconds timeout{5000};
    std::size_t max_redirects{2};
    std::filesystem::path ca_file;  // 空 = 系统默认信任库
};

struct OutboundHttpResponse {
    unsigned status{0};  // 最终跳的 HTTP 状态码（3xx 无 Location 或非 2xx 也原样返回）
    std::string body;
    std::string final_url;
    bool redirected{false};
};

// 执行一次有界 GET；3xx 且带 Location 时按策略跟随。网络/策略错误返回 net.http.*；
// 拿到 HTTP 响应后状态码由调用方判定（非 2xx 不是客户端错误）。
Result<OutboundHttpResponse> outbound_http_get(
    std::string_view url, const OutboundHttpGetOptions& options = {});

struct OutboundHttpPostOptions {
    std::size_t max_response_bytes{256u << 10};
    std::size_t max_header_bytes{16u << 10};
    std::size_t max_request_bytes{16u << 10};
    std::chrono::milliseconds timeout{5000};
    std::filesystem::path ca_file;  // 空 = 系统默认信任库
    std::string content_type{"application/x-www-form-urlencoded"};
    // 空 = 不发送 Authorization 头；否则必须为单行可见 ASCII（0x20..0x7E，≤4096 字节）。
    std::string authorization;
};

// 执行一次有界 POST（application/x-www-form-urlencoded 典型用法）：不跟随重定向，
// 3xx 原样返回 status 且 redirected=false；请求体超过 max_request_bytes 返回
// net.http.request_too_large；其他错误码与 GET 同义。
Result<OutboundHttpResponse> outbound_http_post(
    std::string_view url, std::string_view body,
    const OutboundHttpPostOptions& options = {});

}  // namespace oly::net

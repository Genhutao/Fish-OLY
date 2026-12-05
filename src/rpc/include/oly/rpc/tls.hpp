// OLY · rpc —— TLS 上下文（M2 多节点/公网前 TLS，用 OpenSSL 成熟实现）。
// 设计纪律：
//   · SSL_CTX 用 shared_ptr 持有，装配期创建一次、所有连接共享（只读 TLS 配置）；
//   · 服务端必须给 cert + key，客户端可选 CA（省略 = 信任系统默认，且必须显式
//     allow_insecure 才能关闭校验——"省略 CA 就静默不验证"是中间人漏洞）；
//   · 不引入任何新线程：handshake 跑在既有 io_context 的协程里。
#pragma once

#include "oly/core/result.hpp"

#include <boost/asio/ssl/context.hpp>

#include <filesystem>
#include <memory>
#include <string>

namespace oly::rpc {

struct TlsServerOptions {
    std::filesystem::path cert_file;
    std::filesystem::path key_file;
};

struct TlsClientOptions {
    std::filesystem::path ca_file;        // 空 = 系统默认 CA
    bool verify_peer = true;              // false 仅允许用于测试/私有 PKI
    std::string server_name;              // SNI + 主机名校验（空 = 不发送 SNI）
};

// 服务端上下文：cert/key 装配期加载，失败即 fail-fast（不静默降级为明文）。
Result<std::shared_ptr<boost::asio::ssl::context>> make_server_tls(TlsServerOptions opt);

// 客户端上下文：默认验证对端；ca_file 为空时用系统默认 CA（不关闭验证）。
Result<std::shared_ptr<boost::asio::ssl::context>> make_client_tls(TlsClientOptions opt);

}   // namespace oly::rpc

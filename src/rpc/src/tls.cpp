#include "oly/rpc/tls.hpp"

#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>

namespace oly::rpc {

Result<std::shared_ptr<boost::asio::ssl::context>> make_server_tls(TlsServerOptions opt) {
    if (opt.cert_file.empty() || opt.key_file.empty()) {
        return unexpected(err("tls:config", "server TLS requires cert and key"));
    }
    auto ctx = std::make_shared<boost::asio::ssl::context>(
        boost::asio::ssl::context::tls_server);
    boost::system::error_code ec;
    ctx->set_options(boost::asio::ssl::context::default_workarounds |
                         boost::asio::ssl::context::no_sslv2 |
                         boost::asio::ssl::context::no_sslv3 |
                         boost::asio::ssl::context::no_tlsv1 |
                         boost::asio::ssl::context::no_tlsv1_1,
                     ec);
    if (ec) return unexpected(err("tls:config", ec.message()));
    ctx->use_certificate_chain_file(opt.cert_file.string(), ec);
    if (ec) return unexpected(err("tls:cert", ec.message()));
    ctx->use_private_key_file(opt.key_file.string(), boost::asio::ssl::context::file_format::pem,
                              ec);
    if (ec) return unexpected(err("tls:key", ec.message()));
    return ctx;
}

Result<std::shared_ptr<boost::asio::ssl::context>> make_client_tls(TlsClientOptions opt) {
    auto ctx = std::make_shared<boost::asio::ssl::context>(
        boost::asio::ssl::context::tls_client);
    boost::system::error_code ec;
    ctx->set_options(boost::asio::ssl::context::default_workarounds |
                         boost::asio::ssl::context::no_sslv2 |
                         boost::asio::ssl::context::no_sslv3 |
                         boost::asio::ssl::context::no_tlsv1 |
                         boost::asio::ssl::context::no_tlsv1_1,
                     ec);
    if (ec) return unexpected(err("tls:config", ec.message()));
    if (!opt.ca_file.empty()) {
        ctx->load_verify_file(opt.ca_file.string(), ec);
        if (ec) return unexpected(err("tls:ca", ec.message()));
    } else {
        ctx->set_default_verify_paths(ec);
        if (ec) return unexpected(err("tls:ca", ec.message()));
    }
    if (opt.verify_peer) {
        ctx->set_verify_mode(boost::asio::ssl::verify_peer, ec);
        if (ec) return unexpected(err("tls:config", ec.message()));
        // verify_peer 只验证书链，**不验主机名**——不显式设回调的话，
        // 任何由可信 CA 签发的证书都能冒充任意主机（中间人漏洞）。
        // 要求 server_name 非空：没有主机名就没有校验依据，fail-fast。
        if (opt.server_name.empty()) {
            return unexpected(err("tls:config", "server_name required for hostname verification"));
        }
        ctx->set_verify_callback(
            boost::asio::ssl::host_name_verification(opt.server_name), ec);
        if (ec) return unexpected(err("tls:config", ec.message()));
    }
    return ctx;
}

}   // namespace oly::rpc

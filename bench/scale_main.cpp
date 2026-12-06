// oly_scale —— 分梯度规模压测（M3 生态 / docs/03 §22.2）。
//
// 梯度维度：会话数（10/100/1000）、分片数（1/2/4）、节点数（1/2）、并发客户端（1/4/16）。
// 负载：真实 Beast HTTP `POST /v1/sessions/{id}/messages`，唯一幂等键，固定客户端线程池
// （线程数 = --clients，装配期定容；引擎侧线程仍由 ServerConfig 预算表定容）。
// 指标：建场耗时、p50/p95/p99/max、吞吐、错误数、抽样消息落盘核对。
//
// 纪律：压测只读 results/，不碰被压测服务的内部状态；节点是同进程内的两个 Server 实例，
// 各自独立 store/snapshot/端口——验证水平扩展的装配与路由，不额外引入进程边界。
#include <oly/api/server.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/log/log.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
using tcp = net::ip::tcp;
using namespace oly;
namespace fs = std::filesystem;

namespace {

struct Options {
    std::size_t sessions = 1000;
    std::size_t shards = 4;
    std::size_t nodes = 1;
    std::size_t clients = 4;
    std::size_t requests = 4000;
    std::string out = "bench/results/scale.json";
};

std::size_t number_arg(const std::string& s, const std::size_t fallback) {
    if (s.rfind("--sessions=", 0) == 0) return std::stoull(s.substr(11));
    if (s.rfind("--shards=", 0) == 0) return std::stoull(s.substr(9));
    if (s.rfind("--nodes=", 0) == 0) return std::stoull(s.substr(8));
    if (s.rfind("--clients=", 0) == 0) return std::stoull(s.substr(10));
    if (s.rfind("--requests=", 0) == 0) return std::stoull(s.substr(11));
    return fallback;
}

Options parse_args(const int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a(argv[i]);
        if (a.rfind("--out=", 0) == 0) {
            o.out = a.substr(6);
        } else {
            o.sessions = number_arg(a, o.sessions);
            o.shards = number_arg(a, o.shards);
            o.nodes = number_arg(a, o.nodes);
            o.clients = number_arg(a, o.clients);
            o.requests = number_arg(a, o.requests);
        }
    }
    o.sessions = std::max<std::size_t>(1, o.sessions);
    o.shards = std::max<std::size_t>(1, o.shards);
    o.nodes = std::max<std::size_t>(1, o.nodes);
    o.clients = std::max<std::size_t>(1, o.clients);
    o.requests = std::max<std::size_t>(1, o.requests);
    return o;
}

struct Reply {
    unsigned status = 0;
    std::string body;
};

Reply http_call(const uint16_t port, const http::verb method, const std::string& target,
                const std::string& body = {},
                const std::vector<std::pair<std::string, std::string>>& hdrs = {}) {
    net::io_context ioc;
    tcp::socket sock{ioc};
    sock.connect({net::ip::make_address("127.0.0.1"), port});
    sock.set_option(tcp::no_delay(true));
    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "127.0.0.1");
    for (const auto& [k, v] : hdrs) req.set(k, v);
    if (!body.empty()) {
        req.set(http::field::content_type, "application/json");
        req.body() = body;
        req.prepare_payload();
    }
    http::write(sock, req);
    beast::flat_buffer buf;
    http::response<http::string_body> res;
    http::read(sock, buf, res);
    boost::system::error_code ec;
    sock.close(ec);
    return {static_cast<unsigned>(res.result_int()), std::move(res.body())};
}

struct Node {
    std::unique_ptr<api::Server> server;
    uint16_t port = 0;
    std::vector<domain::SessionId> sessions;
};

std::vector<Node> build_nodes(const Options& o, const domain::PrincipalId root, const fs::path& root_dir) {
    std::vector<Node> nodes;
    nodes.reserve(o.nodes);
    const auto persona = domain::PrincipalId::from_bytes(UlidFactory{}.next().bytes());
    for (std::size_t n = 0; n < o.nodes; ++n) {
        api::ServerConfig cfg;
        cfg.bind = "127.0.0.1";
        cfg.store_root = root_dir / ("node" + std::to_string(n)) / "seg";
        cfg.snapshot_root = root_dir / ("node" + std::to_string(n)) / "snap";
        cfg.session_loops = o.shards;
        cfg.api_io_threads = 4;
        cfg.tick_period_ms = 50;
        cfg.writer_capacity = std::max<std::size_t>(128, o.requests / 8);
        cfg.platform_owner = root;
        auto srv = api::Server::create(cfg);
        if (!srv) {
            std::fprintf(stderr, "server create failed: %s\n", srv.error().message.c_str());
            return {};
        }
        auto& s = **srv;
        domain::Principal owner;
        owner.id = owner.owner = root;
        if (!s.registry().add_principal(owner).has_value()) {
            std::fprintf(stderr, "add owner failed\n");
            return {};
        }
        domain::Principal actor;
        actor.id = persona;
        actor.owner = root;
        actor.kind = domain::PrincipalKind::Persona;
        if (!s.registry().add_principal(actor).has_value()) {
            std::fprintf(stderr, "add persona failed\n");
            return {};
        }
        // 身份表在 publish/start 后冻结：所有会话必须先建完再开监听。
        nodes.push_back(Node{std::move(*srv), 0, {}});
    }
    // 会话创建与节点装配分离：所有节点先建会话，避免建场耗时被首个节点单独承担。
    for (std::size_t i = 0; i < o.sessions; ++i) {
        auto& node = nodes[i % nodes.size()];
        auto& s = *node.server;
        const auto sid = domain::SessionId::from_bytes(UlidFactory{}.next().bytes());
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "压测庭院";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        const auto cr = s.registry().create_session(sess);
        if (!cr.has_value()) {
            std::fprintf(stderr, "create_session failed at %zu: %s: %s\n", i,
                         cr.error().code.c_str(), cr.error().message.c_str());
            return {};
        }
        if (!s.bootstrap_host().create_session(sid, 0).has_value()) {
            std::fprintf(stderr, "host create_session failed at %zu\n", i);
            return {};
        }
        s.allow(sid, root);
        node.sessions.push_back(sid);
    }
    for (auto& node : nodes) {
        node.server->identity_shard().publish_now();
        node.server->auth().register_token("tok-root", root);
        const auto started = node.server->start();
        if (!started) {
            std::fprintf(stderr, "server start failed: %s\n", started.error().message.c_str());
            return {};
        }
        node.port = *started;
    }
    return nodes;
}

void append_result(const std::string& out, const bj::object& run) {
    bj::array arr;
    std::ifstream in(out);
    if (in) {
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        if (!text.empty()) {
            const auto parsed = bj::parse(text);
            if (parsed.is_array()) arr = parsed.as_array();
        }
    }
    arr.push_back(run);
    std::ofstream file(out, std::ios::trunc);
    file << bj::serialize(arr) << "\n";
}

}   // namespace

int main(const int argc, char** argv) {
    // 压测只收结构化结果；引擎日志默认静音，避免 IO 把待测延迟污染。
    log::init(log::Level::Error, nullptr, 512, 0);
    const auto o = parse_args(argc, argv);
    const auto root = domain::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    const auto dir = fs::temp_directory_path() /
                     ("oly-scale-" + UlidFactory{}.next().str());
    fs::create_directories(dir);

    const auto t_setup0 = std::chrono::steady_clock::now();
    auto nodes = build_nodes(o, root, dir);
    if (nodes.empty()) {
        fs::remove_all(dir);
        return 1;
    }
    const double setup_ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t_setup0).count();

    std::vector<std::vector<double>> per_thread(o.clients);
    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> accepted{0};
    std::atomic<std::size_t> errors{0};
    const auto t_load0 = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(o.clients);
    for (std::size_t t = 0; t < o.clients; ++t) {
        workers.emplace_back([&, t] {
            per_thread[t].reserve(o.requests / o.clients + 2);
            for (;;) {
                const auto i = next.fetch_add(1);
                if (i >= o.requests) break;
                const auto& node = nodes[i % nodes.size()];
                const auto sid = node.sessions[(i / nodes.size()) % node.sessions.size()];
                const std::string body = R"({"text":"压测消息 )" + std::to_string(i) + R"("})";
                const auto a = std::chrono::steady_clock::now();
                const auto res = http_call(
                    node.port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                    body, {{"Authorization", "Bearer tok-root"},
                           {"Idempotency-Key", "scale-" + std::to_string(i)}});
                const auto b = std::chrono::steady_clock::now();
                per_thread[t].push_back(
                    std::chrono::duration<double, std::micro>(b - a).count());
                if (res.status == 202) {
                    ++accepted;
                } else {
                    ++errors;
                }
            }
        });
    }
    for (auto& w : workers) w.join();
    const double load_us = std::chrono::duration<double, std::micro>(
                               std::chrono::steady_clock::now() - t_load0).count();

    std::vector<double> us;
    us.reserve(o.requests);
    for (const auto& part : per_thread) us.insert(us.end(), part.begin(), part.end());
    std::sort(us.begin(), us.end());
    const auto pct = [&](const double p) {
        if (us.empty()) return 0.0;
        const auto idx = static_cast<std::size_t>(p * static_cast<double>(us.size() - 1) + 0.5);
        return us[std::min(idx, us.size() - 1)];
    };

    // 抽样核对：每节点前 8 个会话应能看到至少一条压测消息（落盘/投影链没断）。
    std::size_t verified = 0;
    std::size_t sampled = 0;
    for (const auto& node : nodes) {
        for (std::size_t k = 0; k < std::min<std::size_t>(8, node.sessions.size()); ++k) {
            ++sampled;
            for (int attempt = 0; attempt < 200; ++attempt) {
                const auto res = http_call(node.port, http::verb::get,
                                           "/v1/sessions/" + node.sessions[k].str() + "/messages",
                                           {}, {{"Authorization", "Bearer tok-root"}});
                if (res.status == 200) {
                    const auto j = bj::parse(res.body);
                    if (j.is_object() && j.as_object().find("messages") != j.as_object().end() &&
                        j.as_object().at("messages").as_array().size() > 0) {
                        ++verified;
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
    }

    bj::object run{{"sessions", o.sessions},
                   {"shards", o.shards},
                   {"nodes", o.nodes},
                   {"clients", o.clients},
                   {"requests", o.requests},
                   {"setup_ms", setup_ms},
                   {"load_ms", load_us / 1000.0},
                   {"p50_us", pct(0.5)},
                   {"p95_us", pct(0.95)},
                   {"p99_us", pct(0.99)},
                   {"max_us", us.empty() ? 0.0 : us.back()},
                   {"ops_per_s", load_us > 0.0 ? static_cast<double>(o.requests) * 1e6 / load_us : 0.0},
                   {"accepted_202", accepted.load()},
                   {"errors", errors.load()},
                   {"verified", verified},
                   {"sampled", sampled}};
    append_result(o.out, run);

    std::printf("sessions=%zu shards=%zu nodes=%zu clients=%zu requests=%zu "
                "setup_ms=%.1f p50_us=%.1f p95_us=%.1f p99_us=%.1f max_us=%.1f "
                "ops_per_s=%.1f accepted=%zu errors=%zu verified=%zu/%zu\n",
                o.sessions, o.shards, o.nodes, o.clients, o.requests, setup_ms,
                pct(0.5), pct(0.95), pct(0.99), us.empty() ? 0.0 : us.back(),
                run.at("ops_per_s").as_double(), accepted.load(), errors.load(),
                verified, sampled);

    for (auto& node : nodes) node.server->stop();
    nodes.clear();
    fs::remove_all(dir);
    return errors.load() == 0 && verified == sampled ? 0 : 2;
}

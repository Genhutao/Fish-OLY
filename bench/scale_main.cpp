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
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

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
    std::size_t idle_ms = 0;   // diagnostic: hold the built field before load
    std::size_t tick_ms = 1000;
    std::size_t max_resident = 1024;   // per shard; segment mode requires finite
    std::size_t max_rss_mb = 6144;     // hard job-object cap; never thrash the host
    std::size_t rate = 0;              // offered requests/sec; 0 = unthrottled
    std::size_t working_set = 0;       // 0 = touch every session; N = hot subset
    std::size_t retry_ms = 5;          // shared 503 session_activating retry interval
    bool snapshots = true;
    bool shared = false;               // shared journal + durable receipts
    bool grouped = false;              // per-shard grouped journals (P0-4 S3)
    bool log_warn = false;             // diagnostics: surface activation/eviction warnings
    bool restart = false;              // 建场后关停并用同一目录重建，量重启耗时
    std::string out = "bench/results/scale.json";
};

// 参数是"测试契约"，不是任意数字：每个维度都有上界。历史事故里
// shards 被当成会话数传成 1e6，Server 会为每个 loop 建一个 Shard/定时器，
// 几十秒内就能耗尽整机句柄。这里先拒绝，再交给库层硬上限兜底。
bool parse_size(const std::string& text, std::size_t& out) {
    if (text.empty()) return false;
    try {
        std::size_t used = 0;
        const auto v = std::stoull(text, &used);
        if (used != text.size()) return false;
        out = static_cast<std::size_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}

bool parse_args(const int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a(argv[i]);
        const auto eq = a.find('=');
        const std::string key = eq == std::string::npos ? a : a.substr(0, eq);
        const std::string val = eq == std::string::npos ? std::string{} : a.substr(eq + 1);
        auto number = [&](std::size_t& dst) {
            if (!parse_size(val, dst)) {
                std::fprintf(stderr, "scale invalid value: %s\n", a.c_str());
                return false;
            }
            return true;
        };
        if (key == "--sessions") {
            if (!number(o.sessions)) return false;
        } else if (key == "--shards") {
            if (!number(o.shards)) return false;
        } else if (key == "--nodes") {
            if (!number(o.nodes)) return false;
        } else if (key == "--clients") {
            if (!number(o.clients)) return false;
        } else if (key == "--requests") {
            if (!number(o.requests)) return false;
        } else if (key == "--idle-ms") {
            if (!number(o.idle_ms)) return false;
        } else if (key == "--tick-ms") {
            if (!number(o.tick_ms)) return false;
        } else if (key == "--max-resident") {
            if (!number(o.max_resident)) return false;
        } else if (key == "--max-rss-mb") {
            if (!number(o.max_rss_mb)) return false;
        } else if (key == "--rate") {
            if (!number(o.rate)) return false;
        } else if (key == "--working-set") {
            if (!number(o.working_set)) return false;
        } else if (key == "--retry-ms") {
            if (!number(o.retry_ms)) return false;
        } else if (key == "--out") {
            o.out = val;
        } else if (key == "--no-snapshot") {
            o.snapshots = false;
        } else if (key == "--shared") {
            o.shared = true;
        } else if (key == "--grouped") {
            o.grouped = true;
        } else if (key == "--log-warn") {
            o.log_warn = true;
        } else if (key == "--restart") {
            // 建场后关闭并用同一目录重新装配：量的是"重启要多久才可服务"，
            // 直接对应身份事件重放的成本（P2-1 的基线）。
            o.restart = true;
        } else {
            std::fprintf(stderr, "scale unknown arg: %s\n", a.c_str());
            return false;
        }
    }
    const auto in = [](const std::size_t v, const std::size_t lo, const std::size_t hi) {
        return v >= lo && v <= hi;
    };
    if (!in(o.sessions, 1, 1'000'000) || !in(o.shards, 1, 64) ||
        !in(o.nodes, 1, 16) || !in(o.clients, 1, 256) ||
        !in(o.requests, 1, 10'000'000) || !in(o.idle_ms, 0, 600'000) ||
        !in(o.tick_ms, 1, 60'000) || !in(o.max_resident, 1, 1'000'000) ||
        !in(o.max_rss_mb, 256, 65'536) || !in(o.rate, 0, 1'000'000) ||
        !in(o.working_set, 0, 1'000'000) || !in(o.retry_ms, 0, 1'000)) {
        std::fprintf(stderr,
                     "scale out of range: sessions<=1e6 shards<=64 nodes<=16 clients<=256 "
                     "requests<=1e7 tick<=60s max_resident in [1,1e6] "
                     "max_rss_mb in [256,65536] rate in [0,1e6] working_set in [0,1e6] "
                     "retry_ms in [0,1000]\n");
        return false;
    }
    return true;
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

// 压测负载的连接必须复用：每请求新建 socket 会在 10 万次请求下制造大量
// TIME_WAIT/端口压力，把“引擎吞吐”测成“连接建立与回收”。服务端 run_conn
// 本身按 HTTP/1.1 keep-alive 循环，这里保持一条每线程/每节点的长连接。
struct ClientConn {
    net::io_context ioc;
    tcp::socket sock{ioc};
    beast::flat_buffer buf;
    bool open = false;

    void connect(const uint16_t port) {
        sock.connect({net::ip::make_address("127.0.0.1"), port});
        sock.set_option(tcp::no_delay(true));
        open = true;
    }

    void close() noexcept {
        if (!open) return;
        boost::system::error_code ec;
        sock.close(ec);
        open = false;
    }

    Reply call(const http::verb method, const std::string& target, const std::string& body,
               const std::vector<std::pair<std::string, std::string>>& hdrs) {
        http::request<http::string_body> req{method, target, 11};
        req.set(http::field::host, "127.0.0.1");
        for (const auto& [k, v] : hdrs) req.set(k, v);
        if (!body.empty()) {
            req.set(http::field::content_type, "application/json");
            req.body() = body;
            req.prepare_payload();
        }
        http::write(sock, req);
        http::response<http::string_body> res;
        http::read(sock, buf, res);
        return {static_cast<unsigned>(res.result_int()), std::move(res.body())};
    }
};

struct Node {
    std::unique_ptr<api::Server> server;
    uint16_t port = 0;
    std::vector<domain::SessionId> sessions;
};

std::size_t process_handles() {
#ifdef _WIN32
    DWORD count = 0;
    return ::GetProcessHandleCount(::GetCurrentProcess(), &count) ? count : 0;
#else
    return 0;
#endif
}

void trace_stage(const char* stage) {
    std::fprintf(stderr, "scale stage=%s handles=%zu\n", stage, process_handles());
}

// 硬内存上限：进程一旦越过上限就被 Job 终止，而不是把整机拖进交换/提交耗尽。
// 这是压测工具的自保纪律——"测崩宿主"不是有效结果。
void cap_process_memory(const std::size_t mb) {
#ifdef _WIN32
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        std::fprintf(stderr, "scale job create failed: %lu\n", ::GetLastError());
        return;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    info.ProcessMemoryLimit = static_cast<SIZE_T>(mb) * 1024ull * 1024ull;
    if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        std::fprintf(stderr, "scale job limit failed: %lu\n", ::GetLastError());
        ::CloseHandle(job);
        return;
    }
    if (!::AssignProcessToJobObject(job, ::GetCurrentProcess())) {
        std::fprintf(stderr, "scale job assign failed (already in a job?): %lu\n",
                     ::GetLastError());
        ::CloseHandle(job);
        return;
    }
    std::fprintf(stderr, "scale job memory_limit_mb=%zu\n", mb);
    // 故意不关闭 job 句柄：最后一个句柄关闭会撤销限额，进程生命周期内必须保持。
#else
    (void)mb;
#endif
}

struct PeakStats {
    std::atomic<std::size_t> handles{0};
    std::atomic<std::size_t> ws_mb{0};
    std::atomic<bool> stop{false};
};

std::shared_ptr<PeakStats> start_peak_sampler() {
    auto stats = std::make_shared<PeakStats>();
    std::thread([stats] {
        while (!stats->stop.load(std::memory_order_relaxed)) {
            const auto h = process_handles();
            auto prev = stats->handles.load(std::memory_order_relaxed);
            while (h > prev &&
                   !stats->handles.compare_exchange_weak(prev, h, std::memory_order_relaxed)) {
            }
#ifdef _WIN32
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            using GetProcMem = BOOL(WINAPI*)(HANDLE, PROCESS_MEMORY_COUNTERS_EX*, DWORD);
            static const auto get_proc_mem = []() -> GetProcMem {
                return reinterpret_cast<GetProcMem>(
                    ::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"),
                                     "K32GetProcessMemoryInfo"));
            }();
            if (get_proc_mem != nullptr &&
                get_proc_mem(::GetCurrentProcess(), &pmc, sizeof(pmc))) {
                const auto mb = static_cast<std::size_t>(pmc.WorkingSetSize / (1024ull * 1024ull));
                auto prev_mb = stats->ws_mb.load(std::memory_order_relaxed);
                while (mb > prev_mb &&
                       !stats->ws_mb.compare_exchange_weak(prev_mb, mb,
                                                           std::memory_order_relaxed)) {
                }
            }
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }).detach();
    return stats;
}

// 节点配置是建场与重启共用的同一份：重启测量必须打在同一目录、同一预算上，
// 否则"重启耗时"里混进了配置差异。
api::ServerConfig make_node_cfg(const Options& o, const domain::PrincipalId root,
                                const fs::path& root_dir, const std::size_t n) {
    api::ServerConfig cfg;
    cfg.bind = "127.0.0.1";
    cfg.store_root = root_dir / ("node" + std::to_string(n)) / "seg";
    cfg.snapshot_root = root_dir / ("node" + std::to_string(n)) / "snap";
    cfg.session_loops = o.shards;
    cfg.api_io_threads = 4;
    cfg.tick_period_ms = static_cast<uint32_t>(o.tick_ms);
    cfg.snapshot_period_ms = o.snapshots ? 30000 : 0;
    cfg.max_resident_sessions = o.max_resident;
    if (o.shared) {
        // 共享日志 + 持久回执：写路径只有一个 journal 写者，读面按会话
        // 重绑；这与段模式的资源曲线是两套形态，必须单独测量。
        cfg.shared_session_journal = true;
        cfg.durable_message_receipts = true;
    } else if (o.grouped) {
        // 每分片一个 journal：写路径每分片单写者，消息走 legacy 非回执路径。
        cfg.grouped_session_segments = true;
    }
    // 写额度是内存/背压参数，不能随请求数线性放大。
    cfg.writer_capacity = std::min<std::size_t>(4096, std::max<std::size_t>(128, o.requests / 8));
    cfg.platform_owner = root;
    return cfg;
}

std::vector<Node> build_nodes(const Options& o, const domain::PrincipalId root, const fs::path& root_dir) {
    std::vector<Node> nodes;
    nodes.reserve(o.nodes);
    const auto persona = domain::PrincipalId::from_bytes(UlidFactory{}.next().bytes());
    for (std::size_t n = 0; n < o.nodes; ++n) {
        auto cfg = make_node_cfg(o, root, root_dir, n);
        auto srv = api::Server::create(cfg);
        if (!srv) {
            std::fprintf(stderr, "server create failed: %s\n", srv.error().message.c_str());
            return {};
        }
        trace_stage("server-create");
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
    // 身份表在 publish/start 后冻结：先建完全部注册项，再启动，最后把 runtime
    // 装配分摊到各分片 loop 并行执行。顺序 host.create_session 在 100k 建场时
    // 单线程跑满 5 分钟；并行装配把 I/O 摊到 4 个 loop。
    // 建场前按各节点实际会话数预留容量（注册表会话表 / ACL 外层表 / sid 列表）：
    // 只省掉逐条插入触发的多轮 rehash 与扩容，不预建条目、不改变语义。
    const std::size_t per_node = (o.sessions + o.nodes - 1) / o.nodes;
    for (auto& node : nodes) {
        node.server->registry().reserve_sessions(per_node);
        node.server->reserve_acl(per_node);
        node.sessions.reserve(per_node);
    }
    const auto build_t0 = std::chrono::steady_clock::now();
    // 一次播种：每会话新建 UlidFactory 会重复 random_device + seed_seq，
    // 100k 次约 0.9s，属于工具开销而不是被测引擎成本。
    UlidFactory session_ulids;
    for (std::size_t i = 0; i < o.sessions; ++i) {
        auto& node = nodes[i % nodes.size()];
        auto& s = *node.server;
        const auto sid = domain::SessionId::from_bytes(session_ulids.next().bytes());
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
        node.sessions.push_back(sid);
    }
    const auto create_done = std::chrono::steady_clock::now();
    // 批量 ACL 登记：一次锁、逐条 insert，结果与逐条 allow 完全相同。
    for (auto& node : nodes) node.server->allow_many(node.sessions, root);
    const auto build_done = std::chrono::steady_clock::now();
    std::fprintf(stderr, "scale stage=registry sessions=%zu ms=%.1f\n", o.sessions,
                 std::chrono::duration<double, std::milli>(build_done - build_t0).count());
    std::fprintf(stderr, "scale stage=registry-create ms=%.1f\n",
                 std::chrono::duration<double, std::milli>(create_done - build_t0).count());
    std::fprintf(stderr, "scale stage=registry-acl ms=%.1f\n",
                 std::chrono::duration<double, std::milli>(build_done - create_done).count());
    for (auto& node : nodes) {
        node.server->identity_shard().publish_now();
        node.server->auth().register_token("tok-root", root);
        if (o.shared || o.grouped) {
            // Journal 形态的会话装配必须在监听前完成：genesis 由单写者 journal
            // 追加，启动后再写会让身份事件与 genesis 交错。批量接口把每块
            // genesis 合成一次真实同步，再逐个恢复装配；超过常驻预算的会话
            // 在恢复时按 LRU 回收，加载阶段再按需激活。
            auto& host = node.server->bootstrap_host();
            const auto batch_t0 = std::chrono::steady_clock::now();
            const auto built = host.open_sessions_batch(
                node.sessions, 0, [](const std::size_t done, const std::size_t total) {
                    std::fprintf(stderr,
                                 "scale shared-bootstrap opened=%zu/%zu handles=%zu\n", done,
                                 total, process_handles());
                });
            if (!built) {
                std::fprintf(stderr, "shared bootstrap failed: %s: %s\n",
                             built.error().code.c_str(), built.error().message.c_str());
                return {};
            }
            std::fprintf(stderr, "scale stage=shared-bootstrap ms=%.1f\n",
                         std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - batch_t0).count());
        }
        trace_stage("before-start");
        const auto started = node.server->start();
        if (!started) {
            std::fprintf(stderr, "server start failed: %s\n", started.error().message.c_str());
            return {};
        }
        trace_stage("after-start");
        node.port = *started;
    }
    // 共享形态已在启动前装配完；段形态才需要把 runtime 装配分摊到各 loop。
    if (o.shared || o.grouped) return nodes;

    struct BuildProgress {
        std::atomic<std::size_t> created{0};
        std::atomic<std::size_t> errors{0};
    };
    auto progress = std::make_shared<BuildProgress>();
    for (auto& node : nodes) {
        auto& host = node.server->bootstrap_host();
        for (const auto sid : node.sessions) {
            const bool posted = host.schedule_create_session(
                sid, [progress](Result<void> r) {
                    if (!r) progress->errors.fetch_add(1, std::memory_order_relaxed);
                    progress->created.fetch_add(1, std::memory_order_relaxed);
                });
            if (!posted) {
                progress->errors.fetch_add(1, std::memory_order_relaxed);
                progress->created.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const auto create_t0 = std::chrono::steady_clock::now();
    std::size_t last_report = 0;
    while (progress->created.load(std::memory_order_relaxed) < o.sessions) {
        if (progress->errors.load(std::memory_order_relaxed) != 0) {
            std::fprintf(stderr, "scale build failed errors=%zu created=%zu/%zu\n",
                         progress->errors.load(std::memory_order_relaxed),
                         progress->created.load(std::memory_order_relaxed), o.sessions);
            return {};
        }
        const auto elapsed = std::chrono::steady_clock::now() - create_t0;
        if (elapsed > std::chrono::minutes(15)) {
            std::fprintf(stderr, "scale build timeout created=%zu/%zu\n",
                         progress->created.load(std::memory_order_relaxed), o.sessions);
            return {};
        }
        const auto created = progress->created.load(std::memory_order_relaxed);
        if (created - last_report >= 10000 || created == o.sessions) {
            const auto ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - build_t0)
                                .count();
            std::fprintf(stderr, "scale progress sessions=%zu/%zu handles=%zu elapsed_ms=%.0f\n",
                         created, o.sessions, process_handles(), ms);
            last_report = created;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (progress->errors.load(std::memory_order_relaxed) != 0) return {};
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
    Options o;
    if (!parse_args(argc, argv, o)) return 2;
    // 压测只收结构化结果；引擎日志默认静音，避免 IO 把待测延迟污染。
    log::init(o.log_warn ? log::Level::Warn : log::Level::Error, nullptr, 512, 0);
    cap_process_memory(o.max_rss_mb);
    auto peak = start_peak_sampler();
    std::fprintf(stderr,
                 "scale args sessions=%zu shards=%zu nodes=%zu clients=%zu requests=%zu "
                 "tick=%zu idle=%zu max_resident=%zu max_rss_mb=%zu rate=%zu shared=%d "
                 "grouped=%d working_set=%zu retry_ms=%zu\n",
                 o.sessions, o.shards, o.nodes, o.clients, o.requests, o.tick_ms, o.idle_ms,
                 o.max_resident, o.max_rss_mb, o.rate, o.shared ? 1 : 0, o.grouped ? 1 : 0,
                 o.working_set,
                 o.retry_ms);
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
    if (o.restart) {
        // 关闭全部节点（数据已落盘），再按同一配置重开并计时。两个阶段分开报：
        // create = 装配（打开段/建分片），start = 恢复（身份事件重放 + 会话发现），
        // 后者才是 P2-1 关心的成本。
        for (auto& n : nodes) n.server->stop();
        nodes.clear();
        auto cfg = make_node_cfg(o, root, dir, 0);
        const auto t_create0 = std::chrono::steady_clock::now();
        auto rebuilt = api::Server::create(cfg);
        const double create_ms = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - t_create0)
                                     .count();
        if (!rebuilt) {
            std::fprintf(stderr, "restart create failed: %s\n",
                         rebuilt.error().message.c_str());
            fs::remove_all(dir);
            return 1;
        }
        const auto t_start0 = std::chrono::steady_clock::now();
        const auto started = (*rebuilt)->start();
        const double start_ms = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - t_start0)
                                    .count();
        if (!started) {
            std::fprintf(stderr, "restart start failed: %s\n",
                         started.error().message.c_str());
            fs::remove_all(dir);
            return 1;
        }
        std::fprintf(stderr,
                     "restart sessions=%zu shards=%zu shared=%d grouped=%d "
                     "create_ms=%.1f start_ms=%.1f total_ms=%.1f\n",
                     o.sessions, o.shards, o.shared ? 1 : 0, o.grouped ? 1 : 0, create_ms,
                     start_ms, create_ms + start_ms);
        {
            // 先让重建的 Server 完整析构（关线程/段句柄），再删目录：
            // 反过来会让析构期间的 flush 落到已删除的路径上。
            auto rebuilt_owner = std::move(*rebuilt);
        }
        fs::remove_all(dir);
        return 0;
    }
    // 启动后采样一次共享运行态：常驻 runtime、激活积压、可激活会话与 journal
    // 字节。它验证“内存/句柄随常驻上限而非总会话数增长”是否真的成立。
    bj::object shared_status;
    if ((o.shared || o.grouped) && !nodes.empty()) {
        const auto st = http_call(nodes.front().port, http::verb::get,
                                  "/v1/shared-journal/status", {},
                                  {{"Authorization", "Bearer tok-root"}});
        if (st.status == 200) {
            const auto j = bj::parse(st.body);
            if (j.is_object()) shared_status = j.as_object();
        }
        std::fprintf(stderr, "scale shared-status status=%u %s\n", st.status,
                     bj::serialize(shared_status).c_str());
    }
    if (o.idle_ms != 0) {
        trace_stage("idle-before");
        std::fprintf(stderr, "scale idle sessions=%zu shards=%zu idle_ms=%zu\n",
                     o.sessions, o.shards, o.idle_ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(o.idle_ms));
        trace_stage("idle-after");
    }

    std::vector<std::vector<double>> per_thread(o.clients);
    std::vector<std::vector<double>> accepted_per_thread(o.clients);
    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> accepted{0};
    std::atomic<std::size_t> errors{0};
    std::atomic<std::size_t> status_429{0};
    std::atomic<std::size_t> status_503{0};
    std::atomic<std::size_t> status_other{0};
    std::atomic<std::size_t> conn_errors{0};
    const auto t_load0 = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(o.clients);
    for (std::size_t t = 0; t < o.clients; ++t) {
        workers.emplace_back([&, t] {
            per_thread[t].reserve(o.requests / o.clients + 2);
            accepted_per_thread[t].reserve(o.requests / o.clients + 2);
            std::unordered_map<uint16_t, std::unique_ptr<ClientConn>> conns;
            for (;;) {
                const auto i = next.fetch_add(1);
                if (i >= o.requests) break;
                // 限速：按全局请求序号排到时间轴。不限速时由 16 个客户端
                // 尽可能打满，测的是过载拒绝边界；限速时测可持续吞吐。
                if (o.rate != 0) {
                    const auto offset = std::chrono::microseconds(
                        static_cast<std::int64_t>((i * 1'000'000ull) / o.rate));
                    std::this_thread::sleep_until(t_load0 + offset);
                }
                const auto& node = nodes[i % nodes.size()];
                // 默认扫全场（每个会话一次冷启动）；--working-set=N 只反复命中
                // 前 N 个会话，用来把冷激活从稳态延迟里分离出来。
                const auto span = o.working_set == 0
                                      ? node.sessions.size()
                                      : std::min(o.working_set, node.sessions.size());
                const auto sid = node.sessions[(i / nodes.size()) % span];
                const std::string body = R"({"text":"压测消息 )" + std::to_string(i) + R"("})";
                const auto a = std::chrono::steady_clock::now();
                Reply res;
                // 共享形态：命中被回收会话时 API 返回 503 session_activating，
                // 客户端带同一幂等键短重试；重试延迟计入总延迟。
                for (int attempt = 0;; ++attempt) {
                    try {
                        auto& conn = conns[node.port];
                        if (!conn) {
                            conn = std::make_unique<ClientConn>();
                            conn->connect(node.port);
                        }
                        std::vector<std::pair<std::string, std::string>> hdrs{
                            {"Authorization", "Bearer tok-root"},
                            {"Idempotency-Key", "scale-" + std::to_string(i)}};
                        if (o.shared) hdrs.emplace_back("X-OLY-Durable-Receipt", "1");
                        res = conn->call(
                            http::verb::post, "/v1/sessions/" + sid.str() + "/messages", body,
                            hdrs);
                    } catch (...) {
                        // 服务端关闭/连接失效：下一条请求重连；本条计为错误。
                        if (auto it = conns.find(node.port); it != conns.end()) {
                            it->second->close();
                            it->second.reset();
                        }
                        break;
                    }
                    if (!(o.shared || o.grouped) || res.status != 503 || attempt >= 200) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(o.retry_ms));
                }
                const auto b = std::chrono::steady_clock::now();
                const auto lat_us = std::chrono::duration<double, std::micro>(b - a).count();
                per_thread[t].push_back(lat_us);
                if (res.status == 202) {
                    ++accepted;
                    accepted_per_thread[t].push_back(lat_us);
                } else {
                    ++errors;
                    if (res.status == 429) ++status_429;
                    else if (res.status == 503) ++status_503;
                    else if (res.status == 0) ++conn_errors;
                    else ++status_other;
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
    // 过载/背压场景下，全部响应的分位会被立即拒绝的 429/503 拉低；
    // 另报“已受理”分位，避免把拒绝延迟误当成服务延迟。
    std::vector<double> accepted_us;
    accepted_us.reserve(accepted.load());
    for (const auto& part : accepted_per_thread) {
        accepted_us.insert(accepted_us.end(), part.begin(), part.end());
    }
    std::sort(accepted_us.begin(), accepted_us.end());
    const auto pct_acc = [&](const double p) {
        if (accepted_us.empty()) return 0.0;
        const auto idx = static_cast<std::size_t>(
            p * static_cast<double>(accepted_us.size() - 1) + 0.5);
        return accepted_us[std::min(idx, accepted_us.size() - 1)];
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
                   {"status_429", status_429.load()},
                   {"status_503", status_503.load()},
                   {"status_other", status_other.load()},
                   {"conn_errors", conn_errors.load()},
                   {"rate", o.rate},
                   {"working_set", o.working_set},
                   {"retry_ms", o.retry_ms},
                   {"accepted_p50_us", pct_acc(0.5)},
                   {"accepted_p95_us", pct_acc(0.95)},
                   {"accepted_p99_us", pct_acc(0.99)},
                   {"accepted_max_us", accepted_us.empty() ? 0.0 : accepted_us.back()},
                   {"verified", verified},
                   {"sampled", sampled},
                   {"max_resident", o.max_resident},
                   {"shared", o.shared},
                   {"grouped", o.grouped},
                   {"peak_handles", peak->handles.load(std::memory_order_relaxed)},
                   {"peak_ws_mb", peak->ws_mb.load(std::memory_order_relaxed)}};
    if (!shared_status.empty()) run["shared_status"] = std::move(shared_status);
    append_result(o.out, run);

    std::printf("sessions=%zu shards=%zu nodes=%zu clients=%zu requests=%zu rate=%zu "
                "setup_ms=%.1f p50_us=%.1f p95_us=%.1f p99_us=%.1f max_us=%.1f "
                "acc_p50_us=%.1f acc_p95_us=%.1f acc_p99_us=%.1f acc_max_us=%.1f "
                "ops_per_s=%.1f accepted=%zu errors=%zu (429=%zu 503=%zu other=%zu conn=%zu) "
                "verified=%zu/%zu peak_handles=%zu peak_ws_mb=%zu\n",
                o.sessions, o.shards, o.nodes, o.clients, o.requests, o.rate, setup_ms,
                pct(0.5), pct(0.95), pct(0.99), us.empty() ? 0.0 : us.back(),
                pct_acc(0.5), pct_acc(0.95), pct_acc(0.99),
                accepted_us.empty() ? 0.0 : accepted_us.back(),
                run.at("ops_per_s").as_double(), accepted.load(), errors.load(),
                status_429.load(), status_503.load(), status_other.load(),
                conn_errors.load(), verified, sampled,
                static_cast<std::size_t>(run.at("peak_handles").as_uint64()),
                static_cast<std::size_t>(run.at("peak_ws_mb").as_uint64()));

    peak->stop.store(true, std::memory_order_relaxed);
    for (auto& node : nodes) node.server->stop();
    nodes.clear();
    fs::remove_all(dir);
    return errors.load() == 0 && verified == sampled ? 0 : 2;
}

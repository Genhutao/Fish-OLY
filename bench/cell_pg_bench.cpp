// oly-cell-bench — Release CellService -> PostgreSQL 同语义基准可执行文件。
//
// 度量内容（真实路径，非模拟）：
//  * 通过真实 CellService（bootstrap_authority=true，固定测试签名材料，随机 tenant/stream/cell）
//    在专用 PostgreSQL 测试库中创建流；
//  * 每次操作走真实事务/签名/Admission/Commit 路径：append_message（authority 读取 ->
//    admit -> commit -> 版本冲突有界重试）、同 command 幂等 replay、授权 reader 的
//    receipt lookup、以及 limit=32 的 history 分页读取。
//
// 明确不包含：HTTP/JSON 解析、网络 RTT（仅回环 libpq）、TLS、HA/副本/PITR、连接建立
// 时间之外的运维开销（连接/流创建计入 setup_ms，warmup 请求不计入延迟样本但计入 setup_ms）。
// 结果语义为 local_flush（PostgreSQL 本地提交证据）；不宣称副本或灾难恢复持久性。
//
// 安全与数据说明：
//  * 只接受显式设置的环境变量 OLY_CELL_BENCH_DSN，且仅允许 host=127.0.0.1 或 ::1、
//    显式端口、dbname 以 `_test` 结尾（或以 `oly_cell_bench_` 开头）的专用回环测试库；
//    拒绝 URI query/fragment、service 覆盖、非回环 host 与其它 dbname。
//  * 内部通过 libpq PQconninfoParse 做校验；绝不打印 DSN、密码、密钥或 libpq 错误文本，
//    所有失败只输出固定 JSON 错误码。
//  * 专用测试库会保留随机 tenant/stream 的测试数据；这不是生产安全工具，请勿指向共享/生产库。
//  * 固定签名 key 仅用于基准测试，不是任何生产密钥材料。
//
// 并发语义：
//  * CellService::append_message 对非空 command 不共享可变状态；PostgresCellStore 使用
//    受互斥保护的连接池（每次操作独占租约一个连接）。因此同一 CellService 可安全地被
//    多线程调用；--clients > 1 使用共享 CellService 的真实并发 append 工作负载，并输出
//    threading="shared_cell_service"。--clients == 1 输出 threading="single_thread"。
//  * 并发 append 共享同一流；版本冲突超过 max_append_attempts(默认 3) 的失败计入 errors。

#include "oly/cell_svc/cell_service.hpp"
#include "oly/core/ulid.hpp"

#include <libpq-fe.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace cell = oly::cell;
namespace cell_svc = oly::cell_svc;

using Clock = std::chrono::steady_clock;

constexpr std::size_t default_messages = 200;
constexpr std::size_t default_replays = 100;
constexpr std::size_t default_lookups = 100;
constexpr std::size_t default_history = 50;
constexpr std::size_t default_clients = 1;
constexpr std::size_t default_pool = 1;
constexpr std::size_t default_warmup = 10;
constexpr std::uint32_t history_page_limit = 32;
constexpr std::size_t max_history_bytes = 256 * 1024;

struct Config {
    std::size_t messages{default_messages};
    std::size_t replays{default_replays};
    std::size_t lookups{default_lookups};
    std::size_t history{default_history};
    std::size_t clients{default_clients};
    std::size_t pool{default_pool};
    std::size_t warmup{default_warmup};
    bool has_out{false};
    std::string out_path;
};

void emit_error(const char* code) {
    std::cout << "{\"status\":\"error\",\"code\":\"" << code << "\"}\n";
}

bool parse_unsigned(std::string_view text, std::uint64_t min_value, std::uint64_t max_value,
                    std::uint64_t& value) {
    if (text.empty()) return false;
    std::uint64_t parsed = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u) return false;
        parsed = parsed * 10u + digit;
    }
    if (parsed < min_value || parsed > max_value) return false;
    value = parsed;
    return true;
}

bool parse_args(int argc, char** argv, Config& config) {
    bool seen_messages = false;
    bool seen_replays = false;
    bool seen_lookups = false;
    bool seen_history = false;
    bool seen_clients = false;
    bool seen_pool = false;
    bool seen_warmup = false;

    auto next_value = [&](int& index, std::string_view& out) -> bool {
        if (index + 1 >= argc) return false;
        ++index;
        out = argv[index];
        return true;
    };
    auto parse_into = [&](int& index, std::uint64_t min_value, std::uint64_t max_value,
                          std::size_t& target) -> bool {
        std::string_view text;
        if (!next_value(index, text)) return false;
        std::uint64_t parsed = 0;
        if (!parse_unsigned(text, min_value, max_value, parsed)) return false;
        target = static_cast<std::size_t>(parsed);
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--messages") {
            if (seen_messages) return false;
            seen_messages = true;
            if (!parse_into(i, 1, 100000, config.messages)) return false;
        } else if (arg == "--replays") {
            if (seen_replays) return false;
            seen_replays = true;
            if (!parse_into(i, 0, 100000, config.replays)) return false;
        } else if (arg == "--lookups") {
            if (seen_lookups) return false;
            seen_lookups = true;
            if (!parse_into(i, 0, 100000, config.lookups)) return false;
        } else if (arg == "--history") {
            if (seen_history) return false;
            seen_history = true;
            if (!parse_into(i, 0, 100000, config.history)) return false;
        } else if (arg == "--clients") {
            if (seen_clients) return false;
            seen_clients = true;
            if (!parse_into(i, 1, 16, config.clients)) return false;
        } else if (arg == "--pool") {
            if (seen_pool) return false;
            seen_pool = true;
            if (!parse_into(i, 1, 16, config.pool)) return false;
        } else if (arg == "--warmup") {
            if (seen_warmup) return false;
            seen_warmup = true;
            if (!parse_into(i, 0, 10000, config.warmup)) return false;
        } else if (arg == "--out") {
            if (config.has_out) return false;
            std::string_view path;
            if (!next_value(i, path)) return false;
            if (path.empty()) return false;
            config.has_out = true;
            config.out_path.assign(path);
        } else {
            return false;
        }
    }
    return true;
}

bool all_digits(std::string_view text) {
    if (text.empty()) return false;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
    }
    return true;
}

bool valid_port_text(std::string_view text) {
    if (!all_digits(text) || text.size() > 5u) return false;
    std::uint32_t port = 0;
    for (const char ch : text) {
        port = port * 10u + static_cast<std::uint32_t>(ch - '0');
    }
    return port >= 1u && port <= 65535u;
}

struct KvScan {
    bool has_host{false};
    bool has_port{false};
    bool has_dbname{false};
    bool has_service{false};
    std::size_t host_count{0};
    std::size_t port_count{0};
    std::size_t dbname_count{0};
};

// Minimal keyword/value scanner: only used to prove that host/port/dbname were explicitly
// present in the DSN (so libpq defaults or environment cannot silently supply them).
bool scan_keyword_value(const std::string& dsn, KvScan& scan) {
    std::size_t i = 0;
    const auto is_space = [](unsigned char ch) {
        return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' ||
               ch == '\v';
    };
    while (i < dsn.size()) {
        while (i < dsn.size() && is_space(static_cast<unsigned char>(dsn[i]))) ++i;
        if (i >= dsn.size()) break;
        const std::size_t key_start = i;
        while (i < dsn.size() && dsn[i] != '=' &&
               !is_space(static_cast<unsigned char>(dsn[i]))) {
            ++i;
        }
        if (i == key_start) return false;
        const std::string key = dsn.substr(key_start, i - key_start);
        while (i < dsn.size() && is_space(static_cast<unsigned char>(dsn[i]))) ++i;
        if (i >= dsn.size() || dsn[i] != '=') return false;
        ++i;
        while (i < dsn.size() && is_space(static_cast<unsigned char>(dsn[i]))) ++i;
        if (i < dsn.size() && dsn[i] == '\'') {
            ++i;
            bool closed = false;
            while (i < dsn.size()) {
                const char ch = dsn[i++];
                if (ch == '\\') {
                    if (i >= dsn.size()) return false;
                    ++i;
                } else if (ch == '\'') {
                    closed = true;
                    break;
                }
            }
            if (!closed) return false;
        } else {
            while (i < dsn.size() && !is_space(static_cast<unsigned char>(dsn[i]))) {
                if (dsn[i] == '\\') {
                    ++i;
                    if (i >= dsn.size()) return false;
                }
                ++i;
            }
        }
        if (key == "host") {
            scan.has_host = true;
            ++scan.host_count;
        } else if (key == "port") {
            scan.has_port = true;
            ++scan.port_count;
        } else if (key == "dbname") {
            scan.has_dbname = true;
            ++scan.dbname_count;
        } else if (key == "service") {
            scan.has_service = true;
        }
    }
    return true;
}

bool is_uri_dsn(const std::string& dsn) {
    return dsn.rfind("postgresql://", 0) == 0 || dsn.rfind("postgres://", 0) == 0;
}

// Validates the raw URI shape for explicit port / no query or fragment. Parsed values are
// still validated below through libpq, so libpq's own decoding rules remain authoritative.
bool validate_uri_shape(const std::string& dsn) {
    if (dsn.find('?') != std::string::npos || dsn.find('#') != std::string::npos) return false;
    const std::size_t scheme = dsn.find("://");
    if (scheme == std::string::npos) return false;
    const std::size_t authority_start = scheme + 3;
    const std::size_t path = dsn.find('/', authority_start);
    if (path == std::string::npos || path + 1 >= dsn.size()) return false;
    const std::string_view authority(dsn.data() + authority_start, path - authority_start);
    const std::size_t at = authority.rfind('@');
    const std::string_view host_port = at == std::string_view::npos
                                           ? authority
                                           : authority.substr(at + 1);
    std::string_view port_text;
    if (!host_port.empty() && host_port.front() == '[') {
        const std::size_t close = host_port.find(']');
        if (close == std::string_view::npos || close + 1 >= host_port.size() ||
            host_port[close + 1] != ':') {
            return false;
        }
        port_text = host_port.substr(close + 2);
    } else {
        const std::size_t colon = host_port.rfind(':');
        if (colon == std::string_view::npos || colon + 1 >= host_port.size()) return false;
        if (host_port.substr(0, colon).find(':') != std::string_view::npos) return false;
        port_text = host_port.substr(colon + 1);
    }
    return valid_port_text(port_text);
}

const char* option_value(PQconninfoOption* options, const char* keyword) {
    if (!options) return nullptr;
    for (PQconninfoOption* option = options; option->keyword != nullptr; ++option) {
        if (std::strcmp(option->keyword, keyword) == 0) {
            if (option->val != nullptr && option->val[0] != '\0') return option->val;
            return nullptr;
        }
    }
    return nullptr;
}

// Explicit DSN gate: dedicated loopback test database only. Never reports the DSN or
// libpq diagnostics; returns false for every rejected input.
bool validate_dsn(const std::string& dsn) {
    if (dsn.empty()) return false;

    if (is_uri_dsn(dsn)) {
        if (!validate_uri_shape(dsn)) return false;
    } else {
        KvScan scan;
        if (!scan_keyword_value(dsn, scan)) return false;
        if (!scan.has_host || !scan.has_port || !scan.has_dbname) return false;
        if (scan.has_service) return false;
        if (scan.host_count != 1 || scan.port_count != 1 || scan.dbname_count != 1) return false;
    }

    char* parse_error = nullptr;
    PQconninfoOption* options = PQconninfoParse(dsn.c_str(), &parse_error);
    if (parse_error != nullptr) PQfreemem(parse_error);
    if (!options) return false;

    bool ok = false;
    const char* host = option_value(options, "host");
    const char* port = option_value(options, "port");
    const char* dbname = option_value(options, "dbname");
    const char* hostaddr = option_value(options, "hostaddr");
    const char* service = option_value(options, "service");

    if (host != nullptr && port != nullptr && dbname != nullptr) {
        const std::string_view host_view(host);
        const std::string_view db_view(dbname);
        const bool loopback = host_view == "127.0.0.1" || host_view == "::1";
        const bool test_db = db_view.ends_with("_test") ||
                             db_view.starts_with("oly_cell_bench_");
        const bool hostaddr_ok =
            hostaddr == nullptr || std::strcmp(hostaddr, host) == 0;
        const bool service_ok = service == nullptr;
        ok = loopback && test_db && valid_port_text(port) && hostaddr_ok && service_ok;
    }

    PQconninfoFree(options);
    return ok;
}

template <typename Id>
Id make_id(oly::UlidFactory& factory) {
    return Id::from_bytes(factory.next().bytes());
}

std::vector<std::byte> fixed_bytes(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char ch : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    return bytes;
}

std::int64_t elapsed_us(Clock::time_point start, Clock::time_point end) {
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
}

double elapsed_ms(Clock::time_point start, Clock::time_point end) {
    return static_cast<double>(elapsed_us(start, end)) / 1000.0;
}

std::int64_t percentile_us(const std::vector<std::int64_t>& sorted, std::uint32_t percent) {
    if (sorted.empty()) return 0;
    const std::uint64_t count = sorted.size();
    // Nearest-rank: ceil(percent/100 * n), then 1-based rank -> index rank-1.
    std::uint64_t rank = (count * percent + 99u) / 100u;
    if (rank == 0u) rank = 1u;
    if (rank > count) rank = count;
    return sorted[static_cast<std::size_t>(rank - 1)];
}

struct OpStats {
    std::size_t n{0};
    std::size_t errors{0};
    double ops_per_s{0.0};
    std::int64_t p50_us{0};
    std::int64_t p95_us{0};
    std::int64_t p99_us{0};
    std::int64_t max_us{0};
    std::vector<std::int64_t> latencies_us;
};

void finalize_stats(OpStats& stats, std::int64_t workload_elapsed_us) {
    const std::uint64_t successes =
        stats.n >= stats.errors ? static_cast<std::uint64_t>(stats.n - stats.errors) : 0u;
    stats.ops_per_s = workload_elapsed_us > 0
                          ? static_cast<double>(successes) * 1'000'000.0 /
                                static_cast<double>(workload_elapsed_us)
                          : 0.0;
    if (stats.latencies_us.empty()) {
        stats.p50_us = 0;
        stats.p95_us = 0;
        stats.p99_us = 0;
        stats.max_us = 0;
        return;
    }
    std::sort(stats.latencies_us.begin(), stats.latencies_us.end());
    stats.p50_us = percentile_us(stats.latencies_us, 50);
    stats.p95_us = percentile_us(stats.latencies_us, 95);
    stats.p99_us = percentile_us(stats.latencies_us, 99);
    stats.max_us = stats.latencies_us.back();
}

struct Baseline {
    std::mutex mutex;
    std::atomic<bool> ready{false};
    oly::CommandId command;
    cell::CommandIdentity identity;
};

void record_baseline(Baseline& baseline, const oly::CommandId& command,
                     const cell::CommandIdentity& identity) {
    if (baseline.ready.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(baseline.mutex);
    if (!baseline.ready.load(std::memory_order_relaxed)) {
        baseline.command = command;
        baseline.identity = identity;
        baseline.ready.store(true, std::memory_order_release);
    }
}

struct ThreadStats {
    std::vector<std::int64_t> latencies_us;
    std::size_t errors{0};
    bool fatal{false};
};

OpStats run_append_workload(cell_svc::CellService& service, const cell::StreamKey& stream,
                            const oly::PrincipalId& principal,
                            const std::vector<std::byte>& payload, const Config& config,
                            Baseline& baseline, bool& failed) {
    failed = false;
    std::atomic<std::size_t> next_index{0};
    std::vector<ThreadStats> results(config.clients);

    auto worker = [&](std::size_t worker_index) {
        ThreadStats local;
        local.latencies_us.reserve(config.messages / config.clients + 1);
        try {
            oly::UlidFactory ids;
            for (;;) {
                const std::size_t index = next_index.fetch_add(1, std::memory_order_relaxed);
                if (index >= config.messages) break;
                const oly::CommandId command = make_id<oly::CommandId>(ids);
                cell_svc::AppendMessageRequest request;
                request.stream = stream;
                request.sender = principal;
                request.command = command;
                request.required_permissions = cell_svc::message_write_permission;
                request.action = cell_svc::message_send_action;
                request.kind = cell_svc::default_message_kind;
                request.payload = payload;

                const Clock::time_point start = Clock::now();
                cell_svc::AppendOutcome outcome = service.append_message(request);
                const Clock::time_point end = Clock::now();
                local.latencies_us.push_back(elapsed_us(start, end));

                if (auto* result = std::get_if<cell_svc::AppendResult>(&outcome)) {
                    record_baseline(baseline, command, result->receipt.identity);
                } else {
                    ++local.errors;
                }
            }
        } catch (...) {
            local.fatal = true;
        }
        results[worker_index] = std::move(local);
    };

    const Clock::time_point workload_start = Clock::now();
    if (config.clients == 1u) {
        worker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(config.clients);
        try {
            for (std::size_t i = 0; i < config.clients; ++i) {
                threads.emplace_back(worker, i);
            }
        } catch (...) {
            for (auto& thread : threads) {
                if (thread.joinable()) thread.join();
            }
            failed = true;
            return {};
        }
        for (auto& thread : threads) thread.join();
    }
    const Clock::time_point workload_end = Clock::now();

    OpStats stats;
    stats.n = config.messages;
    for (const ThreadStats& local : results) {
        if (local.fatal) failed = true;
        stats.errors += local.errors;
        stats.latencies_us.insert(stats.latencies_us.end(), local.latencies_us.begin(),
                                  local.latencies_us.end());
    }
    if (failed) return {};
    finalize_stats(stats, elapsed_us(workload_start, workload_end));
    return stats;
}

OpStats run_replay_workload(cell_svc::CellService& service, const cell::StreamKey& stream,
                            const oly::PrincipalId& principal,
                            const std::vector<std::byte>& payload, const Config& config,
                            const Baseline& baseline) {
    OpStats stats;
    stats.n = config.replays;
    if (config.replays == 0u) return stats;
    if (!baseline.ready.load(std::memory_order_acquire)) {
        stats.errors = config.replays;
        return stats;
    }

    cell_svc::AppendMessageRequest request;
    request.stream = stream;
    request.sender = principal;
    request.command = baseline.command;
    request.required_permissions = cell_svc::message_write_permission;
    request.action = cell_svc::message_send_action;
    request.kind = cell_svc::default_message_kind;
    request.payload = payload;

    const Clock::time_point workload_start = Clock::now();
    for (std::size_t i = 0; i < config.replays; ++i) {
        const Clock::time_point start = Clock::now();
        cell_svc::AppendOutcome outcome = service.append_message(request);
        const Clock::time_point end = Clock::now();
        stats.latencies_us.push_back(elapsed_us(start, end));
        auto* result = std::get_if<cell_svc::AppendResult>(&outcome);
        if (result == nullptr || !result->replayed) ++stats.errors;
    }
    const Clock::time_point workload_end = Clock::now();
    finalize_stats(stats, elapsed_us(workload_start, workload_end));
    return stats;
}

OpStats run_lookup_workload(cell_svc::CellService& service, const oly::PrincipalId& principal,
                            const Config& config, const Baseline& baseline) {
    OpStats stats;
    stats.n = config.lookups;
    if (config.lookups == 0u) return stats;
    if (!baseline.ready.load(std::memory_order_acquire)) {
        stats.errors = config.lookups;
        return stats;
    }

    const Clock::time_point workload_start = Clock::now();
    for (std::size_t i = 0; i < config.lookups; ++i) {
        const Clock::time_point start = Clock::now();
        auto outcome = service.get_receipt(baseline.identity, principal);
        const Clock::time_point end = Clock::now();
        stats.latencies_us.push_back(elapsed_us(start, end));
        const bool found = outcome && outcome->observation == cell::ReceiptObservation::found &&
                           outcome->receipt.has_value();
        if (!found) ++stats.errors;
    }
    const Clock::time_point workload_end = Clock::now();
    finalize_stats(stats, elapsed_us(workload_start, workload_end));
    return stats;
}

OpStats run_history_workload(cell_svc::CellService& service, const cell::StreamKey& stream,
                             const oly::PrincipalId& principal, const Config& config) {
    OpStats stats;
    stats.n = config.history;
    cell::Sequence after{0};

    const Clock::time_point workload_start = Clock::now();
    for (std::size_t i = 0; i < config.history; ++i) {
        cell::HistoryPageRequest request;
        request.stream = stream;
        request.reader = principal;
        request.after = after;
        request.max_events = history_page_limit;
        request.max_bytes = static_cast<std::uint32_t>(max_history_bytes);
        request.required = cell::Durability::local_flush;

        const Clock::time_point start = Clock::now();
        auto outcome = service.get_history(request);
        const Clock::time_point end = Clock::now();
        stats.latencies_us.push_back(elapsed_us(start, end));
        if (outcome) {
            after = outcome->more ? outcome->scanned_through : cell::Sequence{0};
        } else {
            ++stats.errors;
        }
    }
    const Clock::time_point workload_end = Clock::now();
    finalize_stats(stats, elapsed_us(workload_start, workload_end));
    return stats;
}

std::string build_json(const Config& config, const char* threading, const OpStats& append,
                       const OpStats& replay, const OpStats& lookup, const OpStats& history,
                       double setup_ms, double total_ms) {
    std::ostringstream out;
    out.imbue(std::locale::classic());

    auto write_stats = [&out](const char* name, const OpStats& stats) {
        out << ",\"" << name << "\":{\"n\":" << stats.n
            << ",\"errors\":" << stats.errors
            << ",\"ops_per_s\":" << std::fixed << std::setprecision(2) << stats.ops_per_s
            << ",\"p50_us\":" << stats.p50_us << ",\"p95_us\":" << stats.p95_us
            << ",\"p99_us\":" << stats.p99_us << ",\"max_us\":" << stats.max_us << "}";
    };

    out << "{\"status\":\"ok\""
        << ",\"semantics\":\"local_flush; cell_service; postgresql; no_http\""
        << ",\"messages\":" << config.messages
        << ",\"replays\":" << config.replays
        << ",\"lookups\":" << config.lookups
        << ",\"history_reads\":" << config.history
        << ",\"clients\":" << config.clients
        << ",\"pool_size\":" << config.pool
        << ",\"warmup\":" << config.warmup
        << ",\"threading\":\"" << threading << "\"";
    write_stats("append", append);
    write_stats("replay", replay);
    write_stats("lookup", lookup);
    write_stats("history", history);
    out << ",\"setup_ms\":" << std::fixed << std::setprecision(3) << setup_ms
        << ",\"total_ms\":" << total_ms << "}";
    return out.str();
}

bool write_output_file(const std::string& path, const std::string& json) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(json.data(), static_cast<std::streamsize>(json.size()));
    file.put('\n');
    if (!file) return false;
    file.close();
    return static_cast<bool>(file);
}

} // namespace

int main(int argc, char** argv) {
    Config config;
    if (!parse_args(argc, argv, config)) {
        emit_error("invalid_args");
        return 2;
    }

    const Clock::time_point total_start = Clock::now();

    const char* dsn_env = std::getenv("OLY_CELL_BENCH_DSN");
    if (dsn_env == nullptr || dsn_env[0] == '\0') {
        emit_error("missing_dsn");
        return 1;
    }
    const std::string dsn(dsn_env);
    if (!validate_dsn(dsn)) {
        emit_error("invalid_dsn");
        return 1;
    }

    try {
        const std::int64_t now_ms = static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        constexpr std::int64_t day_ms = 86'400'000;
        const std::vector<std::byte> payload = fixed_bytes("oly-cell-bench-payload-v1");
        const std::vector<std::byte> genesis_payload = fixed_bytes("oly-cell-bench-genesis-v1");
        const std::vector<std::byte> state_bytes = fixed_bytes("oly-cell-bench-state-v1");

        oly::UlidFactory ids;
        const cell::StreamKey stream{make_id<cell::TenantId>(ids),
                                     make_id<cell::StreamId>(ids)};
        const oly::PrincipalId principal = make_id<oly::PrincipalId>(ids);
        const cell::CellId owner_cell = make_id<cell::CellId>(ids);

        cell_svc::CellServiceOptions options;
        options.store.connection_string = dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.store.pool_size = static_cast<int>(config.pool);
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x4f});
        options.signing_key.issue_from = cell::UnixMillis{now_ms - day_ms};
        options.signing_key.issue_until = cell::UnixMillis{now_ms + day_ms};
        options.signing_key.max_window_ms = 2 * day_ms;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60'000;
        options.receipt_retention_ms = day_ms;
        options.bootstrap_authority = true;
        options.issuer_key_reference = "bench:fixed-test-key";

        auto opened = cell_svc::CellService::open(std::move(options));
        if (!opened) {
            emit_error("service_open_failed");
            return 1;
        }
        std::unique_ptr<cell_svc::CellService> service = std::move(*opened);

        cell_svc::CreateStreamRequest create;
        create.stream = stream;
        create.creator = principal;
        create.owner_cell = owner_cell;
        create.owner_epoch = cell::OwnerEpoch{1};
        create.command = make_id<oly::CommandId>(ids);
        create.current_state = state_bytes;
        create.genesis_payload = genesis_payload;
        auto genesis = service->create_stream(create);
        if (std::get_if<cell::StreamGenesis>(&genesis) == nullptr) {
            emit_error("stream_create_failed");
            return 1;
        }

        // Warmup: real appends, excluded from measured latency and workload timings.
        for (std::size_t i = 0; i < config.warmup; ++i) {
            cell_svc::AppendMessageRequest warmup;
            warmup.stream = stream;
            warmup.sender = principal;
            warmup.command = make_id<oly::CommandId>(ids);
            warmup.required_permissions = cell_svc::message_write_permission;
            warmup.action = cell_svc::message_send_action;
            warmup.kind = cell_svc::default_message_kind;
            warmup.payload = payload;
            (void)service->append_message(warmup);
        }

        const Clock::time_point setup_end = Clock::now();
        const double setup_ms = elapsed_ms(total_start, setup_end);

        Baseline baseline;
        bool append_failed = false;
        const OpStats append =
            run_append_workload(*service, stream, principal, payload, config, baseline,
                                append_failed);
        if (append_failed) {
            emit_error("append_failed");
            return 1;
        }
        const OpStats replay =
            run_replay_workload(*service, stream, principal, payload, config, baseline);
        const OpStats lookup = run_lookup_workload(*service, principal, config, baseline);
        const OpStats history = run_history_workload(*service, stream, principal, config);

        const Clock::time_point total_end = Clock::now();
        const double total_ms = elapsed_ms(total_start, total_end);
        const char* threading = config.clients > 1u ? "shared_cell_service" : "single_thread";
        const std::string json = build_json(config, threading, append, replay, lookup, history,
                                             setup_ms, total_ms);

        if (config.has_out && !write_output_file(config.out_path, json)) {
            emit_error("output_write_failed");
            return 1;
        }
        std::cout << json << '\n';
        return 0;
    } catch (...) {
        emit_error("internal_error");
        return 1;
    }
}

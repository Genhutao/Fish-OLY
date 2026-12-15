// Deadline faults require OLY_PG_DEADLINE_DSN for a disposable loopback database.
// Never proxy arbitrary OLY_PG_DSN values or assert in the worker. Missing fixture
// migrations may be applied only to the explicitly validated isolated database.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <oly/cell/commit_batch_codec.hpp>
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/hash.hpp>
#include <oly/core/ulid.hpp>
#include <catch2/catch_test_macros.hpp>
#include <libpq-fe.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view dedicated_dsn =
    "postgres://postgres@127.0.0.1:55432/oly_continuous_test";
constexpr int query_timeout_ms = 500;

struct DeadlineDatabase {
    std::string conninfo;
    std::uint16_t port{};
};

std::optional<DeadlineDatabase> deadline_database() {
    const char* dsn = std::getenv("OLY_PG_DEADLINE_DSN");
    if (!dsn || !*dsn) return std::nullopt;
    char* error = nullptr;
    std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)> options(PQconninfoParse(dsn, &error), &PQconninfoFree);
    if (error) PQfreemem(error); // Conninfo/errors may contain credentials; never print them.
    REQUIRE(options);
    const auto value = [&](std::string_view key) -> std::string_view {
        for (auto* option = options.get(); option->keyword; ++option) {
            if (key == option->keyword) return option->val ? option->val : "";
        }
        return {};
    };
    REQUIRE(value("service").empty()); // No service-file indirection to an unchecked endpoint.
    REQUIRE(value("dbname") == "oly_continuous_test");
    REQUIRE(value("user") == "postgres");
    const auto host = value("host");
    const auto hostaddr = value("hostaddr");
    REQUIRE((host.empty() || host == "127.0.0.1" || host == "localhost"));
    REQUIRE((hostaddr.empty() || hostaddr == "127.0.0.1"));
    REQUIRE((!host.empty() || !hostaddr.empty()));
    const auto port = value("port");
    REQUIRE_FALSE(port.empty());
    unsigned parsed_port{};
    const auto parsed = std::from_chars(port.data(), port.data() + port.size(), parsed_port);
    REQUIRE(parsed.ec == std::errc{});
    REQUIRE(parsed.ptr == port.data() + port.size());
    REQUIRE((parsed_port > 0 && parsed_port <= 65535));
    DeadlineDatabase database;
    database.port = static_cast<std::uint16_t>(parsed_port);
    // Re-serialize parsed values so both URI spellings and keyword conninfo work,
    // retaining credentials while safely appending proxy/transport overrides.
    for (auto* option = options.get(); option->keyword; ++option) {
        if (!option->val) continue;
        database.conninfo += std::string(option->keyword) + "='";
        for (const char* c = option->val; *c; ++c) {
            if (*c == '\\' || *c == '\'') database.conninfo.push_back('\\');
            database.conninfo.push_back(*c);
        }
        database.conninfo += "' ";
    }
    database.conninfo += "hostaddr='127.0.0.1' ";
    return database;
}

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket no_socket = INVALID_SOCKET;
using SocketLength = int;
struct Network {
    Network() {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) throw std::runtime_error("WSAStartup failed");
    }
    ~Network() { WSACleanup(); }
};
bool would_block() {
    const int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEINTR;
}
void close_socket(NativeSocket value) { closesocket(value); }
bool nonblocking(NativeSocket value) {
    u_long enabled = 1;
    return ioctlsocket(value, FIONBIO, &enabled) == 0;
}
#else
using NativeSocket = int;
constexpr NativeSocket no_socket = -1;
using SocketLength = socklen_t;
struct Network {};
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR; }
void close_socket(NativeSocket value) { close(value); }
bool nonblocking(NativeSocket value) {
    const int flags = fcntl(value, F_GETFL, 0);
    return flags >= 0 && fcntl(value, F_SETFL, flags | O_NONBLOCK) == 0;
}
#endif

struct Socket {
    NativeSocket value{no_socket};
    explicit Socket(NativeSocket socket = no_socket) : value(socket) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { if (value != no_socket) close_socket(value); }
};

sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
}

std::uint32_t length_at(std::string_view bytes, std::size_t offset) {
    std::uint32_t length = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        length = (length << 8) | static_cast<unsigned char>(bytes[offset + i]);
    }
    return length;
}

std::string query_packet(std::string_view sql) {
    std::string packet(5, '\0');
    packet[0] = 'Q';
    const auto length = static_cast<std::uint32_t>(sql.size() + 5);
    for (unsigned i = 0; i < 4; ++i) {
        packet[i + 1] = static_cast<char>((length >> (24 - i * 8)) & 0xff);
    }
    packet.append(sql);
    packet.push_back('\0');
    return packet;
}

enum class Fault { pass, handshake, query, params, trickle, commit, disconnect_commit, ready, rollback };

// One fixed worker owns all accepted/upstream sockets. Every operation is nonblocking;
// destructor signals stop then joins, including when a main-thread REQUIRE unwinds.
class DeadlineProxy {
public:
    explicit DeadlineProxy(const DeadlineDatabase& database, Fault fault = Fault::pass)
        : listener_(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)), armed_(fault),
          upstream_port_(database.port), conninfo_(database.conninfo) {
        if (listener_.value == no_socket || !nonblocking(listener_.value)) {
            throw std::runtime_error("deadline proxy socket failed");
        }
        auto address = loopback(0);
        if (bind(listener_.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
            listen(listener_.value, 4) != 0) throw std::runtime_error("deadline proxy listen failed");
        SocketLength size = sizeof(address);
        if (getsockname(listener_.value, reinterpret_cast<sockaddr*>(&address), &size) != 0) {
            throw std::runtime_error("deadline proxy address failed");
        }
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] {
            try { run(); } catch (...) { failed.store(true); }
        });
    }
    DeadlineProxy(const DeadlineProxy&) = delete;
    DeadlineProxy& operator=(const DeadlineProxy&) = delete;
    ~DeadlineProxy() {
        stop_.store(true);
        if (worker_.joinable()) worker_.join();
    }
    void arm(Fault fault, unsigned skip_commit_count = 0) {
        skip_commits_.store(skip_commit_count);
        armed_.store(fault);
    }
    PostgresStoreOptions options() const {
        PostgresStoreOptions options;
        options.connection_string = conninfo_ + " host='127.0.0.1' hostaddr='127.0.0.1' port='" +
            std::to_string(port_) + "' sslmode=disable gssencmode=disable";
        options.connect_timeout_seconds = 1;
        options.statement_timeout_ms = 0; // Prove the client budget, independently of PG timers.
        options.lock_timeout_ms = 0;
        options.client_query_timeout_ms = query_timeout_ms;
        return options;
    }
    std::atomic<bool> failed{};
    std::atomic<bool> hit{};
    std::atomic<bool> commit_complete{};
    std::atomic<unsigned> connections{};
    std::atomic<unsigned> commit_requests{};

private:
    static bool readable(NativeSocket socket) {
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(socket, &reads);
        timeval timeout{0, 10000};
        return select(static_cast<int>(socket + 1), &reads, nullptr, nullptr, &timeout) > 0;
    }
    bool connect_upstream(NativeSocket socket) {
        auto address = loopback(upstream_port_); // Only the validated dedicated loopback endpoint.
        if (::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) return true;
        if (!would_block()) return false;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!stop_.load() && std::chrono::steady_clock::now() < deadline) {
            fd_set writes;
            FD_ZERO(&writes);
            FD_SET(socket, &writes);
            timeval timeout{0, 10000};
            if (select(static_cast<int>(socket + 1), nullptr, &writes, nullptr, &timeout) > 0) {
                int error = 0;
                SocketLength size = sizeof(error);
                return getsockopt(socket, SOL_SOCKET, SO_ERROR,
                                  reinterpret_cast<char*>(&error), &size) == 0 && error == 0;
            }
        }
        return false;
    }
    static bool receive(NativeSocket socket, std::string& buffer) {
        std::array<char, 8192> bytes{};
        const int count = static_cast<int>(recv(socket, bytes.data(), static_cast<int>(bytes.size()), 0));
        if (count > 0) buffer.append(bytes.data(), static_cast<std::size_t>(count));
        return count > 0 || (count < 0 && would_block());
    }
    static bool transmit(NativeSocket socket, std::string& buffer, std::size_t limit = 8192) {
        if (buffer.empty()) return true;
#ifdef _WIN32
        constexpr int flags = 0;
#else
        constexpr int flags = MSG_NOSIGNAL;
#endif
        const auto size = static_cast<int>(std::min(buffer.size(), limit));
        const int count = static_cast<int>(send(socket, buffer.data(), size, flags));
        if (count > 0) buffer.erase(0, static_cast<std::size_t>(count));
        return count > 0 || (count < 0 && would_block());
    }
    bool client_packets(std::string& input, std::string& output, bool& startup, Fault& active) {
        for (;;) {
            const std::size_t header = startup ? 0 : 1;
            if (input.size() < header + 4) return true;
            const auto length = length_at(input, header);
            if (length < 4 || length > 8u * 1024u * 1024u) return false;
            const auto size = static_cast<std::size_t>(length) + header;
            if (input.size() < size) return true;
            std::string packet = input.substr(0, size);
            input.erase(0, size);
            if (startup) {
                startup = false;
                if (armed_.load() == Fault::handshake) {
                    active = armed_.exchange(Fault::pass);
                    hit.store(true);
                    continue; // Keep TCP open, never answer/forward the startup packet.
                }
            } else {
                const bool query = packet[0] == 'Q';
                const bool params = packet[0] == 'P';
                const bool commit = query && std::string_view(packet).substr(5) == std::string_view("COMMIT\0", 7);
                if (commit) commit_requests.fetch_add(1);
                const auto fault = armed_.load();
                const bool commit_fault = commit && (fault == Fault::commit || fault == Fault::disconnect_commit ||
                                                     fault == Fault::ready || fault == Fault::rollback);
                const bool skip_commit = commit_fault && skip_commits_.load() > 0;
                if (skip_commit) skip_commits_.fetch_sub(1); // Forward preliminary read COMMITs without consuming the fault.
                const bool match = (fault == Fault::query && (query || params)) ||
                    (fault == Fault::params && params) ||
                    (fault == Fault::trickle && query) || (commit_fault && !skip_commit);
                if (match) {
                    if (commit_fault) commit_complete.store(false); // Only the targeted COMMIT's reply proves completion.
                    active = armed_.exchange(Fault::pass);
                    hit.store(true);
                    if (active == Fault::rollback) packet = query_packet("ROLLBACK");
                }
            }
            output += packet;
        }
    }
    bool server_packets(std::string& input, std::string& output, Fault active) {
        while (input.size() >= 5) {
            const auto length = length_at(input, 1);
            if (length < 4 || length > 8u * 1024u * 1024u) return false;
            const auto size = static_cast<std::size_t>(length) + 1;
            if (input.size() < size) break;
            const std::string_view packet(input.data(), size);
            if (packet[0] == 'C' && packet.substr(5) == std::string_view("COMMIT\0", 7)) {
                commit_complete.store(true);
                if (active == Fault::disconnect_commit) return false;
            }
            const bool discard = active == Fault::query || active == Fault::params ||
                active == Fault::commit || active == Fault::handshake ||
                (active == Fault::ready && packet[0] == 'Z');
            if (!discard) output.append(packet);
            input.erase(0, size);
        }
        return true;
    }
    void serve(NativeSocket client, NativeSocket upstream) {
        std::string from_client, to_server, from_server, to_client;
        bool startup = true;
        Fault active = Fault::pass;
        auto next_byte = std::chrono::steady_clock::now();
        while (!stop_.load()) {
            fd_set reads;
            FD_ZERO(&reads);
            FD_SET(client, &reads);
            FD_SET(upstream, &reads);
            timeval timeout{0, 10000};
            const auto highest = std::max(client, upstream);
            const int selected = select(static_cast<int>(highest + 1), &reads, nullptr, nullptr, &timeout);
            if (selected < 0) { failed.store(true); return; }
            if (FD_ISSET(client, &reads) && !receive(client, from_client)) return;
            if (!client_packets(from_client, to_server, startup, active)) { failed.store(true); return; }
            if (FD_ISSET(upstream, &reads) && !receive(upstream, from_server)) return;
            if (!server_packets(from_server, to_client, active)) return;
            if (!transmit(upstream, to_server)) return;
            if (active == Fault::trickle) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= next_byte) {
                    if (!transmit(client, to_client, 1)) return;
                    next_byte = now + 60ms; // Continued progress must never renew the deadline.
                }
            } else if (!transmit(client, to_client)) return;
        }
    }
    void run() {
        while (!stop_.load()) {
            if (!readable(listener_.value)) continue;
            Socket client(accept(listener_.value, nullptr, nullptr));
            if (client.value == no_socket) continue;
            connections.fetch_add(1);
            Socket upstream(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
            if (upstream.value == no_socket || !nonblocking(client.value) ||
                !nonblocking(upstream.value) || !connect_upstream(upstream.value)) {
                if (!stop_.load()) failed.store(true);
                continue;
            }
            serve(client.value, upstream.value);
        }
    }
    Network network_;
    Socket listener_;
    std::atomic<Fault> armed_;
    std::atomic<unsigned> skip_commits_{};
    std::atomic<bool> stop_{};
    std::uint16_t port_{};
    std::uint16_t upstream_port_{};
    std::string conninfo_;
    std::thread worker_;
};

using ResultOwner = std::unique_ptr<PGresult, decltype(&PQclear)>;
using ConnectionOwner = std::unique_ptr<PGconn, decltype(&PQfinish)>;

ResultOwner sql(PGconn* conn, const std::string& statement) {
    ResultOwner result(PQexec(conn, statement.c_str()), &PQclear);
    REQUIRE(result);
    INFO(PQresultErrorMessage(result.get()));
    REQUIRE((PQresultStatus(result.get()) == PGRES_TUPLES_OK ||
             PQresultStatus(result.get()) == PGRES_COMMAND_OK));
    return result;
}

std::string hex_bytes(std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string value;
    for (const auto byte : bytes) {
        const auto b = std::to_integer<unsigned>(byte);
        value.push_back(digits[b >> 4]);
        value.push_back(digits[b & 15]);
    }
    return value;
}

template<class Id>
std::string hex_id(const Id& id) {
    return hex_bytes(id.bytes());
}

// Same opt-in migration sequence as the candidate PG fixture. No database/schema
// reset: check exact markers, apply only missing scripts on the validated deadline DSN.
void require_deadline_migration(PGconn* control, int version, const char* name) {
    const auto check = "SELECT candidate FROM oly_cell.schema_migrations WHERE version=" +
        std::to_string(version);
    auto marker = sql(control, check);
    if (PQntuples(marker.get()) == 0) {
        const char* source_root = std::getenv("OLY_SOURCE_ROOT");
        std::ifstream file(std::string(source_root && *source_root ? source_root : ".") +
                           "/schema/" + name + ".sql", std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        sql(control, script);
        marker = sql(control, check);
    }
    REQUIRE(PQntuples(marker.get()) == 1);
    REQUIRE(std::string_view(PQgetvalue(marker.get(), 0, 0)) == name);
}

void require_successor_schema(PGconn* control) {
    for (const auto& [version, name] : std::array<std::pair<int, const char*>, 7>{{
             {2, "0002_task_runner_dispatch_guard"}, {3, "0003_dispatch_authorization"},
             {6, "0006_task_result_journal"}, {7, "0007_task_install_candidates"},
             {8, "0008_task_candidate_prevention"}, {9, "0009_task_candidate_successor_proposals"},
             {10, "0010_task_candidate_successor_installation"}}}) {
        require_deadline_migration(control, version, name);
    }
    auto table = sql(control, "SELECT to_regclass('oly_cell.task_candidate_successor_proposals') IS NOT NULL,"
                             "to_regclass('oly_cell.task_candidate_successor_activations') IS NOT NULL");
    REQUIRE(std::string_view(PQgetvalue(table.get(), 0, 0)) == "t");
    REQUIRE(std::string_view(PQgetvalue(table.get(), 0, 1)) == "t");
}

struct AuthorityInput {
    explicit AuthorityInput(const DeadlineDatabase& database)
        : control(PQconnectdb((database.conninfo +
            " connect_timeout=2 sslmode=disable gssencmode=disable").c_str()), &PQfinish) {
        REQUIRE(control);
        REQUIRE(PQstatus(control.get()) == CONNECTION_OK);
        auto schema = sql(control.get(), "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 1");
        REQUIRE(PQntuples(schema.get()) == 1);
        REQUIRE(std::string_view(PQgetvalue(schema.get(), 0, 0)) == cell_schema_candidate);
        UlidFactory ids;
        tenant = TenantId::from_bytes(ids.next().bytes());
        owner = CellId::from_bytes(ids.next().bytes());
        stream = {tenant, StreamId::from_bytes(ids.next().bytes())};
        partition = partition_for(stream);
        auto row = sql(control.get(), "SELECT encode(cell_id, 'hex'), owner_epoch FROM oly_cell.partitions "
                       "WHERE partition_id = " + std::to_string(partition.value));
        if (PQntuples(row.get()) == 1) {
            // Reuse existing ownership instead of changing another fixture's partition.
            const std::string hex = PQgetvalue(row.get(), 0, 0);
            Ulid::Bytes bytes{};
            REQUIRE(hex.size() == bytes.size() * 2);
            for (std::size_t i = 0; i < bytes.size(); ++i) {
                const auto digit = [](char c) -> unsigned {
                    return static_cast<unsigned>(c <= '9' ? c - '0' : c - 'a' + 10);
                };
                bytes[i] = static_cast<std::byte>(digit(hex[i * 2]) * 16 + digit(hex[i * 2 + 1]));
            }
            owner = CellId::from_bytes(bytes);
            epoch = OwnerEpoch{std::stoll(PQgetvalue(row.get(), 0, 1))};
        }
        key.generation = Generation{1};
        key.issue_from = UnixMillis{1};
        key.issue_until = UnixMillis{2000000000000LL};
        key.max_window_ms = 60000;
    }
    Result<void> provision(PostgresCellStore& store) const {
        return store.ensure_authority(partition, owner, epoch, tenant, key, "deadline-test-key");
    }
    bool issuer_exists() const {
        auto result = sql(control.get(), "SELECT 1 FROM oly_cell.identity_issuers WHERE tenant_id = decode('" +
                          hex_id(tenant) + "', 'hex') AND generation = 1");
        return PQntuples(result.get()) == 1;
    }
    ConnectionOwner control;
    TenantId tenant;
    StreamKey stream;
    CellId owner;
    PartitionId partition;
    OwnerEpoch epoch{1};
    IdentitySigningKey key;
};

void require_bounded(std::chrono::steady_clock::time_point start) {
    const auto elapsed = std::chrono::steady_clock::now() - start;
    INFO("elapsed ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
    REQUIRE(elapsed < 2500ms);
}

} // namespace

TEST_CASE("PostgreSQL rejects a disabled client query deadline", "[cell_pg][deadline]") {
    PostgresStoreOptions options;
    options.connection_string = dedicated_dsn;
    options.client_query_timeout_ms = 0;
    auto zero = PostgresCellStore::open(options);
    REQUIRE_FALSE(zero);
    REQUIRE(zero.error().code == "cell.invalid_options");
    options.client_query_timeout_ms = -1;
    auto negative = PostgresCellStore::open(options);
    REQUIRE_FALSE(negative);
    REQUIRE(negative.error().code == "cell.invalid_options");
}

TEST_CASE("PostgreSQL handshake and initialization have client budgets", "[integration][cell_pg][deadline]") {
    const auto database = deadline_database();
    if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
    AuthorityInput input(*database);
    Fault fault = Fault::handshake;
    SECTION("TCP connects but startup is unanswered") { fault = Fault::handshake; }
    SECTION("initialization SQL response is swallowed") { fault = Fault::query; }
    DeadlineProxy proxy(*database, fault);
    const auto start = std::chrono::steady_clock::now();
    auto opened = PostgresCellStore::open(proxy.options());
    require_bounded(start);
    REQUIRE_FALSE(opened);
    REQUIRE(opened.error().code == (fault == Fault::handshake ? "cell.connect_failed" : "cell.timeout"));
    REQUIRE(proxy.hit.load());
    REQUIRE_FALSE(proxy.failed.load());
}

TEST_CASE("PostgreSQL query deadlines poison connections without blocking cleanup", "[integration][cell_pg][deadline]") {
    const auto database = deadline_database();
    if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
    AuthorityInput input(*database);
    DeadlineProxy proxy(*database);
    auto opened = PostgresCellStore::open(proxy.options());
    REQUIRE(opened);
    Fault fault = Fault::query;
    SECTION("simple query response is swallowed") { fault = Fault::query; }
    SECTION("parameter query response is swallowed") { fault = Fault::params; }
    SECTION("response bytes trickle but do not renew deadline") { fault = Fault::trickle; }
    proxy.arm(fault);
    const auto start = std::chrono::steady_clock::now();
    auto outcome = input.provision(**opened);
    require_bounded(start);
    REQUIRE_FALSE(outcome);
    REQUIRE(outcome.error().code == "cell.timeout");
    REQUIRE(proxy.hit.load());
    REQUIRE_FALSE(input.issuer_exists());
    REQUIRE(proxy.commit_requests.load() == 0);
    // Same store must reconnect, rather than ROLLBACK/reuse a partial protocol.
    REQUIRE(input.provision(**opened));
    REQUIRE(input.issuer_exists());
    REQUIRE(proxy.connections.load() == 2);
    REQUIRE_FALSE(proxy.failed.load());
}

TEST_CASE("PostgreSQL a lost COMMIT reply stays unknown even after real commit", "[integration][cell_pg][deadline]") {
    const auto database = deadline_database();
    if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
    AuthorityInput input(*database);
    DeadlineProxy proxy(*database);
    auto opened = PostgresCellStore::open(proxy.options());
    REQUIRE(opened);
    Fault fault = Fault::commit;
    SECTION("COMMIT response is swallowed on an open TCP connection") { fault = Fault::commit; }
    SECTION("connection closes after the server commits") { fault = Fault::disconnect_commit; }
    SECTION("CommandComplete arrives but ReadyForQuery is withheld") { fault = Fault::ready; }
    proxy.arm(fault);
    const auto start = std::chrono::steady_clock::now();
    auto outcome = input.provision(**opened);
    require_bounded(start);
    REQUIRE_FALSE(outcome);
    REQUIRE(outcome.error().code == "cell.commit_unknown");
    REQUIRE(proxy.hit.load());
    REQUIRE(proxy.commit_complete.load());
    REQUIRE(proxy.commit_requests.load() == 1); // No automatic write replay.
    REQUIRE(input.issuer_exists()); // Independent connection proves the write really committed.
    REQUIRE(input.provision(**opened)); // Explicit idempotent reconciliation, new connection.
    REQUIRE(proxy.connections.load() == 2);
    REQUIRE_FALSE(proxy.failed.load());
}

TEST_CASE("PostgreSQL lost authority provision COMMIT reply preserves admission and quota accounts",
          "[integration][cell_pg][deadline][admission_provision]") {
    const auto database = deadline_database();
    if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
    Fault fault = Fault::commit;
    SECTION("provision COMMIT reply is swallowed on open TCP") { fault = Fault::commit; }
    SECTION("connection closes after provisioning commits") { fault = Fault::disconnect_commit; }

    AuthorityInput input(*database);
    require_deadline_migration(input.control.get(), 5, "0005_authority_provision");
    require_successor_schema(input.control.get());
    require_deadline_migration(input.control.get(), 11, "0011_task_successor_recovery_index");
    require_deadline_migration(input.control.get(), 12, "0012_admission_quota");

    UlidFactory ids;
    const auto principal = PrincipalId::from_bytes(ids.next().bytes());
    AuthorityProvisionRequest request;
    request.tenant = input.tenant;
    request.partition = input.partition;
    request.command = CommandId::from_bytes(ids.next().bytes());
    request.cell = input.owner;
    request.epoch = input.epoch;
    request.signing_key = input.key;
    request.signing_key.secret.fill(std::byte{0x65});
    request.issuer_key_reference = "deadline-test-key";
    request.admission_accounts = {AuthorityAdmissionAccount{principal, 7}};
    request.quotas = {{principal, "credit", 125}};
    const auto expected = digest_authority_provision(request);
    REQUIRE(expected);

    ConnectionOwner observer(PQconnectdb((database->conninfo +
        " connect_timeout=2 sslmode=disable gssencmode=disable").c_str()), &PQfinish);
    REQUIRE(observer);
    REQUIRE(PQstatus(observer.get()) == CONNECTION_OK);
    const auto snapshot = [&] {
        // One statement sees all three rows together. xmin detects even a same-value rewrite.
        auto row = sql(observer.get(),
            "SELECT encode(p.command_id,'hex'),p.digest_version,encode(p.request_digest,'hex'),"
            "encode(a.principal_id,'hex'),a.max_pending,a.pending,encode(q.principal_id,'hex'),"
            "q.unit,q.limit_amount,q.used_amount,q.reserved_amount,"
            "json_build_array(p,p.xmin,a,a.xmin,q,q.xmin)::text "
            "FROM oly_cell.authority_provisions p "
            "JOIN oly_cell.admission_accounts a USING (tenant_id,partition_id) "
            "JOIN oly_cell.quota_accounts q USING (tenant_id,partition_id) "
            "WHERE p.tenant_id=decode('" + hex_id(request.tenant) + "','hex') AND p.partition_id=" +
            std::to_string(request.partition.value));
        REQUIRE(PQntuples(row.get()) == 1);
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 0)) == hex_id(request.command));
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 1)) == std::to_string(expected->version));
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 2)) == hex_bytes(expected->hash.bytes));
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 3)) == hex_id(principal));
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 4)) == "7");
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 5)) == "0");
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 6)) == hex_id(principal));
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 7)) == "credit");
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 8)) == "125");
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 9)) == "0");
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 10)) == "0");
        return std::string(PQgetvalue(row.get(), 0, 11));
    };

    DeadlineProxy proxy(*database);
    auto opened = PostgresCellStore::open(proxy.options());
    REQUIRE(opened);
    REQUIRE(proxy.commit_requests.load() == 0);
    proxy.arm(fault);
    const auto start = std::chrono::steady_clock::now();
    const auto lost = (*opened)->provision_authority(request);
    require_bounded(start);
    REQUIRE(std::holds_alternative<AuthorityProvisionUnknown>(lost));
    const auto& unknown = std::get<AuthorityProvisionUnknown>(lost);
    REQUIRE(unknown.tenant == request.tenant);
    REQUIRE(unknown.partition == request.partition);
    REQUIRE(unknown.command == request.command);
    REQUIRE(unknown.digest == *expected);
    REQUIRE(unknown.observation_error.code == "cell.commit_unknown");
    REQUIRE(proxy.hit.load());
    REQUIRE(proxy.commit_complete.load());
    REQUIRE(proxy.commit_requests.load() == 1);
    REQUIRE(proxy.connections.load() == 1);
    REQUIRE_FALSE(proxy.failed.load());

    // Prove the original write is visible before the only explicit retry.
    const auto committed = snapshot();
    const auto retry = (*opened)->provision_authority(request);
    REQUIRE(std::holds_alternative<AuthorityProvisioned>(retry));
    const auto& replay = std::get<AuthorityProvisioned>(retry);
    REQUIRE(replay.replayed);
    REQUIRE(replay.digest == *expected);
    REQUIRE(proxy.connections.load() == 2);
    REQUIRE(proxy.commit_requests.load() == 2);
    REQUIRE(snapshot() == committed);
    REQUIRE_FALSE(proxy.failed.load());
}

TEST_CASE("PostgreSQL lost admission COMMIT reply charges and releases pending quota once",
          "[integration][cell_pg][deadline][admission_quota]") {
    const auto database = deadline_database();
    if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
    Fault fault = Fault::disconnect_commit;
    SECTION("connection closes after admission commits") { fault = Fault::disconnect_commit; }
    SECTION("admission COMMIT reply is swallowed on open TCP") { fault = Fault::commit; }

    AuthorityInput input(*database);
    require_successor_schema(input.control.get());
    require_deadline_migration(input.control.get(), 11, "0011_task_successor_recovery_index");
    require_deadline_migration(input.control.get(), 12, "0012_admission_quota");
    PostgresStoreOptions direct_options;
    direct_options.connection_string = database->conninfo;
    auto direct = PostgresCellStore::open(direct_options);
    REQUIRE(direct);
    REQUIRE(input.provision(**direct));

    UlidFactory ids;
    const auto principal = PrincipalId::from_bytes(ids.next().bytes());
    const auto binary = [](const auto& id) { return "decode('" + hex_id(id) + "','hex')"; };
    const auto tenant = binary(input.tenant);
    const auto stream = binary(input.stream.stream);
    const auto partition = std::to_string(input.partition.value);
    sql(input.control.get(), "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) VALUES (" +
        tenant + "," + stream + "," + partition + ",0,0,0,1,'active',1,''::bytea)");
    sql(input.control.get(), "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES (" + tenant + "," + stream + "," + binary(principal) + ",7,1)");
    sql(input.control.get(), "INSERT INTO oly_cell.admission_accounts (tenant_id,partition_id,principal_id,max_pending) "
        "VALUES (" + tenant + "," + partition + "," + binary(principal) + ",1)");

    auto clock = sql(input.control.get(), "SELECT oly_cell.wall_ms()");
    const auto now = std::stoll(PQgetvalue(clock.get(), 0, 0));
    AdmissionRequest admission;
    admission.identity.key = {input.stream, principal, "quota.deadline", CommandId::from_bytes(ids.next().bytes())};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{now};
    admission.identity.admission_until = UnixMillis{now + 60000};
    admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x41}});
    admission.digest = {request_digest_version, sha256(std::vector<std::byte>{std::byte{0x42}})};
    admission.guard = {input.partition, input.epoch, {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{now};
    admission.canonical_input = {std::byte{0x43}};

    // Observe the account and the exact receipt in one snapshot, outside the tested pool.
    ConnectionOwner observer(PQconnectdb((database->conninfo +
        " connect_timeout=2 sslmode=disable gssencmode=disable").c_str()), &PQfinish);
    REQUIRE(observer);
    REQUIRE(PQstatus(observer.get()) == CONNECTION_OK);
    const auto snapshot = [&](const AdmissionRequest& request, int pending, std::string_view state) {
        auto row = sql(observer.get(), "SELECT a.pending,r.state,r.admission_metered,encode(r.request_digest,'hex'),"
            "row_to_json(r)::text FROM oly_cell.admission_accounts a LEFT JOIN oly_cell.receipts r "
            "ON r.tenant_id=a.tenant_id AND r.partition_id=a.partition_id AND r.principal_id=a.principal_id "
            "AND r.stream_id=" + stream + " AND r.action='quota.deadline' AND r.command_id=" +
            binary(request.identity.key.command) + " WHERE a.tenant_id=" + tenant + " AND a.partition_id=" +
            partition + " AND a.principal_id=" + binary(principal) + " AND a.max_pending=1");
        REQUIRE(PQntuples(row.get()) == 1);
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 0)) == std::to_string(pending));
        if (state.empty()) {
            REQUIRE(PQgetisnull(row.get(), 0, 1));
            return std::string{};
        }
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 1)) == state);
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 2)) == "t");
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 3)) == hex_bytes(request.digest.hash.bytes));
        return std::string(PQgetvalue(row.get(), 0, 4));
    };
    snapshot(admission, 0, {});

    DeadlineProxy proxy(*database);
    auto opened = PostgresCellStore::open(proxy.options());
    REQUIRE(opened);
    REQUIRE(proxy.commit_requests.load() == 0);
    proxy.arm(fault);
    const auto start = std::chrono::steady_clock::now();
    const auto lost = (*opened)->admit(admission);
    require_bounded(start);
    REQUIRE(std::holds_alternative<UnknownCommit>(lost));
    REQUIRE(std::get<UnknownCommit>(lost).key == admission.identity.key);
    REQUIRE(std::get<UnknownCommit>(lost).observation_error.code == "cell.commit_unknown");
    REQUIRE(proxy.hit.load());
    REQUIRE(proxy.commit_complete.load());
    REQUIRE(proxy.commit_requests.load() == 1);
    REQUIRE(proxy.connections.load() == 1);
    REQUIRE_FALSE(proxy.failed.load());

    // Before any retry the lost COMMIT has already filled the only slot.
    const auto accepted = snapshot(admission, 1, "accepted");
    const auto retry = (*opened)->admit(admission);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(retry));
    const auto& replay = std::get<ConfirmedReceipt>(retry);
    REQUIRE(replay.replayed);
    REQUIRE(replay.receipt.state == CommandState::accepted);
    REQUIRE(validate_retry(replay.receipt, admission.identity, admission.digest));
    REQUIRE(proxy.connections.load() == 2);
    REQUIRE(proxy.commit_requests.load() == 2);
    REQUIRE(snapshot(admission, 1, "accepted") == accepted);

    CommitBatch batch;
    batch.identity = admission.identity;
    batch.digest = admission.digest;
    batch.guard = admission.guard;
    batch.now = admission.now;
    batch.result_code = "quota-ok";
    batch.result = {std::byte{0x44}};
    batch.retain_until = UnixMillis{now + 86400000};
    const auto commit = [&](bool replayed) {
        const auto outcome = (*opened)->commit(batch);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
        const auto& confirmed = std::get<ConfirmedReceipt>(outcome);
        REQUIRE(confirmed.replayed == replayed);
        REQUIRE(confirmed.receipt.state == CommandState::committed);
        REQUIRE(validate_retry(confirmed.receipt, batch.identity, batch.digest));
        REQUIRE(confirmed.receipt.result == batch.result);
    };
    commit(false);
    const auto terminal = snapshot(admission, 0, "committed");
    commit(true);
    REQUIRE(snapshot(admission, 0, "committed") == terminal);

    // Refill the slot so even a double release clamped at zero would be observable.
    auto next = admission;
    next.identity.key.command = CommandId::from_bytes(ids.next().bytes());
    const auto refill = (*opened)->admit(next);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(refill));
    REQUIRE_FALSE(std::get<ConfirmedReceipt>(refill).replayed);
    const auto pending = snapshot(next, 1, "accepted");
    commit(true);
    REQUIRE(snapshot(next, 1, "accepted") == pending);
    REQUIRE(snapshot(admission, 1, "committed") == terminal);
    batch.identity = next.identity;
    commit(false);
    snapshot(next, 0, "committed");
    REQUIRE_FALSE(proxy.failed.load());
}

TEST_CASE("PostgreSQL successor proposal lost COMMIT reply preserves committed evidence and retry reference",
          "[integration][cell_pg][deadline][task_install_candidates][successor_proposal]") {
    const auto database = deadline_database();
    if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
    AuthorityInput input(*database);
    require_successor_schema(input.control.get());

    Fault fault = Fault::disconnect_commit;
    SECTION("connection closes after the server commits the successor proposal") { fault = Fault::disconnect_commit; }
    SECTION("successor proposal COMMIT response is swallowed on an open TCP connection") { fault = Fault::commit; }

    // All prerequisites use the validated direct DSN, before a fresh proxy/store exists.
    PostgresStoreOptions direct_options;
    direct_options.connection_string = database->conninfo;
    auto direct = PostgresCellStore::open(direct_options);
    REQUIRE(direct);
    REQUIRE(input.provision(**direct));
    const auto tenant = "decode('" + hex_id(input.tenant) + "','hex')";
    const auto stream = "decode('" + hex_id(input.stream.stream) + "','hex')";
    UlidFactory ids;
    const auto principal = PrincipalId::from_bytes(ids.next().bytes());
    const auto task = TaskId::from_bytes(ids.next().bytes());
    const auto principal_sql = "decode('" + hex_id(principal) + "','hex')";
    auto clock = sql(input.control.get(), "SELECT oly_cell.wall_ms()");
    const auto now = std::stoll(PQgetvalue(clock.get(), 0, 0));
    sql(input.control.get(), "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) VALUES (" +
        tenant + "," + stream + "," + std::to_string(input.partition.value) + ",0,0,0,1,'active',1,''::bytea)");
    sql(input.control.get(), "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES (" + tenant + "," + stream + "," + principal_sql + ",7,1)");

    AdmissionRequest admission;
    admission.identity.key = {input.stream, principal, "task.install.candidate", CommandId::from_bytes(ids.next().bytes())};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{now};
    admission.identity.admission_until = UnixMillis{now + 60000};
    admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x21}});
    admission.digest = {request_digest_version, sha256(std::vector<std::byte>{std::byte{0x22}})};
    admission.guard = {input.partition, input.epoch, {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{now};
    admission.canonical_input = {std::byte{0x23}};
    admission.task = AdmissionRequest::TaskAdmission{task, UnixMillis{now}, std::nullopt, 1, {}};
    REQUIRE(std::holds_alternative<ConfirmedReceipt>((*direct)->admit(admission)));
    const auto task_scope = "tenant_id=" + tenant + " AND task_id=decode('" + hex_id(task) + "','hex')";
    sql(input.control.get(), "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
        "claim_until_ms=oly_cell.wall_ms()+60000 WHERE " + task_scope);
    const TaskResultRecord record{{task, input.stream, input.epoch, Generation{2}, Attempt{1}},
        1, {std::byte{0x31}, std::byte{0x32}}, sha256(std::vector<std::byte>{std::byte{0x31}, std::byte{0x32}})};
    REQUIRE((*direct)->retain_result(record).observation == TaskBoundaryObservation::confirmed);
    CommitBatch original;
    original.identity = admission.identity;
    original.digest = admission.digest;
    original.guard = admission.guard;
    original.now = admission.now;
    original.result_code = "candidate-ok";
    original.result = {std::byte{0x33}};
    original.retain_until = UnixMillis{now + 86400000};
    const auto retained_root = (*direct)->retain_candidate(record, original);
    REQUIRE(retained_root.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retained_root.candidate);
    const TaskInstallCandidateRequest root{record, *retained_root.candidate};
    REQUIRE((*direct)->prevent_candidate(root).observation == TaskBoundaryObservation::confirmed);

    auto proposal = original;
    proposal.result_code = "successor-proposal";
    proposal.result.push_back(std::byte{0xc1});
    // Compute both expected identity and exact persisted OLYB bytes before the fault.
    const auto expected = install_candidate_ref(TaskResultKey{record.claim.stream, record.claim.task,
        record.claim.generation, record.claim.attempt}, proposal);
    const auto canonical = encode_commit_batch(proposal);
    REQUIRE(expected);
    REQUIRE(canonical);
    REQUIRE(*expected != root.candidate);

    // Independent libpq observer never traverses the proxy or leases the tested pool.
    ConnectionOwner observer(PQconnectdb((database->conninfo +
        " connect_timeout=2 sslmode=disable gssencmode=disable").c_str()), &PQfinish);
    REQUIRE(observer);
    REQUIRE(PQstatus(observer.get()) == CONNECTION_OK);
    const auto original_evidence = [&] {
        auto saved = sql(observer.get(), "SELECT row_to_json(t)::text,row_to_json(j)::text,"
            "row_to_json(c)::text,row_to_json(h)::text FROM oly_cell.tasks t "
            "JOIN oly_cell.task_result_journal j USING (tenant_id,task_id,generation,attempt) "
            "JOIN oly_cell.task_install_candidates c USING (tenant_id,task_id,generation,attempt) "
            "JOIN oly_cell.stream_heads h ON h.tenant_id=t.tenant_id AND h.stream_id=t.stream_id "
            "WHERE t.tenant_id=" + tenant + " AND t.task_id=decode('" + hex_id(task) + "','hex') "
            "AND c.prevented_at_ms IS NOT NULL AND c.prevention_epoch=" + std::to_string(input.epoch.value) +
            " AND c.installed_at_ms IS NULL AND c.confirmed_at_ms IS NULL AND j.installed_at_ms IS NULL");
        REQUIRE(PQntuples(saved.get()) == 1);
        std::array<std::string, 4> snapshot;
        for (int i = 0; i < 4; ++i) snapshot[i] = PQgetvalue(saved.get(), 0, i);
        return snapshot;
    };
    const auto before = original_evidence();
    auto absent = sql(observer.get(), "SELECT count(*) FROM oly_cell.task_candidate_successor_proposals WHERE " + task_scope);
    REQUIRE(std::string_view(PQgetvalue(absent.get(), 0, 0)) == "0");
    const auto saved_proposal = [&] {
        auto count = sql(observer.get(), "SELECT count(*) FROM oly_cell.task_candidate_successor_proposals WHERE " + task_scope);
        REQUIRE(std::string_view(PQgetvalue(count.get(), 0, 0)) == "1");
        auto saved = sql(observer.get(), "SELECT encode(candidate_id,'hex'),encode(batch_digest,'hex'),"
            "encode(batch_bytes,'hex'),created_epoch,created_at_ms,encode(predecessor_id,'hex'),"
            "encode(predecessor_batch_digest,'hex'),encode(original_payload_digest,'hex'),"
            "created_at_ms > 0,row_to_json(p)::text FROM oly_cell.task_candidate_successor_proposals p WHERE " +
            task_scope + " AND stream_id=" + stream + " AND partition_id=" + std::to_string(input.partition.value) +
            " AND generation=2 AND attempt=1");
        REQUIRE(PQntuples(saved.get()) == 1);
        for (int i = 0; i < PQnfields(saved.get()); ++i) REQUIRE_FALSE(PQgetisnull(saved.get(), 0, i));
        REQUIRE(std::string_view(PQgetvalue(saved.get(), 0, 0)) == hex_id(expected->id));
        REQUIRE(std::string_view(PQgetvalue(saved.get(), 0, 1)) == hex_bytes(expected->batch_digest.bytes));
        REQUIRE(std::string_view(PQgetvalue(saved.get(), 0, 2)) == hex_bytes(*canonical));
        REQUIRE(std::stoll(PQgetvalue(saved.get(), 0, 3)) == proposal.guard.epoch.value);
        REQUIRE(std::string_view(PQgetvalue(saved.get(), 0, 5)) == hex_id(root.candidate.id));
        REQUIRE(std::string_view(PQgetvalue(saved.get(), 0, 6)) == hex_bytes(root.candidate.batch_digest.bytes));
        REQUIRE(std::string_view(PQgetvalue(saved.get(), 0, 7)) == hex_bytes(record.payload_digest.bytes));
        REQUIRE(std::string_view(PQgetvalue(saved.get(), 0, 8)) == "t");
        return std::array<std::string, 2>{PQgetvalue(saved.get(), 0, 4), PQgetvalue(saved.get(), 0, 9)};
    };

    DeadlineProxy proxy(*database);
    auto options = proxy.options();
    options.pool_size = 1;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    REQUIRE(proxy.connections.load() == 1);
    REQUIRE(proxy.commit_requests.load() == 0);
    proxy.arm(fault);
    const auto start = std::chrono::steady_clock::now();
    const auto lost = (*opened)->retain_successor_proposal(record, root.candidate, proposal);
    require_bounded(start);
    REQUIRE(lost.boundary.observation == TaskBoundaryObservation::unknown);
    REQUIRE_FALSE(lost.boundary.replayed);
    REQUIRE(lost.boundary.error.code == "cell.commit_unknown");
    REQUIRE(lost.candidate);
    REQUIRE(*lost.candidate == *expected);
    REQUIRE(proxy.hit.load());
    REQUIRE(proxy.commit_complete.load());
    REQUIRE(proxy.commit_requests.load() == 1); // No automatic retain replay.
    REQUIRE(proxy.connections.load() == 1);
    REQUIRE_FALSE(proxy.failed.load());

    // This visibility proof precedes ANY explicit retry: the server really committed.
    const auto committed = saved_proposal();
    REQUIRE(original_evidence() == before);
    REQUIRE(proxy.commit_requests.load() == 1);
    const auto retry = (*opened)->retain_successor_proposal(record, root.candidate, proposal);
    REQUIRE(retry.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retry.boundary.replayed);
    REQUIRE(retry.candidate);
    REQUIRE(*retry.candidate == *expected);
    REQUIRE(proxy.commit_requests.load() == 2); // Exactly the initial attempt and explicit retry.
    REQUIRE(proxy.connections.load() == 2); // Poisoned slot was discarded and reconnected.
    REQUIRE_FALSE(proxy.failed.load());
    REQUIRE(saved_proposal() == committed); // Includes exact original created_at_ms and full row.
    REQUIRE(original_evidence() == before); // Root prevention and original journal survive both calls.
    const auto blocked_root = (*direct)->install_candidate(root);
    REQUIRE(std::holds_alternative<NotCommitted>(blocked_root));
    REQUIRE(std::get<NotCommitted>(blocked_root).reason.code == "cell.candidate_never_install");
    REQUIRE(original_evidence() == before);
    REQUIRE(saved_proposal() == committed);
}

TEST_CASE("PostgreSQL schema10 successor methods preserve committed bindings after lost COMMIT replies",
          "[integration][cell_pg][deadline][successor_installation]") {
    enum class Operation { activate, install, confirm };
    const auto exercise = [](Operation operation) {
        Fault fault = Fault::disconnect_commit;
        SECTION("connection closes after real COMMIT") { fault = Fault::disconnect_commit; }
        SECTION("real COMMIT reply is swallowed on open TCP") { fault = Fault::commit; }
        const auto database = deadline_database();
        if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
        AuthorityInput input(*database);
        require_successor_schema(input.control.get());
        // Prerequisites never lease the tested pool or traverse its proxy.
        PostgresStoreOptions direct_options;
        direct_options.connection_string = database->conninfo;
        auto direct = PostgresCellStore::open(direct_options);
        REQUIRE(direct);
        REQUIRE(input.provision(**direct));
        UlidFactory ids;
        const auto principal = PrincipalId::from_bytes(ids.next().bytes());
        const auto task = TaskId::from_bytes(ids.next().bytes());
        const auto event = EventId::from_bytes(ids.next().bytes());
        const auto binary = [](const auto& id) { return "decode('" + hex_id(id) + "','hex')"; };
        const auto bytes = [](std::span<const std::byte> value) {
            return "decode('" + hex_bytes(value) + "','hex')";
        };
        const auto tenant = binary(input.tenant);
        const auto stream = binary(input.stream.stream);
        const auto task_scope = "tenant_id=" + tenant + " AND task_id=" + binary(task);
        const auto stream_scope = "tenant_id=" + tenant + " AND stream_id=" + stream;
        auto clock = sql(input.control.get(), "SELECT oly_cell.wall_ms()");
        const auto now = std::stoll(PQgetvalue(clock.get(), 0, 0));
        sql(input.control.get(), "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
            "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) VALUES (" +
            tenant + "," + stream + "," + std::to_string(input.partition.value) + ",0,0,0,1,'active',1,''::bytea)");
        sql(input.control.get(), "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
            "VALUES (" + tenant + "," + stream + "," + binary(principal) + ",7,1)");
        AdmissionRequest admission;
        admission.identity.key = {input.stream, principal, "task.successor.deadline", CommandId::from_bytes(ids.next().bytes())};
        admission.identity.issuer_generation = Generation{1};
        admission.identity.issued_at = UnixMillis{now};
        admission.identity.admission_until = UnixMillis{now + 60000};
        admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0xe1}});
        admission.digest = {request_digest_version, sha256(std::vector<std::byte>{std::byte{0xe2}})};
        admission.guard = {input.partition, input.epoch, {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
        admission.now = UnixMillis{now};
        admission.canonical_input = {std::byte{0xe3}};
        admission.task = AdmissionRequest::TaskAdmission{task, UnixMillis{now}, std::nullopt, 1, {}};
        REQUIRE(std::holds_alternative<ConfirmedReceipt>((*direct)->admit(admission)));
        sql(input.control.get(), "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
            "claim_until_ms=oly_cell.wall_ms()+60000 WHERE " + task_scope);
        const TaskResultRecord record{{task, input.stream, input.epoch, Generation{2}, Attempt{1}},
            1, {std::byte{0xe4}, std::byte{0xe5}}, sha256(std::vector<std::byte>{std::byte{0xe4}, std::byte{0xe5}})};
        REQUIRE((*direct)->retain_result(record).observation == TaskBoundaryObservation::confirmed);
        CommitBatch original;
        original.identity = admission.identity;
        original.digest = admission.digest;
        original.guard = admission.guard;
        original.now = admission.now;
        original.result_code = "root-never-installed";
        original.result = {std::byte{0xe6}};
        original.retain_until = UnixMillis{now + 86400000};
        const auto retained_root = (*direct)->retain_candidate(record, original);
        REQUIRE(retained_root.boundary.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(retained_root.candidate);
        const TaskInstallCandidateRequest root{record, *retained_root.candidate};
        REQUIRE((*direct)->prevent_candidate(root).observation == TaskBoundaryObservation::confirmed);
        auto proposal = original;
        proposal.result_code = "successor-installed-once";
        proposal.result = {std::byte{0xe7}, std::byte{0xe8}};
        proposal.facts.push_back(FactDraft{event, 1, "task.successor.deadline.fact", {std::byte{0xe9}}, std::nullopt});
        // Deterministic references and complete canonical bytes exist before any fault.
        const auto expected = install_candidate_ref(TaskResultKey{input.stream, task, Generation{2}, Attempt{1}}, proposal);
        const auto canonical = encode_commit_batch(proposal);
        const auto root_canonical = encode_commit_batch(original);
        REQUIRE(expected);
        REQUIRE(canonical);
        REQUIRE(root_canonical);
        REQUIRE(*expected != root.candidate);
        const TaskInstallSuccessorRequest request{record, root.candidate, *expected};
        const auto retained = (*direct)->retain_successor_proposal(record, root.candidate, proposal);
        REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(retained.candidate);
        REQUIRE(*retained.candidate == *expected);
        const auto require_receipt = [&](const Receipt& receipt) {
            REQUIRE(validate_retry(receipt, proposal.identity, proposal.digest));
            REQUIRE(receipt.state == CommandState::committed);
            REQUIRE_FALSE(receipt.reconciliation_pending);
            REQUIRE(receipt.result == proposal.result);
            REQUIRE(receipt.result_code == proposal.result_code);
            REQUIRE(receipt.result_version);
            const StreamVersion version{Sequence{1}, Revision{0}, Revision{0}, Revision{1}};
            REQUIRE(*receipt.result_version == version);
            REQUIRE(receipt.terminal_at);
            REQUIRE(receipt.retain_until);
            REQUIRE(*receipt.retain_until == proposal.retain_until);
        };
        if (operation != Operation::activate) {
            const auto activated = (*direct)->activate_successor(request);
            REQUIRE(activated.observation == TaskBoundaryObservation::confirmed);
            REQUIRE_FALSE(activated.replayed);
        }
        if (operation == Operation::confirm) {
            const auto installed = (*direct)->install_successor(request);
            REQUIRE(std::holds_alternative<ConfirmedReceipt>(installed));
            REQUIRE_FALSE(std::get<ConfirmedReceipt>(installed).replayed);
            require_receipt(std::get<ConfirmedReceipt>(installed).receipt);
        }
        ConnectionOwner observer(PQconnectdb((database->conninfo +
            " connect_timeout=2 sslmode=disable gssencmode=disable").c_str()), &PQfinish);
        REQUIRE(observer);
        REQUIRE(PQstatus(observer.get()) == CONNECTION_OK);
        const auto snapshot = [&](bool activated, bool installed, bool confirmed) {
            // Full rows include all creation/install/confirmation timestamps and auth/version/result fields.
            // Exact predicates independently bind those rows; equality alone cannot bless a wrong seed.
            std::string where = "t.tenant_id=" + tenant + " AND t.task_id=" + binary(task) +
                " AND t.stream_id=" + stream + " AND t.partition_id=" + std::to_string(input.partition.value) +
                " AND t.generation=2 AND t.attempt=1 AND t.origin_principal_id=" + binary(principal) +
                " AND t.origin_action='task.successor.deadline' AND t.origin_command_id=" + binary(proposal.identity.key.command) +
                " AND j.stream_id=t.stream_id AND j.partition_id=t.partition_id AND j.codec_version=1"
                " AND j.payload=" + bytes(record.payload) + " AND j.payload_digest=" + bytes(record.payload_digest.bytes) +
                " AND j.retained_epoch=" + std::to_string(input.epoch.value) + " AND j.retained_at_ms>0"
                " AND c.stream_id=t.stream_id AND c.partition_id=t.partition_id AND c.original_payload_digest=j.payload_digest"
                " AND c.candidate_id=" + binary(root.candidate.id) + " AND c.batch_digest=" + bytes(root.candidate.batch_digest.bytes) +
                " AND c.batch_bytes=" + bytes(*root_canonical) + " AND c.created_epoch=" + std::to_string(input.epoch.value) +
                " AND c.created_at_ms>0 AND c.prevented_at_ms>0 AND c.prevention_epoch=" + std::to_string(input.epoch.value) +
                " AND c.installed_at_ms IS NULL AND c.confirmed_at_ms IS NULL AND c.installed_principal_id IS NULL"
                " AND c.installed_action IS NULL AND c.installed_command_id IS NULL AND c.installed_request_digest IS NULL"
                " AND p.stream_id=t.stream_id AND p.partition_id=t.partition_id AND p.original_payload_digest=j.payload_digest"
                " AND p.predecessor_id=c.candidate_id AND p.predecessor_batch_digest=c.batch_digest"
                " AND p.candidate_id=" + binary(expected->id) + " AND p.batch_digest=" + bytes(expected->batch_digest.bytes) +
                " AND p.batch_bytes=" + bytes(*canonical) + " AND p.created_epoch=" + std::to_string(input.epoch.value) +
                " AND p.created_at_ms>0 AND r.partition_id=t.partition_id AND r.identity_version=" + std::to_string(proposal.identity.format) +
                " AND r.issuer_generation=" + std::to_string(proposal.identity.issuer_generation.value) +
                " AND r.issued_at_ms=" + std::to_string(proposal.identity.issued_at.value) +
                " AND r.admission_until_ms=" + std::to_string(proposal.identity.admission_until.value) +
                " AND r.identity_authentication=" + bytes(proposal.identity.authentication.bytes) +
                " AND r.digest_version=" + std::to_string(proposal.digest.version) +
                " AND r.request_digest=" + bytes(proposal.digest.hash.bytes) +
                " AND r.required_permissions=6 AND NOT r.reconciliation_pending AND h.lifecycle='active'"
                " AND h.state_revision=0 AND h.policy_revision=0 AND h.acl_revision=1 AND h.current_state=''::bytea";
            if (activated) {
                where += " AND a.stream_id=p.stream_id AND a.partition_id=p.partition_id"
                    " AND a.original_payload_digest=p.original_payload_digest AND a.predecessor_id=p.predecessor_id"
                    " AND a.predecessor_batch_digest=p.predecessor_batch_digest AND a.candidate_id=p.candidate_id"
                    " AND a.batch_digest=p.batch_digest AND a.activation_epoch=" + std::to_string(input.epoch.value) +
                    " AND a.activated_at_ms>0";
            } else where += " AND a.task_id IS NULL";
            if (installed) {
                where += " AND t.state='terminal' AND t.claim_until_ms IS NULL AND t.result=r.result"
                    " AND r.state='committed' AND i.state=r.state AND r.terminal_at_ms>0 AND r.retain_until_ms=" +
                    std::to_string(proposal.retain_until.value) + " AND r.result_code='successor-installed-once' AND r.result=" + bytes(proposal.result) +
                    " AND (r.result_head_seq,r.result_state_revision,r.result_policy_revision,r.result_acl_revision)=(1,0,0,1)"
                    " AND h.head_seq=1 AND j.installed_at_ms>0 AND a.installed_at_ms>0 AND a.installed_epoch=" +
                    std::to_string(input.epoch.value) +
                    " AND (j.installed_principal_id,j.installed_action,j.installed_command_id,j.installed_request_digest)="
                    "(r.principal_id,r.action,r.command_id,r.request_digest)"
                    " AND (a.installed_principal_id,a.installed_action,a.installed_command_id,a.installed_request_digest)="
                    "(r.principal_id,r.action,r.command_id,r.request_digest)";
            } else {
                where += " AND t.state='claimed' AND t.result IS NULL AND t.claim_until_ms IS NOT NULL"
                    " AND r.state='accepted' AND i.state=r.state AND r.terminal_at_ms IS NULL AND r.retain_until_ms IS NULL"
                    " AND r.result=''::bytea AND r.result_code='' AND r.result_head_seq IS NULL"
                    " AND r.result_state_revision IS NULL AND r.result_policy_revision IS NULL AND r.result_acl_revision IS NULL"
                    " AND h.head_seq=0 AND j.installed_at_ms IS NULL AND j.installed_principal_id IS NULL"
                    " AND j.installed_action IS NULL AND j.installed_command_id IS NULL AND j.installed_request_digest IS NULL"
                    " AND a.installed_at_ms IS NULL AND a.installed_epoch IS NULL AND a.installed_principal_id IS NULL"
                    " AND a.installed_action IS NULL AND a.installed_command_id IS NULL AND a.installed_request_digest IS NULL";
            }
            where += confirmed ? " AND a.confirmed_at_ms>0" : " AND a.confirmed_at_ms IS NULL";
            auto saved = sql(observer.get(), "SELECT COALESCE(row_to_json(a)::text,'null'),row_to_json(p)::text,"
                "row_to_json(c)::text,row_to_json(j)::text,row_to_json(t)::text,row_to_json(r)::text,"
                "row_to_json(h)::text,row_to_json(i)::text,"
                "(SELECT COALESCE(json_agg(row_to_json(f) ORDER BY f.seq)::text,'[]') FROM oly_cell.facts f "
                "WHERE f.tenant_id=t.tenant_id AND f.stream_id=t.stream_id) "
                "FROM oly_cell.tasks t JOIN oly_cell.task_result_journal j USING (tenant_id,task_id,generation,attempt) "
                "JOIN oly_cell.task_install_candidates c USING (tenant_id,task_id,generation,attempt) "
                "JOIN oly_cell.task_candidate_successor_proposals p USING (tenant_id,task_id,generation,attempt) "
                "LEFT JOIN oly_cell.task_candidate_successor_activations a USING (tenant_id,task_id,generation,attempt) "
                "JOIN oly_cell.stream_heads h ON h.tenant_id=t.tenant_id AND h.stream_id=t.stream_id "
                "JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
                "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action AND r.command_id=t.origin_command_id "
                "JOIN oly_cell.inbox i ON (i.tenant_id,i.stream_id,i.principal_id,i.action,i.command_id)="
                "(r.tenant_id,r.stream_id,r.principal_id,r.action,r.command_id) WHERE " + where);
            REQUIRE(PQntuples(saved.get()) == 1);
            std::array<std::string, 9> result;
            for (int col = 0; col < 9; ++col) {
                REQUIRE_FALSE(PQgetisnull(saved.get(), 0, col));
                result[col] = PQgetvalue(saved.get(), 0, col);
            }
            for (const auto* table : {"tasks", "receipts", "inbox", "task_result_journal", "task_install_candidates",
                                      "task_candidate_successor_proposals", "task_candidate_successor_activations", "facts"}) {
                const std::string name = table;
                auto count = sql(observer.get(), "SELECT count(*) FROM oly_cell." + name + " WHERE " + stream_scope);
                const auto expected_count = name == "facts" ? (installed ? "1" : "0") :
                    (name == "task_candidate_successor_activations" ? (activated ? "1" : "0") : "1");
                REQUIRE(std::string_view(PQgetvalue(count.get(), 0, 0)) == expected_count);
            }
            if (installed) {
                auto fact = sql(observer.get(), "SELECT 1 FROM oly_cell.facts WHERE " + stream_scope +
                    " AND seq=1 AND event_id=" + binary(event) + " AND schema_version=1"
                    " AND kind='task.successor.deadline.fact' AND payload=decode('e9','hex') AND caused_by IS NULL"
                    " AND origin_principal_id=" + binary(principal) + " AND origin_action='task.successor.deadline'"
                    " AND origin_command_id=" + binary(proposal.identity.key.command));
                REQUIRE(PQntuples(fact.get()) == 1);
            }
            return result;
        };
        const auto before = snapshot(operation != Operation::activate, operation == Operation::confirm, false);
        DeadlineProxy proxy(*database);
        auto options = proxy.options();
        options.pool_size = 1;
        auto opened = PostgresCellStore::open(options);
        REQUIRE(opened);
        REQUIRE(proxy.connections.load() == 1);
        REQUIRE(proxy.commit_requests.load() == 0);
        // Preload is a read transaction: let its COMMIT succeed so only the business
        // COMMIT becomes UnknownCommit. Losing the preload reply would be NotCommitted.
        proxy.arm(fault, operation == Operation::install ? 1u : 0u);
        const unsigned initial_commits = operation == Operation::install ? 2u : 1u;
        const auto start = std::chrono::steady_clock::now();
        if (operation == Operation::activate) {
            const auto lost = (*opened)->activate_successor(request);
            REQUIRE(lost.observation == TaskBoundaryObservation::unknown);
            REQUIRE_FALSE(lost.replayed);
            REQUIRE(lost.error.code == "cell.commit_unknown");
        } else if (operation == Operation::install) {
            const auto lost = (*opened)->install_successor(request);
            REQUIRE(std::holds_alternative<UnknownCommit>(lost));
            REQUIRE(std::get<UnknownCommit>(lost).key == proposal.identity.key);
            REQUIRE(std::get<UnknownCommit>(lost).observation_error.code == "cell.commit_unknown");
        } else {
            // Even with a positively known installed receipt, an unknown confirmation
            // cannot return that receipt/evidence or lose ownership of this exact request.
            const auto lost = (*opened)->confirm_successor(request);
            REQUIRE(lost);
            REQUIRE(lost->observation == TaskResultInstallationObservation::unresolved);
            REQUIRE(lost->reason.code == "cell.commit_unknown");
            REQUIRE_FALSE(lost->receipt);
            REQUIRE_FALSE(lost->evidence);
        }
        require_bounded(start);
        REQUIRE(proxy.hit.load());
        REQUIRE(proxy.commit_complete.load());
        REQUIRE(proxy.commit_requests.load() == initial_commits);
        REQUIRE(proxy.connections.load() == 1);
        REQUIRE_FALSE(proxy.failed.load());
        // This complete visibility proof MUST precede the only explicit same-binding retry.
        const auto committed = snapshot(true, operation != Operation::activate, operation == Operation::confirm);
        REQUIRE(committed[1] == before[1]); // Exact immutable proposal, including created_at_ms.
        REQUIRE(committed[2] == before[2]); // Root remains permanently prevented and never installed/confirmed.
        if (operation != Operation::install) {
            for (std::size_t col = 1; col < before.size(); ++col) REQUIRE(committed[col] == before[col]);
        }
        REQUIRE(committed[0] != before[0]); // Activation creation, install link or first confirmation really changed.
        REQUIRE(proxy.commit_requests.load() == initial_commits);
        if (operation == Operation::activate) {
            const auto retry = (*opened)->activate_successor(request);
            REQUIRE(retry.observation == TaskBoundaryObservation::confirmed);
            REQUIRE(retry.replayed);
        } else if (operation == Operation::install) {
            const auto retry = (*opened)->install_successor(request);
            REQUIRE(std::holds_alternative<ConfirmedReceipt>(retry));
            REQUIRE(std::get<ConfirmedReceipt>(retry).replayed);
            require_receipt(std::get<ConfirmedReceipt>(retry).receipt);
        } else {
            const auto retry = (*opened)->confirm_successor(request);
            REQUIRE(retry);
            REQUIRE(retry->observation == TaskResultInstallationObservation::confirmed);
            REQUIRE(retry->receipt);
            REQUIRE(retry->evidence);
            require_receipt(*retry->receipt);
        }
        // Install repeats both preload and business COMMITs; confirmation replay also
        // sends a read COMMIT, while preserving the original confirmed_at_ms.
        REQUIRE(proxy.commit_requests.load() == (operation == Operation::install ? 4u : 2u));
        REQUIRE(proxy.connections.load() == 2);
        REQUIRE_FALSE(proxy.failed.load());
        REQUIRE(snapshot(true, operation != Operation::activate, operation == Operation::confirm) == committed);
        const auto blocked = (*direct)->install_candidate(root);
        REQUIRE(std::holds_alternative<NotCommitted>(blocked));
        REQUIRE(std::get<NotCommitted>(blocked).reason.code == "cell.candidate_never_install");
        REQUIRE(snapshot(true, operation != Operation::activate, operation == Operation::confirm) == committed);
    };
    SECTION("activate_successor") { exercise(Operation::activate); }
    SECTION("install_successor") { exercise(Operation::install); }
    SECTION("confirm_successor") { exercise(Operation::confirm); }
}

TEST_CASE("PostgreSQL COMMIT returning ROLLBACK is never confirmed", "[integration][cell_pg][deadline]") {
    const auto database = deadline_database();
    if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
    AuthorityInput input(*database);
    DeadlineProxy proxy(*database);
    auto opened = PostgresCellStore::open(proxy.options());
    REQUIRE(opened);
    proxy.arm(Fault::rollback);
    auto outcome = input.provision(**opened);
    REQUIRE_FALSE(outcome);
    REQUIRE(outcome.error().code == "cell.transaction_rolled_back");
    REQUIRE(proxy.hit.load());
    REQUIRE_FALSE(input.issuer_exists());
    REQUIRE(input.provision(**opened));
    REQUIRE(proxy.connections.load() == 1); // A fully drained idle rollback is reusable.
    REQUIRE_FALSE(proxy.failed.load());
}

TEST_CASE("PostgreSQL lost cancellation COMMIT reply stays unknown and explicit retry preserves terminal receipt",
          "[integration][cell_pg][deadline][cancel]") {
    const auto database = deadline_database();
    if (!database) SKIP("set OLY_PG_DEADLINE_DSN to an explicit loopback postgres DSN with port and dbname=oly_continuous_test");
    Fault fault = Fault::disconnect_commit;
    SECTION("connection closes after cancellation commits") { fault = Fault::disconnect_commit; }
    SECTION("cancellation COMMIT reply is swallowed on open TCP") { fault = Fault::commit; }

    AuthorityInput input(*database);
    require_successor_schema(input.control.get());
    require_deadline_migration(input.control.get(), 11, "0011_task_successor_recovery_index");
    require_deadline_migration(input.control.get(), 12, "0012_admission_quota");
    PostgresStoreOptions direct_options;
    direct_options.connection_string = database->conninfo;
    auto direct = PostgresCellStore::open(direct_options);
    REQUIRE(direct);
    REQUIRE(input.provision(**direct));

    UlidFactory ids;
    const auto principal = PrincipalId::from_bytes(ids.next().bytes());
    const auto task = TaskId::from_bytes(ids.next().bytes());
    const auto binary = [](const auto& id) { return "decode('" + hex_id(id) + "','hex')"; };
    const auto tenant = binary(input.tenant);
    const auto stream = binary(input.stream.stream);
    const auto partition = std::to_string(input.partition.value);
    sql(input.control.get(), "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) VALUES (" +
        tenant + "," + stream + "," + partition + ",0,0,0,1,'active',1,''::bytea)");
    sql(input.control.get(), "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES (" + tenant + "," + stream + "," + binary(principal) + ",7,1)");
    sql(input.control.get(), "INSERT INTO oly_cell.admission_accounts (tenant_id,partition_id,principal_id,max_pending) "
        "VALUES (" + tenant + "," + partition + "," + binary(principal) + ",1)");

    auto clock = sql(input.control.get(), "SELECT oly_cell.wall_ms()");
    const auto now = std::stoll(PQgetvalue(clock.get(), 0, 0));
    AdmissionRequest admission;
    admission.identity.key = {input.stream, principal, "deadline.cancel", CommandId::from_bytes(ids.next().bytes())};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{now};
    admission.identity.admission_until = UnixMillis{now + 60000};
    admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x51}});
    admission.digest = {request_digest_version, sha256(std::vector<std::byte>{std::byte{0x52}})};
    admission.guard = {input.partition, input.epoch, {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{now};
    admission.canonical_input = {std::byte{0x53}};
    admission.task = AdmissionRequest::TaskAdmission{
        task, UnixMillis{now}, std::nullopt, 1, {std::byte{0x54}, std::byte{0x55}}};
    const auto admitted = (*direct)->admit(admission);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(admitted));
    const auto& accepted = std::get<ConfirmedReceipt>(admitted);
    REQUIRE_FALSE(accepted.replayed);
    REQUIRE(accepted.receipt.state == CommandState::accepted);
    REQUIRE(accepted.task);
    REQUIRE(accepted.task->state == TaskState::ready);

    ConnectionOwner observer(PQconnectdb((database->conninfo +
        " connect_timeout=2 sslmode=disable gssencmode=disable").c_str()), &PQfinish);
    REQUIRE(observer);
    REQUIRE(PQstatus(observer.get()) == CONNECTION_OK);
    struct CancelSnapshot {
        std::string receipt_state;
        std::string inbox_state;
        std::optional<std::string> inbox_claim_until;
        std::string task_state;
        std::optional<std::string> task_claim_until;
        std::string pending;
        std::string max_pending;
        std::string accepted_at;
        std::optional<std::string> terminal_at;
        std::optional<std::string> retain_until;
        std::string facts;
        std::string charges;
        std::string outbox;
        std::string attempts;
        std::string journal;
        std::string candidates;
        std::string rows;
    };
    const auto snapshot = [&] {
        auto row = sql(observer.get(),
            "SELECT r.state::text,i.state::text,i.claim_until_ms,t.state::text,t.claim_until_ms,"
            "a.pending,a.max_pending,r.accepted_at_ms,r.terminal_at_ms,r.retain_until_ms,"
            "(SELECT count(*) FROM oly_cell.facts f WHERE f.tenant_id=r.tenant_id AND f.stream_id=r.stream_id),"
            "(SELECT count(*) FROM oly_cell.charge_reservations c WHERE c.tenant_id=r.tenant_id "
            "AND c.origin_principal_id=r.principal_id AND c.stream_id=r.stream_id "
            "AND c.origin_action=r.action AND c.origin_command_id=r.command_id),"
            "(SELECT count(*) FROM oly_cell.outbox o WHERE o.tenant_id=r.tenant_id "
            "AND o.origin_principal_id=r.principal_id AND o.stream_id=r.stream_id "
            "AND o.origin_action=r.action AND o.origin_command_id=r.command_id),"
            "(SELECT count(*) FROM oly_cell.task_attempts ta WHERE ta.tenant_id=r.tenant_id AND ta.task_id=t.task_id),"
            "(SELECT count(*) FROM oly_cell.task_result_journal j WHERE j.tenant_id=r.tenant_id AND j.task_id=t.task_id),"
            "(SELECT count(*) FROM oly_cell.task_install_candidates k WHERE k.tenant_id=r.tenant_id AND k.task_id=t.task_id),"
            "json_build_array(r,r.xmin,i,i.xmin,t,t.xmin,a,a.xmin)::text "
            "FROM oly_cell.receipts r "
            "JOIN oly_cell.inbox i ON (i.tenant_id,i.principal_id,i.stream_id,i.action,i.command_id)="
            "(r.tenant_id,r.principal_id,r.stream_id,r.action,r.command_id) "
            "JOIN oly_cell.tasks t ON (t.tenant_id,t.origin_principal_id,t.stream_id,t.origin_action,t.origin_command_id)="
            "(r.tenant_id,r.principal_id,r.stream_id,r.action,r.command_id) "
            "JOIN oly_cell.admission_accounts a ON (a.tenant_id,a.partition_id,a.principal_id)="
            "(r.tenant_id,r.partition_id,r.principal_id) "
            "WHERE r.tenant_id=" + tenant + " AND r.principal_id=" + binary(principal) +
            " AND r.stream_id=" + stream + " AND r.action='" + admission.identity.key.action +
            "' AND r.command_id=" + binary(admission.identity.key.command));
        REQUIRE(PQntuples(row.get()) == 1);
        const auto value = [&](int column) -> std::optional<std::string> {
            if (PQgetisnull(row.get(), 0, column)) return std::nullopt;
            return std::string(PQgetvalue(row.get(), 0, column));
        };
        const auto required = [&](int column) {
            auto text = value(column);
            REQUIRE(text);
            return *text;
        };
        CancelSnapshot out;
        out.receipt_state = required(0);
        out.inbox_state = required(1);
        out.inbox_claim_until = value(2);
        out.task_state = required(3);
        out.task_claim_until = value(4);
        out.pending = required(5);
        out.max_pending = required(6);
        out.accepted_at = required(7);
        out.terminal_at = value(8);
        out.retain_until = value(9);
        out.facts = required(10);
        out.charges = required(11);
        out.outbox = required(12);
        out.attempts = required(13);
        out.journal = required(14);
        out.candidates = required(15);
        out.rows = required(16);
        return out;
    };
    const auto unchanged = [](const CancelSnapshot& before, const CancelSnapshot& after) {
        return before.receipt_state == after.receipt_state && before.inbox_state == after.inbox_state &&
            before.inbox_claim_until == after.inbox_claim_until && before.task_state == after.task_state &&
            before.task_claim_until == after.task_claim_until && before.pending == after.pending &&
            before.max_pending == after.max_pending && before.accepted_at == after.accepted_at &&
            before.terminal_at == after.terminal_at && before.retain_until == after.retain_until &&
            before.facts == after.facts && before.charges == after.charges && before.outbox == after.outbox &&
            before.attempts == after.attempts && before.journal == after.journal &&
            before.candidates == after.candidates && before.rows == after.rows;
    };

    const auto before = snapshot();
    REQUIRE(before.receipt_state == "accepted");
    REQUIRE(before.inbox_state == "accepted");
    REQUIRE_FALSE(before.inbox_claim_until);
    REQUIRE(before.task_state == "ready");
    REQUIRE_FALSE(before.task_claim_until);
    REQUIRE(before.pending == "1");
    REQUIRE(before.max_pending == "1");
    REQUIRE_FALSE(before.terminal_at);
    REQUIRE_FALSE(before.retain_until);
    REQUIRE(before.facts == "0");
    REQUIRE(before.charges == "0");
    REQUIRE(before.outbox == "0");
    REQUIRE(before.attempts == "0");
    REQUIRE(before.journal == "0");
    REQUIRE(before.candidates == "0");

    CancelCommandRequest cancel;
    cancel.key = admission.identity.key;
    cancel.actor = principal;
    cancel.owner_epoch = input.epoch;
    cancel.required_permissions = 6;
    cancel.retention_ms = 60000;

    CancelSnapshot committed;
    std::int64_t terminal_at = 0;
    std::int64_t retain_until = 0;
    {
        DeadlineProxy proxy(*database);
        auto options = proxy.options();
        options.pool_size = 1;
        auto opened = PostgresCellStore::open(options);
        REQUIRE(opened);
        REQUIRE(proxy.connections.load() == 1);
        REQUIRE(proxy.commit_requests.load() == 0);
        proxy.arm(fault);
        const auto start = std::chrono::steady_clock::now();
        const auto lost = (*opened)->cancel_command(cancel);
        require_bounded(start);
        REQUIRE(std::holds_alternative<UnknownCommit>(lost));
        const auto& unknown = std::get<UnknownCommit>(lost);
        REQUIRE(unknown.key == admission.identity.key);
        REQUIRE(unknown.observation_error.code == "cell.commit_unknown");
        REQUIRE(proxy.hit.load());
        REQUIRE(proxy.commit_complete.load());
        REQUIRE(proxy.commit_requests.load() == 1);
        REQUIRE(proxy.connections.load() == 1);
        REQUIRE_FALSE(proxy.failed.load());

        // Independent observer verifies the real commit before the proxy stops.
        committed = snapshot();
        REQUIRE(committed.receipt_state == "cancelled");
        REQUIRE(committed.inbox_state == "cancelled");
        REQUIRE_FALSE(committed.inbox_claim_until);
        REQUIRE(committed.task_state == "terminal");
        REQUIRE_FALSE(committed.task_claim_until);
        REQUIRE(committed.pending == "0");
        REQUIRE(committed.max_pending == "1");
        REQUIRE(committed.terminal_at);
        REQUIRE(committed.retain_until);
        terminal_at = std::stoll(*committed.terminal_at);
        retain_until = std::stoll(*committed.retain_until);
        REQUIRE(terminal_at > 0);
        REQUIRE(terminal_at >= std::stoll(committed.accepted_at));
        REQUIRE(retain_until == terminal_at + cancel.retention_ms);
        REQUIRE(committed.facts == "0");
        REQUIRE(committed.charges == "0");
        REQUIRE(committed.outbox == "0");
        REQUIRE(committed.attempts == "0");
        REQUIRE(committed.journal == "0");
        REQUIRE(committed.candidates == "0");
        REQUIRE(committed.rows != before.rows);
    }

    const auto retried = (*direct)->cancel_command(cancel);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(retried));
    const auto& replay = std::get<ConfirmedReceipt>(retried);
    REQUIRE(replay.replayed);
    REQUIRE(replay.receipt.state == CommandState::cancelled);
    REQUIRE(validate_retry(replay.receipt, admission.identity, admission.digest));
    REQUIRE(replay.receipt.terminal_at);
    REQUIRE(replay.receipt.retain_until);
    REQUIRE(replay.receipt.terminal_at->value == terminal_at);
    REQUIRE(replay.receipt.retain_until->value == retain_until);

    const auto after = snapshot();
    REQUIRE(unchanged(committed, after));
    REQUIRE(after.pending == "0");
    REQUIRE(after.task_state == "terminal");
    REQUIRE(after.inbox_state == "cancelled");
}

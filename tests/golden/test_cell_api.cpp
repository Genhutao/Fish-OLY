// OLY · Cell N1 HTTP surface: scope gates, JSON mapping, status semantics and the
// blocking-gateway offload path with a deterministic fake backend. PostgreSQL behavior is
// covered separately by [integration] tests; this case must run without a database.
#include <oly/api/cell_gateway.hpp>
#include <oly/api/server.hpp>
#include <oly/core/ulid.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/json.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <atomic>
#include <stdexcept>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace oly;

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
using tcp = net::ip::tcp;

class FakeCellGateway final : public api::CellGateway {
public:
    std::atomic<bool> deny_reads{false};
    std::atomic<bool> throw_reads{false};
    std::atomic<std::uint64_t> write_permissions{0};
    std::atomic<bool> unknown_next_write{false};
    std::atomic<bool> replay_next_write{false};
    std::atomic<std::size_t> oversized_history_reads{0};
    std::atomic<std::size_t> expanded_history_reads{0};

    api::CellCreateOutcome create_stream(const api::CellCreateRequest& request) override {
        const std::lock_guard lock(mu_);
        const cell::StreamId stream = request.stream.value_or(
            cell::StreamId::from_bytes(UlidFactory{}.next().bytes()));
        const auto key = cell::StreamKey{request.tenant, stream};
        if (auto it = receipts_.find(command_key(key, request.creator, "stream.genesis",
                                                 request.command));
            it != receipts_.end()) {
            if (it->second.state == cell::CommandState::committed) {
                api::CellCreated replayed;
                replayed.stream = key;
                replayed.version = it->second.result_version.value_or(
                    cell::StreamVersion{cell::Sequence{0}, cell::Revision{0},
                                        cell::Revision{0}, cell::Revision{0}});
                replayed.receipt = it->second;
                replayed.evidence = evidence();
                replayed.replayed = true;
                return replayed;
            }
        }
        cell::Receipt receipt;
        receipt.identity = identity(key, request.creator, "stream.genesis", request.command);
        receipt.state = cell::CommandState::committed;
        receipt.accepted_at = cell::UnixMillis{1000};
        receipt.terminal_at = cell::UnixMillis{1000};
        receipt.retain_until = cell::UnixMillis{100000};
        receipt.result_code = "ok";
        receipt.result_version = cell::StreamVersion{cell::Sequence{1}, cell::Revision{1},
                                                     cell::Revision{0}, cell::Revision{1}};
        receipts_[command_key(key, request.creator, "stream.genesis", request.command)] = receipt;
        cell::Fact genesis;
        genesis.stream = key;
        genesis.sequence = cell::Sequence{1};
        genesis.data.event = EventId::from_bytes(UlidFactory{}.next().bytes());
        genesis.data.kind = request.genesis_kind;
        genesis.data.payload = request.genesis_payload;
        facts_[key].push_back(std::move(genesis));
        api::CellCreated created;
        created.stream = key;
        created.version = *receipt.result_version;
        created.receipt = receipt;
        created.evidence = evidence();
        return created;
    }

    void reject_next_append(Error reason) {
        const std::lock_guard lock(mu_);
        append_rejection_ = std::move(reason);
    }

    api::CellAppendOutcome append_message(const api::CellAppendRequest& request) override {
        const std::lock_guard lock(mu_);
        if (auto reason = std::exchange(append_rejection_, std::nullopt)) {
            return cell::NotCommitted{std::move(*reason)};
        }
        write_permissions.store(request.required_permissions);
        const auto key = command_key(request.stream, request.sender, request.action,
                                     request.command);
        if (auto it = receipts_.find(key); it != receipts_.end()) {
            if (it->second.result != request.payload)
                return cell::NotCommitted{err("cell.identity_conflict")};
            api::CellAppended replayed;
            replayed.receipt = it->second;
            replayed.version = it->second.result_version.value_or(
                cell::StreamVersion{cell::Sequence{0}, cell::Revision{0},
                                    cell::Revision{0}, cell::Revision{0}});
            replayed.evidence = evidence();
            replayed.replayed = true;
            return replayed;
        }
        cell::Fact fact;
        fact.stream = request.stream;
        fact.sequence = cell::Sequence{static_cast<std::int64_t>(facts_[request.stream].size()) + 1};
        fact.data.event = EventId::from_bytes(UlidFactory{}.next().bytes());
        fact.data.kind = request.kind;
        fact.data.payload = request.payload;
        facts_[request.stream].push_back(fact);
        const auto version = cell::StreamVersion{fact.sequence, cell::Revision{1},
                                                 cell::Revision{0}, cell::Revision{1}};
        cell::Receipt receipt;
        receipt.identity = identity(request.stream, request.sender, request.action,
                                    request.command);
        receipt.state = cell::CommandState::committed;
        receipt.accepted_at = cell::UnixMillis{1000};
        receipt.terminal_at = cell::UnixMillis{1000};
        receipt.retain_until = cell::UnixMillis{100000};
        receipt.result_code = "ok";
        receipt.result = request.payload;
        receipt.result_version = version;
        receipts_[key] = receipt;
        api::CellAppended appended;
        appended.receipt = receipt;
        appended.version = version;
        appended.evidence = evidence();
        // Model a lost COMMIT acknowledgement after persisting the fact/receipt,
        // or a first successful commit that reused an admitted inbox entry.
        if (unknown_next_write.exchange(false)) {
            return cell::UnknownCommit{receipt.identity.key, err("cell.commit_unknown")};
        }
        appended.replayed = replay_next_write.exchange(false);
        return appended;
    }

    api::CellAppendOutcome change_member(const api::CellChangeMemberRequest& request) override {
        const std::lock_guard lock(mu_);
        if (request.command.is_nil() || request.member.is_nil())
            return cell::NotCommitted{err("cell.invalid_command")};
        std::vector<std::byte> canonical;
        const std::string text = request.member.str() + "|" + std::to_string(request.permissions);
        canonical.reserve(text.size());
        for (const char c : text) canonical.push_back(static_cast<std::byte>(c));
        const auto key = command_key(request.stream, request.actor, "member.change",
                                     request.command);
        if (auto it = receipts_.find(key); it != receipts_.end()) {
            if (it->second.result != canonical)
                return cell::NotCommitted{err("cell.identity_conflict")};
            api::CellAppended replayed;
            replayed.receipt = it->second;
            replayed.version = it->second.result_version.value_or(
                cell::StreamVersion{cell::Sequence{0}, cell::Revision{0},
                                    cell::Revision{0}, cell::Revision{0}});
            replayed.evidence = evidence();
            replayed.replayed = true;
            return replayed;
        }
        cell::Fact fact;
        fact.stream = request.stream;
        fact.sequence = cell::Sequence{static_cast<std::int64_t>(facts_[request.stream].size()) + 1};
        fact.data.event = EventId::from_bytes(UlidFactory{}.next().bytes());
        fact.data.kind = "member.changed";
        fact.data.payload = canonical;
        facts_[request.stream].push_back(fact);
        const auto version = cell::StreamVersion{fact.sequence, cell::Revision{1},
                                                 cell::Revision{2}, cell::Revision{1}};
        cell::Receipt receipt;
        receipt.identity = identity(request.stream, request.actor, "member.change",
                                    request.command);
        receipt.state = cell::CommandState::committed;
        receipt.accepted_at = cell::UnixMillis{1000};
        receipt.terminal_at = cell::UnixMillis{1000};
        receipt.retain_until = cell::UnixMillis{100000};
        receipt.result_code = "ok";
        receipt.result = canonical;
        receipt.result_version = version;
        receipts_[key] = receipt;
        api::CellAppended appended;
        appended.receipt = receipt;
        appended.version = version;
        appended.evidence = evidence();
        // Model a lost COMMIT acknowledgement after persisting the fact/receipt,
        // or a first successful commit that reused an admitted inbox entry.
        if (unknown_next_write.exchange(false)) {
            return cell::UnknownCommit{receipt.identity.key, err("cell.commit_unknown")};
        }
        appended.replayed = replay_next_write.exchange(false);
        return appended;
    }

    Result<api::CellAuthority> authority(const cell::StreamKey& stream,
                                         PrincipalId reader,
                                         std::uint64_t permissions) override {
        (void)reader;
        if (permissions == 0) return unexpected(err("cell.permission_denied"));
        api::CellAuthority read;
        read.snapshot.owner = {cell::partition_for(stream), cell::CellId{}, cell::OwnerEpoch{1},
                               cell::PartitionPhase::active};
        read.snapshot.version = {cell::Sequence{2}, cell::Revision{1}, cell::Revision{0},
                                 cell::Revision{1}};
        read.snapshot.lifecycle = cell::Lifecycle::active;
        read.snapshot.permissions = permissions;
        read.evidence = evidence();
        return read;
    }

    Result<cell::HistoryPage> history(const cell::HistoryPageRequest& request) override {
        if (throw_reads.load()) throw std::runtime_error("fake history failure");
        if (deny_reads.load()) return unexpected(err("cell.permission_denied"));
        const std::lock_guard lock(mu_);
        cell::HistoryPage page;
        const auto& facts = facts_[request.stream];
        page.upper_bound = request.through.value_or(
            cell::Sequence{static_cast<std::int64_t>(facts.size())});
        page.scanned_through = request.after;
        if (request.max_bytes > 256 * 1024) expanded_history_reads.fetch_add(1);
        std::size_t bytes = 0;
        for (const auto& fact : facts) {
            if (fact.sequence.value <= request.after.value ||
                fact.sequence.value > page.upper_bound.value) continue;
            if (page.facts.size() == request.max_events) { page.more = true; break; }
            const auto cost = fact.data.payload.size() + fact.data.kind.size() + 128;
            if (page.facts.empty() && cost > request.max_bytes) {
                oversized_history_reads.fetch_add(1);
                return unexpected(err("cell.history_item_too_large"));
            }
            if (cost > request.max_bytes - bytes) { page.more = true; break; }
            bytes += cost;
            page.facts.push_back(fact);
            page.scanned_through = fact.sequence;
        }
        page.evidence = evidence();
        return page;
    }

    Result<cell::ReceiptLookup> lookup(const cell::CommandIdentity& identity,
                                       PrincipalId reader) override {
        const std::lock_guard lock(mu_);
        if (reader.is_nil()) return unexpected(err("cell.permission_denied"));
        const auto key = command_key(identity.key.resource, identity.key.principal,
                                     identity.key.action, identity.key.command);
        cell::ReceiptLookup out;
        if (auto it = receipts_.find(key); it != receipts_.end()) {
            out.observation = cell::ReceiptObservation::found;
            out.receipt = it->second;
            out.evidence = evidence();
        } else {
            out.observation = cell::ReceiptObservation::absent;
        }
        return out;
    }

private:
    static std::string command_key(const cell::StreamKey& stream, const PrincipalId principal,
                                   const std::string& action, const CommandId command) {
        return stream.tenant.str() + "/" + stream.stream.str() + "/" + principal.str() + "/" +
               action + "/" + command.str();
    }

    static cell::CommandIdentity identity(const cell::StreamKey& stream,
                                          const PrincipalId principal, const std::string& action,
                                          const CommandId command) {
        cell::CommandIdentity out;
        out.format = cell::command_identity_version;
        out.key.resource = stream;
        out.key.principal = principal;
        out.key.action = action;
        out.key.command = command;
        out.issuer_generation = cell::Generation{1};
        out.issued_at = cell::UnixMillis{900};
        out.admission_until = cell::UnixMillis{2000};
        out.authentication = ContentId::from_bytes([] {
            std::array<std::byte, 32> bytes{};
            bytes.fill(std::byte{0x5a});
            return bytes;
        }());
        return out;
    }

    static cell::CommitEvidence evidence() {
        return {cell::Durability::local_flush, "fake-instance", cell::Generation{1}, "0/1"};
    }

    std::mutex mu_;
    std::optional<Error> append_rejection_;
    std::map<std::string, cell::Receipt> receipts_;
    std::map<cell::StreamKey, std::vector<cell::Fact>> facts_;
};

http::response<http::string_body> http_call(const uint16_t port, const http::verb method,
                                            const std::string& target,
                                            const std::string& body = {},
                                            const std::vector<std::pair<std::string, std::string>>& hdrs = {}) {
    net::io_context ioc;
    tcp::socket sock{ioc};
    sock.connect({net::ip::make_address("127.0.0.1"), port});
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
    return res;
}

bj::object parse_body(const http::response<http::string_body>& res) {
    return bj::parse(res.body()).as_object();
}

struct WsClient {
    net::io_context ioc;
    beast::websocket::stream<tcp::socket> ws{ioc};

    void connect(const uint16_t port, const std::string& token) {
        ws.next_layer().connect({net::ip::make_address("127.0.0.1"), port});
        ws.set_option(beast::websocket::stream_base::decorator(
            [&](http::request<http::empty_body>& req) {
                req.set(http::field::authorization, "Bearer " + token);
            }));
        ws.handshake("127.0.0.1", "/v1/stream");
    }

    void send(const std::string& frame) { ws.write(net::buffer(frame)); }

    std::string read_frame(const int timeout_ms = 3000) {
        std::optional<std::string> out;
        auto bufp = std::make_shared<beast::flat_buffer>();
        net::steady_timer timer{ioc};
        timer.expires_after(std::chrono::milliseconds(timeout_ms));
        ws.async_read(*bufp, [&](boost::system::error_code ec, std::size_t) {
            if (!ec) out = beast::buffers_to_string(bufp->data());
            timer.cancel();
        });
        timer.async_wait([&](boost::system::error_code ec) {
            if (!ec) {
                boost::system::error_code cec;
                ws.next_layer().cancel(cec);
            }
        });
        ioc.run();
        ioc.restart();
        return out.value_or(std::string{});
    }

    bj::object read() {
        const std::string text = read_frame();
        REQUIRE_FALSE(text.empty());
        return bj::parse(text).as_object();
    }

    // Close the TCP layer before Server::stop so the server's WS coroutine can finish
    // while its Impl and IO executors are still alive.
    void disconnect() {
        boost::system::error_code ec;
        ws.next_layer().close(ec);
    }
};

} // namespace

TEST_CASE("Cell HTTP: scope gates, create/append/history/receipt mapping", "[golden][api][cell]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-cell-api-" + UlidFactory{}.next().str());
    const auto principal = PrincipalId::from_bytes(UlidFactory{}.next().bytes());
    const auto tenant = cell::TenantId::from_bytes(UlidFactory{}.next().bytes());
    const auto owner_cell = cell::CellId::from_bytes(UlidFactory{}.next().bytes());
    const auto stream = cell::StreamId::from_bytes(UlidFactory{}.next().bytes());
    const auto command = CommandId::from_bytes(UlidFactory{}.next().bytes());
    const auto append_command = CommandId::from_bytes(UlidFactory{}.next().bytes());

    auto gateway = std::make_shared<FakeCellGateway>();
    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.cell.gateway = gateway;
    cfg.cell.tenant = tenant.str();
    cfg.cell.owner_cell = owner_cell.str();
    cfg.cell.owner_epoch = 1;
    cfg.cell.io_threads = 1;
    auto srv = api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& server = **srv;
    server.auth().register_service_token("tok-read", principal, api::kScopeRead);
    server.auth().register_service_token("tok-reply", principal, api::kScopeReply);
    server.auth().register_service_token("tok-admin", principal, api::kScopeAdmin);
    const auto port = server.start();
    REQUIRE(port.has_value());

    const auto create_body =
        std::string{"{\"stream\":\""} + stream.str() + "\",\"kind\":\"world.created\"," +
        "\"payload\":\"genesis\",\"command\":\"" + command.str() + "\"}";
    CHECK(http_call(*port, http::verb::post, "/v1/cell/streams", create_body).result_int() == 401);
    CHECK(http_call(*port, http::verb::post, "/v1/cell/streams", create_body,
                    {{"Authorization", "Bearer tok-read"}}).result_int() == 403);
    const auto created = http_call(*port, http::verb::post, "/v1/cell/streams", create_body,
                                   {{"Authorization", "Bearer tok-admin"}});
    REQUIRE(created.result_int() == 201);
    const auto created_body = parse_body(created);
    CHECK(created_body.at("state").as_string() == "committed");
    CHECK(created_body.at("tenant").as_string() == tenant.str());
    CHECK(created_body.at("stream").as_string() == stream.str());
    CHECK(created_body.at("receipt").at("command").as_string() == command.str());

    const auto replay = http_call(*port, http::verb::post, "/v1/cell/streams", create_body,
                                  {{"Authorization", "Bearer tok-admin"}});
    CHECK(replay.result_int() == 200);
    CHECK(parse_body(replay).at("replayed").as_bool());

    const std::string messages_path = "/v1/cell/streams/" + stream.str() + "/messages";
    const auto append_body =
        std::string{"{\"text\":\"hello\",\"command\":\""} + append_command.str() + "\"}";
    CHECK(http_call(*port, http::verb::post, messages_path, append_body,
                    {{"Authorization", "Bearer tok-read"}}).result_int() == 403);
    const auto appended = http_call(*port, http::verb::post, messages_path, append_body,
                                    {{"Authorization", "Bearer tok-reply"}});
    REQUIRE(appended.result_int() == 200);
    CHECK(parse_body(appended).at("state").as_string() == "committed");

    // WS resume: replay -> sync, then a confirmed HTTP append fans out live.
    WsClient ws;
    ws.connect(*port, "tok-read");
    ws.send("{\"op\":\"subscribe_cell\",\"tenant\":\"" + tenant.str() + "\",\"stream\":\"" +
            stream.str() + "\",\"since\":0}");
    const auto replay_frame = ws.read();
    CHECK(replay_frame.at("op").as_string() == "event");
    CHECK(replay_frame.at("seq").as_int64() == 1);
    CHECK(ws.read().at("seq").as_int64() == 2);
    const auto sync_frame = ws.read();
    CHECK(sync_frame.at("op").as_string() == "sync");
    CHECK(sync_frame.at("to_seq").as_int64() == 2);
    const auto ws_command = CommandId::from_bytes(UlidFactory{}.next().bytes());
    const auto second = http_call(
        *port, http::verb::post, messages_path,
        std::string{"{\"text\":\"second\",\"command\":\""} + ws_command.str() + "\"}",
        {{"Authorization", "Bearer tok-reply"}});
    REQUIRE(second.result_int() == 200);
    const auto live_frame = ws.read();
    CHECK(live_frame.at("op").as_string() == "event");
    CHECK(live_frame.at("seq").as_int64() == 3);
    CHECK(live_frame.at("payload_hex").as_string() == "7365636f6e64");

    const std::string history_path = "/v1/cell/streams/" + stream.str() + "/history?max_events=4";
    const auto history = http_call(*port, http::verb::get, history_path, {},
                                   {{"Authorization", "Bearer tok-read"}});
    REQUIRE(history.result_int() == 200);
    const auto history_body = parse_body(history);
    CHECK(history_body.at("facts").as_array().size() == 3);
    CHECK(history_body.at("facts").as_array()[2].at("event") == live_frame.at("event"));
    CHECK(history_body.at("facts").as_array()[2].at("payload_hex").as_string() == "7365636f6e64");

    // A client-supplied permission mask may add requirements, never remove the write bit.
    CHECK(http_call(*port, http::verb::post, messages_path,
                    "{\"text\":\"mask\",\"required_permissions\":1}",
                    {{"Authorization", "Bearer tok-reply"}}).result_int() == 200);
    CHECK(gateway->write_permissions.load() == 3);
    CHECK(ws.read().at("seq").as_int64() == 4);
    CHECK(http_call(*port, http::verb::post, messages_path,
                    "{\"required_permissions\":0}",
                    {{"Authorization", "Bearer tok-reply"}}).result_int() == 400);
    CHECK(http_call(*port, http::verb::post, messages_path,
                    "{\"text\":\"changed\",\"command\":\"" + append_command.str() + "\"}",
                    {{"Authorization", "Bearer tok-reply"}}).result_int() == 409);

    // Replacing a subscription emits a single sync; subsequent facts arrive once.
    ws.send("{\"op\":\"subscribe_cell\",\"tenant\":\"" + tenant.str() + "\",\"stream\":\"" +
            stream.str() + "\",\"since\":4}");
    CHECK(ws.read().at("op").as_string() == "sync");
    gateway->deny_reads.store(true);
    CHECK(http_call(*port, http::verb::post, messages_path,
                    "{\"text\":\"after revoke\",\"command\":\"" + UlidFactory{}.next().str() + "\"}",
                    {{"Authorization", "Bearer tok-reply"}}).result_int() == 200);
    const auto denied = ws.read();
    CHECK(denied.at("op").as_string() == "error");
    CHECK(denied.at("code").as_string() == "cell.permission_denied");
    gateway->deny_reads.store(false);
    gateway->throw_reads.store(true);
    const auto unavailable = http_call(*port, http::verb::get, history_path, {},
                                       {{"Authorization", "Bearer tok-read"}});
    CHECK(unavailable.result_int() == 503);
    CHECK(unavailable.body().find("cell_unavailable") != std::string::npos);
    gateway->throw_reads.store(false);

    const auto roundtrip = http_call(*port, http::verb::post, "/v1/cell/receipts",
                                     bj::serialize(parse_body(appended).at("receipt")),
                                     {{"Authorization", "Bearer tok-read"}});
    CHECK(roundtrip.result_int() == 200);
    CHECK(parse_body(appended).at("receipt").at("format").as_int64() ==
          cell::command_identity_version);

    // Members require platform admin scope; the gateway still checks the Cell manage bit.
    const std::string members_path = "/v1/cell/streams/" + stream.str() + "/members";
    const auto member = PrincipalId::from_bytes(UlidFactory{}.next().bytes());
    const auto member_command = CommandId::from_bytes(UlidFactory{}.next().bytes());
    const std::string member_body = bj::serialize(bj::object{
        {"member", member.str()}, {"permissions", 3}, {"command", member_command.str()}});
    CHECK(http_call(*port, http::verb::post, members_path, member_body,
                    {{"Authorization", "Bearer tok-read"}}).result_int() == 403);
    CHECK(http_call(*port, http::verb::post, members_path, member_body,
                    {{"Authorization", "Bearer tok-reply"}}).result_int() == 403);
    CHECK(http_call(*port, http::verb::post, members_path,
                    bj::serialize(bj::object{{"member", member.str()}, {"permissions", 3}}),
                    {{"Authorization", "Bearer tok-admin"}}).result_int() == 400);
    CHECK(http_call(*port, http::verb::post, members_path,
                    bj::serialize(bj::object{{"member", member.str()},
                                             {"permissions", -1},
                                             {"command", member_command.str()}}),
                    {{"Authorization", "Bearer tok-admin"}}).result_int() == 400);
    CHECK(http_call(*port, http::verb::post, members_path,
                    bj::serialize(bj::object{{"permissions", 3},
                                             {"command", member_command.str()}}),
                    {{"Authorization", "Bearer tok-admin"}}).result_int() == 400);
    const auto changed = http_call(*port, http::verb::post, members_path, member_body,
                                   {{"Authorization", "Bearer tok-admin"}});
    REQUIRE(changed.result_int() == 200);
    const auto changed_body = parse_body(changed);
    CHECK(changed_body.at("state").as_string() == "committed");
    CHECK(changed_body.at("tenant").as_string() == tenant.str());
    CHECK(changed_body.at("stream").as_string() == stream.str());
    CHECK(changed_body.at("receipt").at("action").as_string() == "member.change");
    CHECK(changed_body.at("receipt").at("command").as_string() == member_command.str());
    CHECK(changed_body.at("version").at("head").as_int64() == 6);
    CHECK(parse_body(http_call(*port, http::verb::post, members_path, member_body,
                               {{"Authorization", "Bearer tok-admin"}})).at("replayed")
              .as_bool());
    CHECK(http_call(*port, http::verb::post, members_path,
                    bj::serialize(bj::object{{"member", member.str()},
                                             {"permissions", 1},
                                             {"command", member_command.str()}}),
                    {{"Authorization", "Bearer tok-admin"}}).result_int() == 409);

    const auto receipt_body = std::string{"{\"stream\":\""} + stream.str() +
        "\",\"principal\":\"" + principal.str() + "\",\"action\":\"message.send\"," +
        "\"command\":\"" + append_command.str() + "\",\"issuer_generation\":1," +
        "\"issued_at_ms\":900,\"admission_until_ms\":2000," +
        "\"authentication_hex\":\"" + std::string(64, '0') + "\"}";
    const auto receipt = http_call(*port, http::verb::post, "/v1/cell/receipts", receipt_body,
                                   {{"Authorization", "Bearer tok-read"}});
    REQUIRE(receipt.result_int() == 200);
    CHECK(parse_body(receipt).at("state").as_string() == "found");
    CHECK(http_call(*port, http::verb::get, "/v1/cell/nope", {},
                    {{"Authorization", "Bearer tok-read"}}).result_int() == 404);

    SECTION("Only exhausted admission quota rate-limits Cell writes") {
        const auto check_rejection = [&](const std::string& code, unsigned status) {
            CAPTURE(code);
            gateway->reject_next_append(err(code));
            const auto body = bj::serialize(bj::object{{"text", "quota check"},
                                                       {"command", UlidFactory{}.next().str()}});
            const auto response = http_call(*port, http::verb::post, messages_path, body,
                                            {{"Authorization", "Bearer tok-reply"}});
            REQUIRE(response.result_int() == status);
            const auto rejected = parse_body(response);
            CHECK(rejected.at("error").at("code").as_string() == code);
            CHECK_FALSE(rejected.contains("reconciliation_required"));
            CHECK_FALSE(rejected.contains("receipt"));
        };
        check_rejection("cell.admission_quota_exhausted", 429);
        check_rejection("cell.admission_quota_missing", 503);
        check_rejection("cell.quota_exhausted", 503);
    }

    SECTION("Confirmed replays notify subscribed readers without duplicate events") {
        const bool member_write = GENERATE(false, true);
        const bool unknown_first = GENERATE(false, true);
        CAPTURE(member_write, unknown_first);

        ws.send("{\"op\":\"subscribe_cell\",\"tenant\":\"" + tenant.str() + "\",\"stream\":\"" +
                stream.str() + "\",\"since\":6}");
        REQUIRE(ws.read().at("op").as_string() == "sync");
        const auto retry_command = UlidFactory{}.next().str();
        const auto body = bj::serialize(member_write
            ? bj::object{{"member", member.str()}, {"permissions", 1}, {"command", retry_command}}
            : bj::object{{"text", "recovered"}, {"command", retry_command}});
        const auto& path = member_write ? members_path : messages_path;
        const std::string authorization = member_write ? "Bearer tok-admin" : "Bearer tok-reply";
        gateway->unknown_next_write.store(unknown_first);
        gateway->replay_next_write.store(!unknown_first);
        auto response = http_call(*port, http::verb::post, path, body,
                                  {{"Authorization", authorization}});
        if (unknown_first) {
            REQUIRE(response.result_int() == 200);
            const auto unknown = parse_body(response);
            REQUIRE(unknown.at("state").as_string() == "unknown");
            CHECK(unknown.at("reconciliation_required").as_bool());
            CHECK(unknown.at("command").as_string() == retry_command);
            CHECK(unknown.at("reason").at("code").as_string() == "cell.commit_unknown");
            CHECK_FALSE(unknown.contains("error"));
            response = http_call(*port, http::verb::post, path, body,
                                 {{"Authorization", authorization}});
        }
        REQUIRE(response.result_int() == 200);
        REQUIRE(parse_body(response).at("replayed").as_bool());
        const auto recovered = ws.read();
        REQUIRE(recovered.at("op").as_string() == "event");
        CHECK(recovered.at("seq").as_int64() == 7);
        CHECK(recovered.at("kind").as_string() ==
              (member_write ? "member.changed" : "message.sent"));

        // Another successful replay wakes history again; the next event must still
        // be the newly appended sentinel, rather than a duplicate of sequence 7.
        REQUIRE(http_call(*port, http::verb::post, path, body,
                          {{"Authorization", authorization}}).result_int() == 200);
        REQUIRE(http_call(*port, http::verb::post, messages_path,
                          bj::serialize(bj::object{{"text", "sentinel"},
                                                  {"command", UlidFactory{}.next().str()}}),
                          {{"Authorization", "Bearer tok-reply"}}).result_int() == 200);
        const auto sentinel = ws.read();
        REQUIRE(sentinel.at("op").as_string() == "event");
        CHECK(sentinel.at("seq").as_int64() == 8);
        CHECK(sentinel.at("payload_hex").as_string() == "73656e74696e656c");
    }

    SECTION("WS retries oversized history items during live delivery and replay") {
        ws.send("{\"op\":\"subscribe_cell\",\"tenant\":\"" + tenant.str() + "\",\"stream\":\"" +
                stream.str() + "\",\"since\":6}");
        REQUIRE(ws.read().at("op").as_string() == "sync");
        const std::string payload(300 * 1024, 'x');
        REQUIRE(http_call(*port, http::verb::post, messages_path,
                          bj::serialize(bj::object{{"text", payload},
                                                  {"command", UlidFactory{}.next().str()}}),
                          {{"Authorization", "Bearer tok-reply"}}).result_int() == 200);
        const auto live = ws.read();
        REQUIRE(live.at("op").as_string() == "event");
        CHECK(live.at("seq").as_int64() == 7);
        const auto& hex = live.at("payload_hex").as_string();
        REQUIRE(hex.size() == payload.size() * 2);
        for (std::size_t i = 0; i < hex.size(); i += 2) {
            if (hex[i] != '7' || hex[i + 1] != '8') {
                FAIL("300 KiB payload was corrupted");
            }
        }
        CHECK(gateway->oversized_history_reads.load() == 1);
        CHECK(gateway->expanded_history_reads.load() == 1);

        ws.send("{\"op\":\"subscribe_cell\",\"tenant\":\"" + tenant.str() + "\",\"stream\":\"" +
                stream.str() + "\",\"since\":6}");
        const auto replayed_large = ws.read();
        REQUIRE(replayed_large.at("op").as_string() == "event");
        CHECK(replayed_large.at("seq").as_int64() == 7);
        CHECK(replayed_large.at("payload_hex") == live.at("payload_hex"));
        CHECK(ws.read().at("to_seq").as_int64() == 7);
        CHECK(gateway->oversized_history_reads.load() == 2);
        CHECK(gateway->expanded_history_reads.load() == 2);
        REQUIRE(http_call(*port, http::verb::post, messages_path,
                          bj::serialize(bj::object{{"text", "after large"},
                                                  {"command", UlidFactory{}.next().str()}}),
                          {{"Authorization", "Bearer tok-reply"}}).result_int() == 200);
        CHECK(ws.read().at("seq").as_int64() == 8);
        CHECK(gateway->expanded_history_reads.load() == 2);
    }

    ws.disconnect();
    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

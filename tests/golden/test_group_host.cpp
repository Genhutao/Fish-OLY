// P0-4 S2：分组会话段（每分片一个 SharedJournal）的宿主层端到端。
// 验证：批量 genesis 每分片一次同步、在线建流走 writer lane、重启按分片发现并
// 从 session.created 重建注册表、消息链跨重启连续。身份域持久化仍属 P1-7，
// 本用例重启时只重建会话域。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/exec/writer_lane.hpp>
#include <oly/logdb/group_segment_log.hpp>
#include <oly/session/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr std::size_t kShards = 2;
constexpr std::size_t kSessions = 16;

struct TempGroupRoot {
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                ("oly-group-host-" + UlidFactory{}.next().str());
    TempGroupRoot() { std::filesystem::create_directories(dir); }
    ~TempGroupRoot() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

domain::PrincipalId pid_of(const std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

void add_principals(domain::DomainRegistry& reg) {
    domain::Principal root;
    root.id = root.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(root).has_value());
    domain::Principal alice;
    alice.id = alice.owner = pid_of(kAlice);
    alice.kind = domain::PrincipalKind::Persona;
    REQUIRE(reg.add_principal(alice).has_value());
    REQUIRE(reg.add_persona(alice.id, root.id,
                            domain::CardBody{"苍月千鹤", "锚", ""}).has_value());
}

domain::Session make_session(const SessionId id) {
    domain::Session s;
    s.id = id;
    s.owner = pid_of(kRoot);
    s.canon = "分组段庭院。";
    s.members.push_back({pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back({pid_of(kAlice), domain::SessionRole::Member, 0});
    return s;
}

std::vector<std::shared_ptr<logdb::GroupSegmentLog>> open_journals(
    const std::filesystem::path& root, const bool require_existing) {
    std::vector<std::shared_ptr<logdb::GroupSegmentLog>> out;
    out.reserve(kShards);
    for (std::size_t i = 0; i < kShards; ++i) {
        logdb::GroupSegmentLog::Options opt;
        opt.shard_index = static_cast<std::uint32_t>(i);
        opt.journal_count = static_cast<std::uint32_t>(kShards);
        opt.require_existing = require_existing;
        const auto path = root / ("shard-" + std::to_string(i)) / "session.wal";
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        REQUIRE_FALSE(ec);
        auto opened = logdb::GroupSegmentLog::open(path, opt);
        REQUIRE(opened.has_value());
        out.push_back(std::shared_ptr<logdb::GroupSegmentLog>(std::move(*opened)));
    }
    return out;
}

session::Host::Deps host_deps(exec::LoopPool& pool, domain::DomainRegistry& reg,
                              const std::filesystem::path& root,
                              std::vector<std::shared_ptr<logdb::GroupSegmentLog>> journals,
                              exec::WriterSink& writer) {
    // Live snapshot source: restart discovery rebuilds sessions after Host construction,
    // so a one-shot copy would miss their ACL/member state.
    session::Host::Deps d{pool, reg,
                          [&reg] {
                              return std::make_shared<const domain::IdentitySnapshot>(
                                  reg.identity_snapshot(1));
                          },
                          10, root / "seg", root / "snap"};
    d.writer = &writer;
    d.group_session_journals = std::move(journals);
    return d;
}

void post_message(session::Host& host, const SessionId sid, const std::string& text) {
    static auto ulids = UlidFactory{};
    session::Command c;
    c.id = CommandId::from_bytes(ulids.next().bytes());
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::SendMessage;
    c.text = text;
    REQUIRE(host.post(sid, c));
}

bool wait_resident(session::Host& host, const SessionId sid) {
    for (int i = 0; i < 300; ++i) {
        if (host.resident(sid)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

}   // namespace

TEST_CASE("group session host batches genesis, serves live create and recovers after restart",
          "[golden][group][host]") {
    const TempGroupRoot temp;
    std::vector<SessionId> sids;
    sids.reserve(kSessions);
    SessionId fresh;
    {
        domain::DomainRegistry reg;
        add_principals(reg);
        auto ulids = UlidFactory([] {
            static uint64_t ms = 1'700'000'000'000ull;
            return ms++;
        });
        for (std::size_t i = 0; i < kSessions; ++i) {
            const auto id = SessionId::from_bytes(ulids.next().bytes());
            REQUIRE(reg.create_session(make_session(id)).has_value());
            sids.push_back(id);
        }
        // Pre-registered but excluded from batch genesis: exercises the live
        // writer-lane creation path once the owner pool is running.
        fresh = SessionId::from_bytes(ulids.next().bytes());
        REQUIRE(reg.create_session(make_session(fresh)).has_value());

        auto pool = exec::LoopPool::create(kShards);
        REQUIRE(pool.has_value());
        auto journals = open_journals(temp.dir, /*require_existing=*/false);
        std::vector<std::uint64_t> before;
        for (const auto& j : journals) before.push_back(j->sync_attempts());
        {
            exec::WriterPool writer;
            auto hd = host_deps(*pool, reg, temp.dir, journals, writer);
            auto host = session::Host::create(std::move(hd));
            REQUIRE(host.has_value());
            const auto batch = host->open_sessions_batch(sids, 0);
            REQUIRE(batch.has_value());
            // One commit per shard: the whole chunk fits the 8 MiB group bound.
            for (std::size_t i = 0; i < journals.size(); ++i) {
                CHECK(journals[i]->sync_attempts() - before[i] == 1);
            }
            std::size_t stored = 0;
            for (const auto& journal : journals) {
                for (const auto sid : sids) {
                    if (journal->contains(
                            events::StreamRef{events::StreamKind::Session, sid.bytes()})) {
                        ++stored;
                    }
                }
            }
            CHECK(stored == kSessions);
            REQUIRE(host->activate_shared_journal().has_value());
            host->start();
            post_message(*host, sids[0], "batch-one");
            REQUIRE(host->schedule_create_session(fresh));
            REQUIRE(wait_resident(*host, fresh));
            post_message(*host, fresh, "live-one");
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            host->stop();
        }
        // Host/writer must be gone before the journals can be reopened for recovery.
        journals.clear();
        const auto* first = reg.session(sids[0]);
        REQUIRE(first != nullptr);
        REQUIRE(first->messages.size() >= 1);
        REQUIRE(first->messages.front().text == "batch-one");
        const auto* live = reg.session(fresh);
        REQUIRE(live != nullptr);
        REQUIRE(live->messages.size() >= 1);
        REQUIRE(live->messages.front().text == "live-one");
    }

    // Restart with principals only: every session must be rebuilt from its genesis.
    domain::DomainRegistry reg2;
    add_principals(reg2);
    auto pool2 = exec::LoopPool::create(kShards);
    REQUIRE(pool2.has_value());
    auto journals2 = open_journals(temp.dir, /*require_existing=*/true);
    {
        exec::WriterPool writer;
        auto hd = host_deps(*pool2, reg2, temp.dir, journals2, writer);
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        const auto recovered = host->recover_shared_sessions();
        REQUIRE(recovered.has_value());
        CHECK(*recovered == kSessions + 1);
        REQUIRE(host->activate_shared_journal().has_value());
        host->start();
        REQUIRE(reg2.session(sids[0]) != nullptr);
        const auto replayed = reg2.session(sids[0])->messages.size();
        CHECK(replayed >= 1);
        CHECK(reg2.session(sids[0])->messages.front().text == "batch-one");
        CHECK(reg2.session(fresh) != nullptr);
        CHECK(reg2.session(fresh)->messages.size() >= 1);
        post_message(*host, sids[0], "after-restart");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        host->stop();
        REQUIRE(reg2.session(sids[0])->messages.size() > replayed);
        CHECK(reg2.session(sids[0])->messages.back().text == "after-restart");
    }
}

TEST_CASE("group session host retries a partially committed batch without duplicate genesis",
          "[golden][group][host][bootstrap-retry]") {
    const TempGroupRoot temp;
    constexpr std::size_t kCount = 5;
    domain::DomainRegistry reg;
    add_principals(reg);
    auto ulids = UlidFactory([] {
        static uint64_t ms = 1'700'000'100'000ull;
        return ms++;
    });
    std::vector<SessionId> sids;
    for (std::size_t i = 0; i < kCount; ++i) {
        const auto id = SessionId::from_bytes(ulids.next().bytes());
        REQUIRE(reg.create_session(make_session(id)).has_value());
        sids.push_back(id);
    }

    const auto path = temp.dir / "shard-0" / "session.wal";
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    REQUIRE_FALSE(ec);
    logdb::GroupSegmentLog::Options opt;
    opt.shard_index = 0;
    opt.journal_count = 1;
    auto opened = logdb::GroupSegmentLog::open(path, opt);
    REQUIRE(opened.has_value());
    auto journal = std::shared_ptr<logdb::GroupSegmentLog>(std::move(*opened));

    auto pool = exec::LoopPool::create(1);
    REQUIRE(pool.has_value());
    exec::WriterPool writer;
    {
        auto hd = host_deps(*pool, reg, temp.dir, {journal}, writer);
        hd.bootstrap_chunk_override = 2;
        hd.bootstrap_fail_after_chunks = 1;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        const auto first = host->open_sessions_batch(sids, 0);
        REQUIRE_FALSE(first.has_value());
        CHECK(first.error().code == "session:injected-bootstrap-failure");
    }

    // Retry from scratch: the first chunk is already confirmed and must be skipped.
    {
        auto hd = host_deps(*pool, reg, temp.dir, {journal}, writer);
        hd.bootstrap_chunk_override = 2;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        REQUIRE(host->open_sessions_batch(sids, 0).has_value());
        CHECK(host->resident_sessions() == kCount);
        for (const auto sid : sids) {
            const auto stream = events::StreamRef{events::StreamKind::Session, sid.bytes()};
            REQUIRE(journal->contains(stream));
            auto bound = journal->bind_confirmed(stream);
            REQUIRE(bound.has_value());
            const auto history = (*bound)->read_range(0, 10);
            REQUIRE(history.has_value());
            CHECK(history->size() == 1);   // exactly one session.created
        }
    }
}

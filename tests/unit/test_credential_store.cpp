// 持久 API 凭据快照：严格解析、确定性输出、原子替换与失败关闭。
#include <oly/api/credential_store.hpp>
#include <oly/core/bytes.hpp>
#include <oly/core/ulid.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace oly;
using namespace oly::api;

struct TempDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("oly-credential-store-" + UlidFactory{}.next().str());
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

void write_text(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

Credential make_credential(const std::string_view principal, const TokenKind kind,
                           const std::uint32_t scopes, const std::uint64_t created,
                           const std::optional<std::uint64_t> expires = std::nullopt,
                           const std::optional<std::uint64_t> revoked = std::nullopt) {
    Credential c;
    c.principal = PrincipalId::from_string(principal).value();
    c.kind = kind;
    c.scopes = scopes;
    c.created_at_ms = created;
    c.expires_at_ms = expires;
    c.revoked_at_ms = revoked;
    return c;
}

}  // namespace

TEST_CASE("credential snapshot round trips digest metadata deterministically",
          "[api][auth][credentials]") {
    TempDir dir;
    const auto file = dir.path / "nested" / "credentials.v1.json";
    const auto user = make_credential("01ARZ3NDEKTSV4RRFFQ69G5FAV", TokenKind::User,
                                      kScopeAll, 1'000, 5'000);
    const auto service = make_credential("01ARZ3NDEKTSV4RRFFQ69G5FBW", TokenKind::Service,
                                         kScopeRead | kScopeReply, 2'000, std::nullopt,
                                         3'000);
    const CredentialRecord first{Auth::digest_of("tok-alpha"), user};
    const CredentialRecord second{Auth::digest_of("tok-beta"), service};

    auto saved = save_credential_file(file, {second, first});
    REQUIRE(saved.has_value());
    REQUIRE(std::filesystem::exists(file));
    REQUIRE(std::filesystem::is_regular_file(file));
    // No temporary siblings survive an atomic replace.
    std::size_t entries = 0;
    for (const auto& entry : std::filesystem::directory_iterator(file.parent_path())) {
        (void)entry;
        ++entries;
    }
    CHECK(entries == 1);

    const std::string text = read_text(file);
    CHECK(text.find("tok-alpha") == std::string::npos);
    CHECK(text.find("tok-beta") == std::string::npos);
    CHECK(text.find("\"token\"") == std::string::npos);
    CHECK(text.find("\"version\":1") != std::string::npos);

    auto loaded = load_credential_file(file);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->size() == 2);
    // Deterministic digest order regardless of input order.
    CHECK((*loaded)[0].digest < (*loaded)[1].digest);
    const auto index_of = [&](const std::string_view token) -> std::size_t {
        const auto digest = Auth::digest_of(token);
        for (std::size_t i = 0; i < loaded->size(); ++i) {
            if ((*loaded)[i].digest == digest) return i;
        }
        return loaded->size();
    };
    const auto alpha_index = index_of("tok-alpha");
    const auto beta_index = index_of("tok-beta");
    REQUIRE(alpha_index < loaded->size());
    REQUIRE(beta_index < loaded->size());
    const auto& alpha = (*loaded)[alpha_index];
    const auto& beta = (*loaded)[beta_index];
    CHECK(alpha.credential.principal == user.principal);
    CHECK(alpha.credential.kind == TokenKind::User);
    CHECK(alpha.credential.scopes == kScopeAll);
    CHECK(alpha.credential.created_at_ms == 1'000);
    CHECK(alpha.credential.expires_at_ms == std::optional<std::uint64_t>{5'000});
    CHECK_FALSE(alpha.credential.revoked_at_ms.has_value());
    CHECK(beta.credential.is_service());
    CHECK(beta.credential.scopes == (kScopeRead | kScopeReply));
    CHECK_FALSE(beta.credential.expires_at_ms.has_value());
    CHECK(beta.credential.revoked_at_ms == std::optional<std::uint64_t>{3'000});

    // Saving the loaded snapshot reproduces the same bytes (stable serialization).
    auto resaved = save_credential_file(file, *loaded);
    REQUIRE(resaved.has_value());
    CHECK(read_text(file) == text);

    // Missing file is a valid fresh store.
    auto missing = load_credential_file(dir.path / "absent.json");
    REQUIRE(missing.has_value());
    CHECK(missing->empty());

    // Saving an empty snapshot keeps a valid versioned file.
    auto empty = save_credential_file(dir.path / "empty.json", {});
    REQUIRE(empty.has_value());
    auto reloaded = load_credential_file(dir.path / "empty.json");
    REQUIRE(reloaded.has_value());
    CHECK(reloaded->empty());
}

TEST_CASE("credential snapshot rejects malformed, duplicate and oversized records",
          "[api][auth][credentials]") {
    TempDir dir;
    const auto file = dir.path / "credentials.v1.json";
    const auto digest = Auth::digest_of("tok-alpha").str();
    const auto bad_prefix = std::string{R"({"version":1,"credentials":[)"};
    const auto bad_suffix = std::string{"]}"};

    for (const auto& body :
         {std::string{"not json"},
          std::string{"[]"},
          std::string{R"({"credentials":[]})"},
          std::string{R"({"version":2,"credentials":[]})"},
          std::string{R"({"version":"1","credentials":[]})"},
          std::string{R"({"version":1})"},
          std::string{R"({"version":1,"credentials":{}})"}}) {
        write_text(file, body);
        auto loaded = load_credential_file(file);
        REQUIRE_FALSE(loaded.has_value());
        CHECK(loaded.error().code == "api.credentials_corrupt");
    }

    const auto record = [&](const std::string& fields) {
        return bad_prefix + fields + bad_suffix;
    };
    const std::string valid_fields =
        R"({"digest":")" + digest +
        R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"user","scopes":7,)"
        R"("created_at_ms":10,"expires_at_ms":null,"revoked_at_ms":null})";
    {
        write_text(file, record(valid_fields));
        auto loaded = load_credential_file(file);
        REQUIRE(loaded.has_value());
        CHECK(loaded->size() == 1);
    }
    const std::vector<std::string> corrupt =
        {record(R"({"principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})"),
         record(R"({"digest":"abc","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"user","scopes":7,"created_at_ms":10})"),
         record(R"({"digest":")" + digest + R"(","principal":"nope","kind":"user","scopes":7,"created_at_ms":10})"),
         record(R"({"digest":")" + digest + R"(","principal":"00000000000000000000000000","kind":"user","scopes":7,"created_at_ms":10})"),
         record(R"({"digest":")" + digest + R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"robot","scopes":7,"created_at_ms":10})"),
         record(R"({"digest":")" + digest + R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"service","scopes":0,"created_at_ms":10})"),
         record(R"({"digest":")" + digest + R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"service","scopes":8,"created_at_ms":10})"),
         record(R"({"digest":")" + digest + R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"user","scopes":1,"created_at_ms":10})"),
         record(R"({"digest":")" + digest + R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"user","scopes":7,"created_at_ms":10,"expires_at_ms":9})"),
         record(R"({"digest":")" + digest + R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"user","scopes":7,"created_at_ms":10,"revoked_at_ms":9})"),
         record(R"({"digest":")" + digest + R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"user","scopes":7,"created_at_ms":-1})"),
         record(R"({"digest":")" + digest + R"(","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","kind":"user","scopes":7,"created_at_ms":10,"expires_at_ms":"soon"})"),
         record(valid_fields + "," + valid_fields)};
    for (const auto& body : corrupt) {
        write_text(file, body);
        auto loaded = load_credential_file(file);
        REQUIRE_FALSE(loaded.has_value());
        CHECK(loaded.error().code == "api.credentials_corrupt");
    }

    // Non-regular path and oversized file fail with stable codes.
    auto directory = load_credential_file(dir.path);
    REQUIRE_FALSE(directory.has_value());
    CHECK(directory.error().code == "api.credentials_unreadable");

    const auto huge = dir.path / "huge.json";
    { std::ofstream(huge, std::ios::binary).close(); }
    std::filesystem::resize_file(huge, kMaxCredentialFileBytes + 1);
    auto oversized = load_credential_file(huge);
    REQUIRE_FALSE(oversized.has_value());
    CHECK(oversized.error().code == "api.credentials_too_large");
}

TEST_CASE("credential snapshot save fails closed without clobbering the target",
          "[api][auth][credentials]") {
    TempDir dir;
    auto empty_path = save_credential_file({}, {});
    REQUIRE_FALSE(empty_path.has_value());
    CHECK(empty_path.error().code == "api.credentials_write_failed");

    // Parent path is a regular file: directory creation fails, target untouched.
    const auto blocker = dir.path / "blocker";
    write_text(blocker, "keep");
    auto blocked = save_credential_file(blocker / "credentials.json", {});
    REQUIRE_FALSE(blocked.has_value());
    CHECK(blocked.error().code == "api.credentials_write_failed");
    CHECK(read_text(blocker) == "keep");

    // Duplicate digests are rejected before writing.
    const auto record = CredentialRecord{
        Auth::digest_of("tok-dup"),
        make_credential("01ARZ3NDEKTSV4RRFFQ69G5FAV", TokenKind::User, kScopeAll, 1)};
    const auto target = dir.path / "dup" / "credentials.json";
    auto duplicate = save_credential_file(target, {record, record});
    REQUIRE_FALSE(duplicate.has_value());
    CHECK(duplicate.error().code == "api.credentials_write_failed");
    CHECK_FALSE(std::filesystem::exists(target));

    // Existing valid file survives a failed replace (the failure happens before rename).
    auto created = save_credential_file(target, {record});
    REQUIRE(created.has_value());
    const auto before = read_text(target);
    std::vector<CredentialRecord> too_many(kMaxCredentialRecords + 1, record);
    auto rejected = save_credential_file(target, std::move(too_many));
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code == "api.credentials_write_failed");
    CHECK(read_text(target) == before);
}

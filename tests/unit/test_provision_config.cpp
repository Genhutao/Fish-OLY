#include <oly/app/provision_config.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace {
namespace provision = oly::app::provision;
namespace json = boost::json;

json::object fixture() {
    return json::parse(R"({
        "schema":1,
        "tenant":"00000000000000000000000001",
        "partition":17,
        "command":"00000000000000000000000002",
        "cell":"00000000000000000000000003",
        "epoch":1,
        "issuer":{"generation":1,"issue_from_ms":1000,"issue_until_ms":100000,
                  "max_window_ms":5000,"key_reference":"test/key","key_file":"issuer.hex"},
        "quotas":[{"principal":"00000000000000000000000004","unit":"tokens","limit_amount":100}]
    })").as_object();
}
json::object admission_fixture() {
    auto obj = fixture();
    obj["admission_accounts"] = json::array{
        json::object{{"principal", "00000000000000000000000004"}, {"max_pending", 0}},
        json::object{{"principal", "00000000000000000000000005"},
                     {"max_pending", std::numeric_limits<std::int64_t>::max()}}};
    return obj;
}
provision::Config parse(const json::object& obj) { return provision::parse_config(json::serialize(obj)); }
std::string encoded_fixture() { return json::serialize(fixture()); }

// Tests never open a DB or consult any DSN environment variable.
struct Files {
    std::filesystem::path directory;
    Files() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned i = 0; i < 100; ++i) {
            const auto candidate = std::filesystem::temp_directory_path() /
                ("oly-provision-config-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (std::filesystem::create_directory(candidate)) { directory = candidate; return; }
        }
        throw std::runtime_error("Unable to allocate provisioning test directory.");
    }
    ~Files() { std::error_code ignored; std::filesystem::remove_all(directory, ignored); }
    void write(const char* name, std::string_view contents) const {
        std::ofstream out(directory / name, std::ios::binary);
        out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!out) throw std::runtime_error("Unable to write provisioning test fixture.");
    }
};
} // namespace

TEST_CASE("provision schema maps explicit scope and issuer without generating material", "[unit][app][provision]") {
    const auto config = parse(fixture());
    const auto& request = config.request;
    REQUIRE(request.tenant.str() == "00000000000000000000000001");
    REQUIRE(request.partition.value == 17);
    REQUIRE(request.command.str() == "00000000000000000000000002");
    REQUIRE(request.cell.str() == "00000000000000000000000003");
    REQUIRE(request.epoch.value == 1);
    REQUIRE(request.signing_key.generation.value == 1);
    REQUIRE(request.signing_key.issue_from.value == 1000);
    REQUIRE(request.signing_key.issue_until.value == 100000);
    REQUIRE(request.signing_key.max_window_ms == 5000);
    REQUIRE(request.issuer_key_reference == "test/key");
    REQUIRE(config.key_file == std::filesystem::path("issuer.hex"));
    REQUIRE(request.quotas.size() == 1);
    REQUIRE(request.quotas[0].unit == "tokens");
    REQUIRE(request.quotas[0].limit_amount == 100);
}

TEST_CASE("provision rejects missing unknown inline secret and mistyped fields", "[unit][app][provision]") {
    for (const auto field : {"schema", "tenant", "partition", "command", "cell", "epoch", "issuer", "quotas"}) {
        auto obj = fixture(); obj.erase(field);
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    for (const auto field : {"generation", "issue_from_ms", "issue_until_ms", "max_window_ms", "key_reference", "key_file"}) {
        auto obj = fixture(); obj["issuer"].as_object().erase(field);
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    for (const auto field : {"principal", "unit", "limit_amount"}) {
        auto obj = fixture(); obj["quotas"].as_array()[0].as_object().erase(field);
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    for (const auto parent : {"root", "issuer", "quota"}) {
        auto obj = fixture();
        auto& target = std::string_view(parent) == "root" ? obj :
            std::string_view(parent) == "issuer" ? obj["issuer"].as_object() : obj["quotas"].as_array()[0].as_object();
        target["secret"] = std::string(64, 'a');
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    for (const auto field : {"schema", "partition", "epoch"}) {
        for (const auto& bad : std::vector<json::value>{true, "1", 1.0, nullptr, -1, 18446744073709551615ULL}) {
            auto obj = fixture(); obj[field] = bad;
            REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
        }
    }
    for (const auto field : {"tenant", "command", "cell"}) {
        for (const auto bad : {"", "invalid", "00000000000000000000000000"}) {
            auto obj = fixture(); obj[field] = bad;
            REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
        }
    }
    auto obj = fixture(); obj["schema"] = 2;
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    obj = fixture(); obj["partition"] = 65536;
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    obj["partition"] = 65535;
    REQUIRE_NOTHROW(parse(obj));
    obj["partition"] = 0;
    REQUIRE_NOTHROW(parse(obj));
    obj["epoch"] = 0;
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
}

TEST_CASE("provision strict JSON rejects duplicates including escaped keys at every object level", "[unit][app][provision]") {
    const auto base = encoded_fixture();
    REQUIRE_THROWS_AS(provision::parse_config("{\"schema\":1," + base.substr(1)), provision::ConfigError);
    REQUIRE_THROWS_AS(provision::parse_config("{\"\\u0073chema\":1," + base.substr(1)), provision::ConfigError);
    for (const auto token : {"\"generation\":1", "\"unit\":\"tokens\""}) {
        auto duplicate = base;
        const auto pos = duplicate.find(token);
        REQUIRE(pos != std::string::npos);
        duplicate.insert(pos, std::string(token) + ",");
        REQUIRE_THROWS_AS(provision::parse_config(duplicate), provision::ConfigError);
    }
    for (const auto bad : {"", "[]", "null", "{}", "{\"schema\":1,}", "/*comment*/{}", "{\"schema\":NaN}",
                           "{\"schema\":01}", "[[[[[[[]]]]]]]", "{\"x\":\"unterminated}"})
        REQUIRE_THROWS_AS(provision::parse_config(bad), provision::ConfigError);
    REQUIRE_THROWS_AS(provision::parse_config(base + "{}"), provision::ConfigError);
    auto invalid_utf8 = base;
    invalid_utf8.insert(invalid_utf8.find("tokens"), 1, static_cast<char>(0xff));
    REQUIRE_THROWS_AS(provision::parse_config(invalid_utf8), provision::ConfigError);
    std::string exact = base + std::string(provision::max_config_bytes - base.size(), ' ');
    REQUIRE_NOTHROW(provision::parse_config(exact));
    exact += ' ';
    REQUIRE_THROWS_AS(provision::parse_config(exact), provision::ConfigError);
}

TEST_CASE("provision validates issuer integer ranges windows and bounded text", "[unit][app][provision]") {
    for (const auto field : {"generation", "issue_from_ms", "issue_until_ms", "max_window_ms"}) {
        for (const auto& bad : std::vector<json::value>{true, "1", 1.5, -1, 18446744073709551615ULL}) {
            auto obj = fixture(); obj["issuer"].as_object()[field] = bad;
            REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
        }
    }
    for (const auto field : {"generation", "issue_until_ms", "max_window_ms"}) {
        auto obj = fixture(); obj["issuer"].as_object()[field] = 0;
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    auto obj = fixture(); obj["issuer"].as_object()["issue_until_ms"] = 1000;
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    obj = fixture(); obj["issuer"].as_object()["issue_from_ms"] = 0;
    obj["issuer"].as_object()["issue_until_ms"] = std::numeric_limits<std::int64_t>::max();
    REQUIRE_NOTHROW(parse(obj));
    for (const auto field : {"key_reference", "key_file"}) {
        const std::size_t bound = std::string_view(field) == "key_reference" ? 256 : 4096;
        obj = fixture(); obj["issuer"].as_object()[field] = std::string(bound, 'x');
        REQUIRE_NOTHROW(parse(obj));
        obj["issuer"].as_object()[field] = std::string(bound + 1, 'x');
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
        obj["issuer"].as_object()[field] = std::string("x\0y", 3);
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
        obj["issuer"].as_object()[field] = "";
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
}

TEST_CASE("provision quotas enforce count unique accounts opaque units and integer limits", "[unit][app][provision]") {
    auto obj = fixture();
    auto& quotas = obj["quotas"].as_array();
    const auto first = quotas.front();
    quotas.clear();
    REQUIRE_NOTHROW(parse(obj));
    for (int i = 0; i < 64; ++i) {
        auto quota = first; quota.as_object()["unit"] = "unit" + std::to_string(i);
        quotas.push_back(quota);
    }
    REQUIRE_NOTHROW(parse(obj));
    quotas.push_back(first);
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    obj = fixture(); obj["quotas"].as_array().push_back(first);
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    for (const auto& bad : std::vector<json::value>{-1, 1.25, true, "100", 18446744073709551615ULL}) {
        obj = fixture(); obj["quotas"].as_array()[0].as_object()["limit_amount"] = bad;
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    for (const auto limit : {std::int64_t{0}, std::numeric_limits<std::int64_t>::max()}) {
        obj = fixture(); obj["quotas"].as_array()[0].as_object()["limit_amount"] = limit;
        REQUIRE_NOTHROW(parse(obj));
    }
    for (const auto& good : {std::string("custom/unit"), std::string(64, 'u'), std::string("\xc3\xa9")}) {
        obj = fixture(); obj["quotas"].as_array()[0].as_object()["unit"] = good;
        REQUIRE_NOTHROW(parse(obj));
    }
    for (const auto& bad : {std::string{}, std::string(65, 'u'), std::string("a\0b", 3)}) {
        obj = fixture(); obj["quotas"].as_array()[0].as_object()["unit"] = bad;
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    obj = fixture(); obj["quotas"].as_array()[0].as_object()["principal"] = "00000000000000000000000000";
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
}

TEST_CASE("provision admission accounts are optional and independent of required quotas", "[unit][app][provision]") {
    auto obj = fixture();
    REQUIRE(parse(obj).request.admission_accounts.empty());
    obj["admission_accounts"] = json::array{};
    REQUIRE(parse(obj).request.admission_accounts.empty());

    obj = admission_fixture();
    const auto request = parse(obj).request;
    REQUIRE(request.quotas.size() == 1);
    REQUIRE(request.admission_accounts.size() == 2);
    REQUIRE(request.admission_accounts[0].principal == request.quotas[0].principal);
    REQUIRE(request.admission_accounts[0].max_pending == 0);
    REQUIRE(request.admission_accounts[1].principal.str() == "00000000000000000000000005");
    REQUIRE(request.admission_accounts[1].max_pending == std::numeric_limits<std::int64_t>::max());
    obj["quotas"] = json::array{};
    REQUIRE(parse(obj).request.admission_accounts.size() == 2);
    obj.erase("quotas");
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    obj["unknown"] = json::array{};
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
}

TEST_CASE("provision admission byte limits are optional per account and preserve zero", "[unit][app][provision]") {
    auto obj = admission_fixture();
    auto& accounts = obj["admission_accounts"].as_array();
    for (const auto limit : {std::int64_t{0}, std::int64_t{4096}, std::numeric_limits<std::int64_t>::max()}) {
        accounts[0].as_object()["max_pending_bytes"] = limit;
        const auto request = parse(obj).request;
        REQUIRE(request.admission_accounts.size() == 2);
        REQUIRE(request.admission_accounts[0].max_pending_bytes == limit);
        REQUIRE_FALSE(request.admission_accounts[1].max_pending_bytes.has_value());
    }
}

TEST_CASE("provision admission accounts require exact fields and valid types and ranges", "[unit][app][provision]") {
    for (const auto& bad : std::vector<json::value>{nullptr, true, 1, "[]", json::object{}}) {
        auto obj = fixture(); obj["admission_accounts"] = bad;
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
        obj["admission_accounts"] = json::array{bad};
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    for (const auto field : {"principal", "max_pending"}) {
        auto obj = admission_fixture(); obj["admission_accounts"].as_array()[0].as_object().erase(field);
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    auto obj = admission_fixture(); obj["admission_accounts"].as_array()[0].as_object()["unit"] = "tokens";
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    for (const auto& bad : std::vector<json::value>{nullptr, 1, "", "invalid", "00000000000000000000000000"}) {
        obj = admission_fixture(); obj["admission_accounts"].as_array()[0].as_object()["principal"] = bad;
        REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    }
    for (const auto field : {"max_pending", "max_pending_bytes"}) {
        for (const auto& bad : std::vector<json::value>{nullptr, true, "1", 1.0, 1.5, -1, 9223372036854775808ULL}) {
            obj = admission_fixture(); obj["admission_accounts"].as_array()[0].as_object()[field] = bad;
            REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
        }
    }
}

TEST_CASE("provision admission accounts allow at most 64 unique principals", "[unit][app][provision]") {
    auto obj = admission_fixture();
    auto& accounts = obj["admission_accounts"].as_array();
    accounts.clear();
    for (int i = 1; i <= 64; ++i) {
        const auto suffix = std::to_string(i);
        accounts.push_back(json::object{{"principal", std::string(26 - suffix.size(), '0') + suffix},
                                        {"max_pending", i}});
    }
    REQUIRE(parse(obj).request.admission_accounts.size() == 64);
    accounts.push_back(json::object{{"principal", "00000000000000000000000065"}, {"max_pending", 65}});
    REQUIRE_THROWS_AS(parse(obj), provision::ConfigError);
    for (const auto limit : {0, 1}) {
        auto duplicate = admission_fixture();
        auto& second = duplicate["admission_accounts"].as_array()[1].as_object();
        second["principal"] = "00000000000000000000000004";
        second["max_pending"] = limit;
        REQUIRE_THROWS_AS(parse(duplicate), provision::ConfigError);
    }
}

TEST_CASE("provision rejects duplicate admission keys before JSON normalization", "[unit][app][provision]") {
    auto obj = admission_fixture();
    obj["admission_accounts"].as_array()[0].as_object()["max_pending_bytes"] = 4096;
    const auto base = json::serialize(obj);
    REQUIRE_THROWS_AS(provision::parse_config(R"({"admission_accounts":[],)" + base.substr(1)), provision::ConfigError);
    const auto pos = base.find(R"("max_pending":)");
    REQUIRE(pos != std::string::npos);
    for (const auto duplicate : {R"("max_pending":1,)", R"("\u006dax_pending":1,)",
                                 R"("max_pending_bytes":1,)", R"("\u006dax_pending_bytes":1,)",
                                 R"("principal":"00000000000000000000000004",)"}) {
        auto input = base;
        input.insert(pos, duplicate);
        REQUIRE_THROWS_AS(provision::parse_config(input), provision::ConfigError);
    }
}

TEST_CASE("provision reports only counts for quota and admission entries on success", "[unit][app][provision]") {
    auto input = admission_fixture();
    const auto request = parse(input).request;
    input["admission_accounts"].as_array()[0].as_object()["max_pending_bytes"] = 4096;
    const auto limited = parse(input).request;
    for (const auto status : {"provisioned", "replayed"}) {
        const auto output = provision::report(status, "provision.ok", "Authority provisioning confirmed.", &request);
        REQUIRE(provision::report(status, "provision.ok", "Authority provisioning confirmed.", &limited) == output);
        const auto obj = json::parse(output).as_object();
        REQUIRE(obj.at("quota_count").as_int64() == 1);
        REQUIRE(obj.at("admission_account_count").as_int64() == 2);
        for (const auto forbidden : {"principal", "00000000000000000000000004", "00000000000000000000000005",
                                     "tokens", "max_pending", "9223372036854775807", "test/key", "issuer.hex"})
            REQUIRE(output.find(forbidden) == std::string::npos);
    }
    REQUIRE(provision::unknown_report(request).find("_count") == std::string::npos);
}

TEST_CASE("provision secret accepts exactly hex with optional single line ending", "[unit][app][provision]") {
    const std::string hex = "0123456789abcdefABCDEF01234567890123456789abcdefABCDEF0123456789";
    REQUIRE(hex.size() == 64);
    const auto secret = provision::parse_secret(hex);
    REQUIRE(secret[0] == std::byte{0x01});
    REQUIRE(provision::parse_secret(hex + "\n") == secret);
    REQUIRE(provision::parse_secret(hex + "\r\n") == secret);
    for (const auto& bad : {std::string{}, hex.substr(1), hex + "0", hex + "\r", hex + "\n\n", hex + " ",
                            " " + hex, std::string(64, 'g'), std::string(100000, 'a')})
        REQUIRE_THROWS_AS(provision::parse_secret(bad), provision::ConfigError);
}

TEST_CASE("provision file loads bound reads and resolve key relative to configuration", "[unit][app][provision]") {
    Files files;
    const auto config = files.directory / "config.json";
    files.write("config.json", encoded_fixture());
    files.write("issuer.hex", std::string(64, 'a') + "\r\n");
    const auto request = provision::load_config(config);
    REQUIRE(request.signing_key.secret[0] == std::byte{0xaa});
    files.write("issuer.hex", std::string(67, 'a'));
    REQUIRE_THROWS_AS(provision::load_config(config), provision::ConfigError);
    files.write("issuer.hex", std::string(64, 'a'));
    const auto base = encoded_fixture();
    files.write("config.json", base + std::string(provision::max_config_bytes - base.size(), ' '));
    REQUIRE_NOTHROW(provision::load_config(config));
    files.write("config.json", std::string(provision::max_config_bytes + 1, ' '));
    REQUIRE_THROWS_AS(provision::load_config(config), provision::ConfigError);
    files.write("config.json", encoded_fixture());
    std::filesystem::remove(files.directory / "issuer.hex");
    REQUIRE_THROWS_AS(provision::load_config(config), provision::ConfigError);
    REQUIRE_THROWS_AS(provision::load_config(files.directory / "absent.json"), provision::ConfigError);
    REQUIRE_THROWS_AS(provision::load_config(files.directory), provision::ConfigError);
}

TEST_CASE("provision same key and command still digest every change of intent", "[unit][app][provision]") {
    auto original = parse(fixture()).request;
    original.signing_key.secret = provision::parse_secret(std::string(64, 'a'));
    const auto digest = oly::cell::digest_authority_provision(original);
    REQUIRE(digest);
    std::vector<oly::cell::AuthorityProvisionRequest> changed;
    auto request = original; request.quotas[0].limit_amount++; changed.push_back(request);
    request = original; request.quotas[0].unit = "other"; changed.push_back(request);
    request = original; request.epoch = oly::cell::OwnerEpoch{2}; changed.push_back(request);
    request = original; request.signing_key.issue_until.value--; changed.push_back(request);
    request = original; request.issuer_key_reference += "-other"; changed.push_back(request);
    request = original; request.partition = oly::cell::PartitionId{18}; changed.push_back(request);
    for (const auto& variant : changed) {
        REQUIRE(variant.command == original.command);
        REQUIRE(variant.signing_key.secret == original.signing_key.secret);
        const auto different = oly::cell::digest_authority_provision(variant);
        REQUIRE(different);
        REQUIRE(*different != *digest);
    }
    request = original;
    request.quotas.push_back({original.quotas[0].principal, "second-unit", 10});
    const auto ordered = oly::cell::digest_authority_provision(request);
    REQUIRE(ordered);
    std::swap(request.quotas[0], request.quotas[1]);
    const auto reordered = oly::cell::digest_authority_provision(request);
    REQUIRE(reordered);
    REQUIRE(*ordered == *reordered);
}

TEST_CASE("provision CLI is explicit and unknown output contains only safe scope", "[unit][app][provision]") {
    const std::array help{std::string_view{"--help"}};
    REQUIRE(provision::parse_arguments(help).help);
    const std::array args{std::string_view{"--config"}, std::string_view{"intent.json"}};
    REQUIRE(provision::parse_arguments(args).config_file == std::filesystem::path("intent.json"));
    for (const auto& bad : std::vector<std::vector<std::string_view>>{
             {}, {"--config"}, {"--config", ""}, {"--config", "--help"}, {"--help", "extra"},
             {"--dsn", "secret"}, {"--config", "intent.json", "--config", "other.json"}})
        REQUIRE_THROWS_AS(provision::parse_arguments(bad), provision::ConfigError);
    auto request = parse(fixture()).request;
    request.issuer_key_reference = "private-reference";
    request.signing_key.secret = provision::parse_secret(std::string(64, 'a'));
    const auto output = provision::unknown_report(request);
    const auto obj = json::parse(output).as_object();
    REQUIRE(obj.at("status") == "unknown");
    REQUIRE(obj.at("code") == "cell.commit_unknown");
    const auto& output_command = obj.at("scope").as_object().at("command").as_string();
    REQUIRE(std::string_view(output_command.data(), output_command.size()) == std::string_view(request.command.str()));
    REQUIRE(obj.at("scope").as_object().size() == 5);
    for (const auto forbidden : {"private-reference", "issuer.hex", "digest", "hash", "dsn", "secret", "aaaaaaaa"})
        REQUIRE(output.find(forbidden) == std::string::npos);
    REQUIRE(provision::safe_rejection_code("postgres://password@host") == "provision.not_committed");
    REQUIRE(provision::safe_rejection_code("cell.identity_conflict") == "cell.identity_conflict");
    REQUIRE(provision::safe_rejection_code("cell.admission_quota_conflict") == "cell.admission_quota_conflict");
    const provision::ConfigError error("provision.invalid_config");
    REQUIRE(std::string(error.what()).find("secret") == std::string::npos);
}

TEST_CASE("schema 2 reconfiguration config strictly parses nullable limits and expected values",
          "[provision]") {
    json::object change{{"principal", "00000000000000000000000002"},
                        {"max_pending", 5},
                        {"max_pending_bytes", nullptr},
                        {"retired", true},
                        {"expected_max_pending", 2},
                        {"expected_max_pending_bytes", 10},
                        {"expected_retired", false}};
    json::object root{{"schema", 2},
                      {"tenant", "00000000000000000000000001"},
                      {"partition", 17},
                      {"command", "00000000000000000000000003"},
                      {"changes", json::array{change}}};
    const auto request = provision::parse_reconfigure_config(json::serialize(root));
    REQUIRE(request.tenant.str() == "00000000000000000000000001");
    REQUIRE(request.partition.value == 17);
    REQUIRE(request.command.str() == "00000000000000000000000003");
    REQUIRE(request.changes.size() == 1);
    REQUIRE(request.changes[0].principal.str() == "00000000000000000000000002");
    REQUIRE(request.changes[0].max_pending == 5);
    REQUIRE_FALSE(request.changes[0].max_pending_bytes);
    REQUIRE(request.changes[0].retired);
    REQUIRE(request.changes[0].expected_max_pending == 2);
    REQUIRE(request.changes[0].expected_max_pending_bytes == 10);
    REQUIRE_FALSE(request.changes[0].expected_retired);

    auto invalid = [](json::object obj) {
        REQUIRE_THROWS_AS(provision::parse_reconfigure_config(json::serialize(obj)),
                          provision::ConfigError);
    };
    {
        auto obj = root;
        obj["schema"] = 1;
        invalid(obj);
    }
    {
        auto obj = root;
        obj["extra"] = true;
        invalid(obj);
    }
    {
        auto obj = root;
        obj["changes"] = json::array{};
        invalid(obj);
    }
    {
        auto obj = change;
        obj["max_pending"] = -1;
        invalid(json::object{{"schema", 2}, {"tenant", "00000000000000000000000001"},
                             {"partition", 17}, {"command", "00000000000000000000000003"},
                             {"changes", json::array{obj}}});
    }
    {
        auto obj = change;
        obj["max_pending_bytes"] = "7";
        invalid(json::object{{"schema", 2}, {"tenant", "00000000000000000000000001"},
                             {"partition", 17}, {"command", "00000000000000000000000003"},
                             {"changes", json::array{obj}}});
    }
    {
        auto obj = change;
        obj["retired"] = 1;
        invalid(json::object{{"schema", 2}, {"tenant", "00000000000000000000000001"},
                             {"partition", 17}, {"command", "00000000000000000000000003"},
                             {"changes", json::array{obj}}});
    }
    {
        auto obj = change;
        obj["expected_max_pending_bytes"] = -1;
        invalid(json::object{{"schema", 2}, {"tenant", "00000000000000000000000001"},
                             {"partition", 17}, {"command", "00000000000000000000000003"},
                             {"changes", json::array{obj}}});
    }
    {
        auto obj = change;
        obj.erase("expected_retired");
        invalid(json::object{{"schema", 2}, {"tenant", "00000000000000000000000001"},
                             {"partition", 17}, {"command", "00000000000000000000000003"},
                             {"changes", json::array{obj}}});
    }
    {
        auto duplicate = change;
        duplicate["max_pending_bytes"] = 1;
        auto array = json::array{change, duplicate};
        invalid(json::object{{"schema", 2}, {"tenant", "00000000000000000000000001"},
                             {"partition", 17}, {"command", "00000000000000000000000003"},
                             {"changes", array}});
    }
    {
        auto obj = root;
        const auto duplicate_json = json::serialize(obj);
        // Duplicate top-level keys are rejected before DOM collapsing.
        const std::string raw = duplicate_json.substr(0, duplicate_json.size() - 1) +
                                ",\"schema\":2}";
        REQUIRE_THROWS_AS(provision::parse_reconfigure_config(raw), provision::ConfigError);
    }
    REQUIRE(provision::safe_rejection_code("cell.admission_account_missing") ==
            "cell.admission_account_missing");
    REQUIRE(provision::safe_rejection_code("cell.admission_limit_below_usage") ==
            "cell.admission_limit_below_usage");
    REQUIRE(provision::safe_rejection_code("cell.invalid_admission_change") ==
            "cell.invalid_admission_change");
    const auto report = provision::reconfigure_report("reconfigured", "provision.ok",
                                                      "Admission account reconfiguration confirmed.",
                                                      &request);
    const auto parsed = json::parse(report).as_object();
    REQUIRE(parsed.at("status") == "reconfigured");
    REQUIRE(parsed.at("change_count") == 1);
    REQUIRE(parsed.at("scope").as_object().size() == 3);
    REQUIRE(report.find("secret") == std::string::npos);
    REQUIRE(report.find("postgresql://") == std::string::npos);
}

TEST_CASE("provision schema 3 parses audit scope and reports aggregates only",
          "[unit][app][provision]") {
    const auto root = json::object{{"schema", 3}, {"tenant", "00000000000000000000000001"},
                                   {"partition", 17}};
    const auto scope = provision::parse_audit_config(json::serialize(root));
    REQUIRE(scope.tenant.str() == "00000000000000000000000001");
    REQUIRE(scope.partition.value == 17);
    {
        Files files;
        files.write("audit.json", json::serialize(root));
        const auto document = provision::load_config_document(files.directory / "audit.json");
        const auto* parsed = std::get_if<provision::AdmissionAuditScope>(&document.request);
        REQUIRE(parsed != nullptr);
        REQUIRE(parsed->tenant == scope.tenant);
        REQUIRE(parsed->partition == scope.partition);
    }
    const auto invalid = [](json::object obj) {
        REQUIRE_THROWS_AS(provision::parse_audit_config(json::serialize(obj)),
                          provision::ConfigError);
    };
    for (const auto field : {"schema", "tenant", "partition"}) {
        auto obj = root;
        obj.erase(field);
        invalid(obj);
    }
    {
        auto obj = root;
        obj["schema"] = 2;
        invalid(obj);
    }
    {
        auto obj = root;
        obj["extra"] = true;
        invalid(obj);
    }
    {
        auto obj = root;
        obj["tenant"] = "00000000000000000000000000";
        invalid(obj);
    }
    {
        auto obj = root;
        obj["tenant"] = "invalid";
        invalid(obj);
    }
    for (const auto& bad : std::vector<json::value>{-1, 65536, "17", 17.0, true, nullptr}) {
        auto obj = root;
        obj["partition"] = bad;
        invalid(obj);
    }

    oly::cell::AdmissionAccountAudit audit;
    audit.accounts = 3;
    audit.retired_accounts = 1;
    audit.pending_accounts = 2;
    audit.pending_account_bytes = 7;
    audit.metered_pending_receipts = 2;
    audit.metered_pending_bytes = 7;
    audit.count_only_pending_receipts = 1;
    audit.unmetered_pending_receipts = 1;
    audit.unmetered_pending_input_bytes = 4;
    audit.overdue_pending_receipts = 1;
    REQUIRE(audit.clean());
    const auto clean = json::parse(provision::audit_summary_report(scope, audit)).as_object();
    REQUIRE(clean.at("status") == "clean");
    REQUIRE(clean.at("code") == "provision.ok");
    REQUIRE(clean.at("scope").as_object().size() == 2);
    REQUIRE(clean.at("accounts").as_object().at("total") == 3);
    REQUIRE(clean.at("accounts").as_object().at("retired") == 1);
    REQUIRE(clean.at("accounts").as_object().at("pending") == 2);
    REQUIRE(clean.at("accounts").as_object().at("pending_bytes") == 7);
    REQUIRE(clean.at("receipts").as_object().at("metered_pending") == 2);
    REQUIRE(clean.at("receipts").as_object().at("metered_pending_bytes") == 7);
    REQUIRE(clean.at("receipts").as_object().at("count_only_pending") == 1);
    REQUIRE(clean.at("receipts").as_object().at("unmetered_pending") == 1);
    REQUIRE(clean.at("receipts").as_object().at("unmetered_pending_input_bytes") == 4);
    REQUIRE(clean.at("receipts").as_object().at("overdue_pending") == 1);
    REQUIRE(clean.at("checks").as_object().at("account_count_mismatch") == 0);
    audit.account_count_mismatches = 1;
    audit.receipt_bytes_mismatches = 2;
    REQUIRE_FALSE(audit.clean());
    const auto drift_text = provision::audit_summary_report(scope, audit);
    const auto drift = json::parse(drift_text).as_object();
    REQUIRE(drift.at("status") == "drift");
    REQUIRE(drift.at("code") == "cell.admission_audit_drift");
    REQUIRE(drift.at("checks").as_object().at("account_count_mismatch") == 1);
    REQUIRE(drift.at("checks").as_object().at("account_bytes_mismatch") == 0);
    REQUIRE(drift.at("checks").as_object().at("receipt_bytes_mismatch") == 2);
    REQUIRE(drift_text.find("postgresql://") == std::string::npos);
    REQUIRE(drift_text.find("secret") == std::string::npos);
    const auto failure = json::parse(provision::audit_error_report(
        scope, "cell.schema_upgrade_required", "Admission account audit could not complete.")).as_object();
    REQUIRE(failure.at("status") == "error");
    REQUIRE(failure.at("code") == "cell.schema_upgrade_required");
    REQUIRE(provision::safe_rejection_code("cell.invalid_audit") == "cell.invalid_audit");
}

TEST_CASE("provision schema 4 parses bounded legacy drain and reports counts only",
          "[unit][app][provision]") {
    const auto base = json::object{{"schema", 4},
                                   {"tenant", "00000000000000000000000001"},
                                   {"partition", 17},
                                   {"command", "00000000000000000000000002"},
                                   {"epoch", 3},
                                   {"before_ms", 1000},
                                   {"retention_ms", 60000},
                                   {"limit", 8}};
    const auto request = provision::parse_legacy_drain_config(json::serialize(base));
    REQUIRE(request.tenant.str() == "00000000000000000000000001");
    REQUIRE(request.partition.value == 17);
    REQUIRE(request.command.str() == "00000000000000000000000002");
    REQUIRE(request.owner_epoch.value == 3);
    REQUIRE(request.before_ms == 1000);
    REQUIRE(request.retention_ms == 60000);
    REQUIRE(request.limit == 8);
    REQUIRE(oly::cell::digest_legacy_backlog_drain(request).has_value());
    {
        Files files;
        files.write("drain.json", json::serialize(base));
        const auto document = provision::load_config_document(files.directory / "drain.json");
        const auto* parsed =
            std::get_if<oly::cell::LegacyBacklogDrainRequest>(&document.request);
        REQUIRE(parsed != nullptr);
        REQUIRE(parsed->tenant == request.tenant);
        REQUIRE(parsed->command == request.command);
        REQUIRE(parsed->owner_epoch.value == 3);
        REQUIRE(parsed->before_ms == 1000);
        REQUIRE(parsed->retention_ms == 60000);
        REQUIRE(parsed->limit == 8);
    }
    const auto invalid = [](json::object obj) {
        REQUIRE_THROWS_AS(provision::parse_legacy_drain_config(json::serialize(obj)),
                          provision::ConfigError);
    };
    for (const auto field : {"schema", "tenant", "partition", "command", "epoch",
                             "before_ms", "retention_ms", "limit"}) {
        auto obj = base;
        obj.erase(field);
        invalid(obj);
    }
    for (const auto field : {"epoch", "before_ms", "retention_ms", "limit"}) {
        for (const auto& bad : std::vector<json::value>{true, "1", 1.0, nullptr, -1}) {
            auto obj = base;
            obj[field] = bad;
            invalid(obj);
        }
    }
    {
        auto obj = base;
        obj["epoch"] = 0;
        invalid(obj);
    }
    {
        auto obj = base;
        obj["retention_ms"] = 0;
        invalid(obj);
    }
    {
        auto obj = base;
        obj["retention_ms"] = oly::cell::max_legacy_drain_retention_ms + 1;
        invalid(obj);
    }
    {
        auto obj = base;
        obj["limit"] = 0;
        invalid(obj);
    }
    {
        auto obj = base;
        obj["limit"] = 65;
        invalid(obj);
    }
    {
        auto obj = base;
        obj["partition"] = 65536;
        invalid(obj);
    }
    {
        auto obj = base;
        obj["tenant"] = "00000000000000000000000000";
        invalid(obj);
    }
    {
        auto obj = base;
        obj["extra"] = true;
        invalid(obj);
    }
    {
        auto obj = base;
        obj["schema"] = 3;
        invalid(obj);
    }

    oly::cell::LegacyBacklogDrainReport report;
    report.scanned = 8;
    report.drained = 2;
    report.skipped_evidence = 1;
    report.skipped = 1;
    report.deferred = 4;
    report.replayed = true;
    const auto text = provision::drain_report(
        "replayed", "provision.ok", "Legacy backlog drain replayed.", request, &report);
    const auto parsed = json::parse(text).as_object();
    REQUIRE(parsed.at("status") == "replayed");
    REQUIRE(parsed.at("code") == "provision.ok");
    REQUIRE(parsed.at("message") == "Legacy backlog drain replayed.");
    const auto& scope = parsed.at("scope").as_object();
    REQUIRE(std::string_view{scope.at("tenant").as_string()} == request.tenant.str());
    REQUIRE(scope.at("partition") == 17);
    REQUIRE(std::string_view{scope.at("command").as_string()} == request.command.str());
    REQUIRE(scope.at("epoch") == 3);
    REQUIRE(scope.at("before_ms") == 1000);
    REQUIRE(scope.at("retention_ms") == 60000);
    REQUIRE(scope.at("limit") == 8);
    const auto& counts = parsed.at("counts").as_object();
    REQUIRE(counts.at("scanned") == 8);
    REQUIRE(counts.at("drained") == 2);
    REQUIRE(counts.at("skipped_evidence") == 1);
    REQUIRE(counts.at("skipped") == 1);
    REQUIRE(counts.at("deferred") == 4);
    REQUIRE(text.find("postgresql://") == std::string::npos);
    REQUIRE(text.find("secret") == std::string::npos);
    const auto rejected = json::parse(provision::drain_report(
        "not_committed", provision::safe_rejection_code("cell.invalid_legacy_drain"),
        "Legacy backlog drain was not committed.", request)).as_object();
    REQUIRE(rejected.at("status") == "not_committed");
    REQUIRE(rejected.at("code") == "cell.invalid_legacy_drain");
    REQUIRE_FALSE(rejected.contains("counts"));
    const auto unknown = json::parse(provision::drain_unknown_report(request)).as_object();
    REQUIRE(unknown.at("status") == "unknown");
    REQUIRE(unknown.at("code") == "cell.commit_unknown");
    REQUIRE(provision::safe_rejection_code("cell.invalid_legacy_drain") ==
            "cell.invalid_legacy_drain");
}

// Explicit DB control-plane configuration. No generated commands, keys, or credentials.
#pragma once

#include <oly/cell_pg/postgres_store.hpp>
#include <boost/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>

namespace oly::app::provision {

inline constexpr std::size_t max_config_bytes = 64 * 1024;
inline constexpr std::size_t max_secret_bytes = 66;

class ConfigError final : public std::runtime_error {
public:
    explicit ConfigError(std::string_view code)
        : std::runtime_error("Invalid provisioning input or unreadable input file."), code_(code) {}
    std::string_view code() const noexcept { return code_; }
private:
    std::string_view code_;
};

namespace detail {
[[noreturn]] inline void invalid() { throw ConfigError("provision.invalid_config"); }

// Bounded structural prepass before the DOM parser can collapse duplicate keys.
// Keys are decoded with Boost.JSON, so "tenant" and "\u0074enant" collide.
// Full JSON grammar/UTF-8 validation remains the responsibility of Boost.JSON.
class UniqueKeys {
public:
    explicit UniqueKeys(std::string_view text) : text_(text) {}
    void check() {
        value(0);
        whitespace();
        if (pos_ != text_.size()) invalid();
    }
private:
    std::string_view text_;
    std::size_t pos_{};
    void whitespace() {
        while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\n' ||
               text_[pos_] == '\r' || text_[pos_] == '\t')) ++pos_;
    }
    bool take(char c) {
        whitespace();
        if (pos_ == text_.size() || text_[pos_] != c) return false;
        ++pos_;
        return true;
    }
    void require(char c) { if (!take(c)) invalid(); }
    std::string_view string_token() {
        whitespace();
        const auto begin = pos_;
        require('"');
        while (pos_ < text_.size()) {
            const char c = text_[pos_++];
            if (c == '"') return text_.substr(begin, pos_ - begin);
            if (c == '\\') {
                if (pos_ == text_.size()) invalid();
                ++pos_;
            }
        }
        invalid();
    }
    void value(unsigned depth) {
        whitespace();
        if (depth > 4 || pos_ == text_.size()) invalid();
        if (take('{')) {
            std::unordered_set<std::string> keys;
            if (take('}')) return;
            do {
                const auto token = string_token();
                boost::system::error_code ec;
                const auto decoded = boost::json::parse(token, ec);
                if (ec || !decoded.is_string()) invalid();
                const auto& key = decoded.as_string();
                if (keys.size() >= 16 || !keys.emplace(key.data(), key.size()).second) invalid();
                require(':');
                value(depth + 1);
                if (take('}')) return;
            } while (take(','));
            invalid();
        }
        if (take('[')) {
            if (take(']')) return;
            std::size_t count = 0;
            do {
                if (++count > 64) invalid();
                value(depth + 1);
                if (take(']')) return;
            } while (take(','));
            invalid();
        }
        if (text_[pos_] == '"') { (void)string_token(); return; }
        const auto begin = pos_;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ',' || c == ']' || c == '}' || c == ' ' || c == '\r' || c == '\n' || c == '\t') break;
            ++pos_;
        }
        if (pos_ == begin) invalid();
    }
};

inline const boost::json::object& object(const boost::json::value& value,
                                        std::initializer_list<std::string_view> fields,
                                        std::initializer_list<std::string_view> optional = {}) {
    if (!value.is_object()) invalid();
    const auto& obj = value.as_object();
    auto expected = fields.size();
    for (const auto field : optional)
        if (obj.if_contains(boost::json::string_view(field.data(), field.size()))) ++expected;
    if (obj.size() != expected) invalid();
    for (const auto field : fields)
        if (!obj.if_contains(boost::json::string_view(field.data(), field.size()))) invalid();
    return obj;
}
inline const boost::json::value& field(const boost::json::object& obj, std::string_view name) {
    const auto* result = obj.if_contains(boost::json::string_view(name.data(), name.size()));
    if (!result) invalid();
    return *result;
}
inline std::string text(const boost::json::value& value, std::size_t bound) {
    if (!value.is_string()) invalid();
    const auto& s = value.as_string();
    if (s.empty() || s.size() > bound || s.find('\0') != boost::json::string::npos) invalid();
    return {s.data(), s.size()};
}
inline std::int64_t integer(const boost::json::value& value, std::int64_t low,
                            std::int64_t high = std::numeric_limits<std::int64_t>::max()) {
    std::int64_t n{};
    if (value.is_int64()) n = value.as_int64();
    else if (value.is_uint64() && value.as_uint64() <= static_cast<std::uint64_t>(high))
        n = static_cast<std::int64_t>(value.as_uint64());
    else invalid();
    if (n < low || n > high) invalid();
    return n;
}
template <typename Id>
inline Id id(const boost::json::value& value) {
    const auto parsed = Id::from_string(text(value, 26));
    if (!parsed || parsed->is_nil()) invalid();
    return *parsed;
}
inline void validate(const cell::AuthorityProvisionRequest& request) {
    // Frozen pure helper is the single source of authority/quota semantics.
    if (!cell::digest_authority_provision(request)) invalid();
}
inline bool boolean(const boost::json::value& value) {
    if (!value.is_bool()) invalid();
    return value.as_bool();
}
inline std::optional<std::int64_t> optional_integer(const boost::json::value& value) {
    if (value.is_null()) return std::nullopt;
    return integer(value, 0);
}
inline std::string read_bounded(const std::filesystem::path& path, std::size_t bound,
                                std::string_view error_code) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) throw ConfigError(error_code);
    std::ifstream file(path, std::ios::binary);
    if (!file) throw ConfigError(error_code);
    std::string data(bound + 1, '\0');
    file.read(data.data(), static_cast<std::streamsize>(data.size()));
    const auto size = static_cast<std::size_t>(file.gcount());
    if (file.bad() || (!file.eof() && file.fail()) || size > bound) throw ConfigError(error_code);
    data.resize(size);
    return data;
}
} // namespace detail

struct Config {
    cell::AuthorityProvisionRequest request;
    std::filesystem::path key_file;
};

// Schema 1 uses exactly these fields; numeric fields require JSON integers.
// Units are nonempty opaque UTF-8 strings of at most 64 bytes, not an enum.
inline Config parse_config(std::string_view input) {
    using namespace detail;
    if (input.empty() || input.size() > max_config_bytes) invalid();
    UniqueKeys(input).check();
    boost::system::error_code ec;
    boost::json::parse_options options;
    options.max_depth = 4;
    const auto json = boost::json::parse(input, ec, {}, options);
    if (ec) invalid();
    const auto& root = object(json, {"schema", "tenant", "partition", "command", "cell", "epoch", "issuer", "quotas"},
                              {"admission_accounts"});
    if (integer(field(root, "schema"), 1, 1) != 1) invalid();
    Config config;
    auto& request = config.request;
    request.tenant = id<cell::TenantId>(field(root, "tenant"));
    request.partition = cell::PartitionId{static_cast<std::uint32_t>(integer(
        field(root, "partition"), 0, cell::virtual_partition_count - 1))};
    request.command = id<CommandId>(field(root, "command"));
    request.cell = id<cell::CellId>(field(root, "cell"));
    request.epoch = cell::OwnerEpoch{integer(field(root, "epoch"), 1)};
    const auto& issuer = object(field(root, "issuer"), {"generation", "issue_from_ms", "issue_until_ms",
                                                       "max_window_ms", "key_reference", "key_file"});
    auto& key = request.signing_key;
    key.generation = cell::Generation{integer(field(issuer, "generation"), 1)};
    key.issue_from = cell::UnixMillis{integer(field(issuer, "issue_from_ms"), 0)};
    key.issue_until = cell::UnixMillis{integer(field(issuer, "issue_until_ms"), 1)};
    key.max_window_ms = integer(field(issuer, "max_window_ms"), 1);
    request.issuer_key_reference = text(field(issuer, "key_reference"), 256);
    const auto filename = text(field(issuer, "key_file"), 4096);
    config.key_file = std::filesystem::path(std::u8string(filename.begin(), filename.end()));
    const auto& quotas = field(root, "quotas");
    if (!quotas.is_array() || quotas.as_array().size() > 64) invalid();
    request.quotas.reserve(quotas.as_array().size());
    for (const auto& quota : quotas.as_array()) {
        const auto& obj = object(quota, {"principal", "unit", "limit_amount"});
        request.quotas.push_back({id<PrincipalId>(field(obj, "principal")), text(field(obj, "unit"), 64),
                                  integer(field(obj, "limit_amount"), 0)});
    }
    if (const auto* accounts = root.if_contains("admission_accounts")) {
        if (!accounts->is_array() || accounts->as_array().size() > 64) invalid();
        auto& entries = request.admission_accounts;
        entries.reserve(accounts->as_array().size());
        for (const auto& account : accounts->as_array()) {
            const auto& obj = object(account, {"principal", "max_pending"}, {"max_pending_bytes"});
            entries.push_back({id<PrincipalId>(field(obj, "principal")), integer(field(obj, "max_pending"), 0)});
            if (const auto* bytes = obj.if_contains("max_pending_bytes"))
                entries.back().max_pending_bytes = integer(*bytes, 0);
        }
    }
    validate(request);
    return config;
}

inline std::array<std::byte, 32> parse_secret(std::string_view input) {
    if (input.size() == 66 && input.substr(64) == "\r\n") input = input.substr(0, 64);
    else if (input.size() == 65 && input.back() == '\n') input = input.substr(0, 64);
    if (input.size() != 64) throw ConfigError("provision.invalid_secret");
    const auto hex = [](char c) -> unsigned {
        if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a') + 10;
        if (c >= 'A' && c <= 'F') return static_cast<unsigned>(c - 'A') + 10;
        throw ConfigError("provision.invalid_secret");
    };
    std::array<std::byte, 32> secret{};
    for (std::size_t i = 0; i < secret.size(); ++i)
        secret[i] = static_cast<std::byte>((hex(input[2 * i]) << 4) | hex(input[2 * i + 1]));
    return secret;
}

// Relative key_file paths are resolved against the configuration file's directory.
// All parsing, file bounds, and pure validation complete before any DB open.
inline cell::AuthorityProvisionRequest load_config(const std::filesystem::path& filename) {
    auto config = parse_config(detail::read_bounded(filename, max_config_bytes, "provision.config_file"));
    const auto key_path = config.key_file.is_absolute() ? config.key_file : filename.parent_path() / config.key_file;
    config.request.signing_key.secret = parse_secret(
        detail::read_bounded(key_path, max_secret_bytes, "provision.secret_file"));
    detail::validate(config.request);
    return std::move(config.request);
}

// Schema 2: controlled online admission-account reconfiguration. Limits may be set
// explicitly (with null meaning unlimited bytes) and accounts may be retired without
// deleting their pending counters. Expected values must match the current row.
inline cell::AdmissionReconfigureRequest parse_reconfigure_config(std::string_view input) {
    using namespace detail;
    if (input.empty() || input.size() > max_config_bytes) invalid();
    UniqueKeys(input).check();
    boost::system::error_code ec;
    boost::json::parse_options options;
    options.max_depth = 4;
    const auto json = boost::json::parse(input, ec, {}, options);
    if (ec) invalid();
    const auto& root = object(json, {"schema", "tenant", "partition", "command", "changes"});
    if (integer(field(root, "schema"), 2, 2) != 2) invalid();
    cell::AdmissionReconfigureRequest request;
    request.tenant = id<cell::TenantId>(field(root, "tenant"));
    request.partition = cell::PartitionId{static_cast<std::uint32_t>(integer(
        field(root, "partition"), 0, cell::virtual_partition_count - 1))};
    request.command = id<CommandId>(field(root, "command"));
    const auto& changes = field(root, "changes");
    if (!changes.is_array() || changes.as_array().empty() || changes.as_array().size() > 64) invalid();
    request.changes.reserve(changes.as_array().size());
    for (const auto& item : changes.as_array()) {
        const auto& obj = object(item,
            {"principal", "max_pending", "max_pending_bytes", "retired",
             "expected_max_pending", "expected_max_pending_bytes", "expected_retired"});
        cell::AuthorityAdmissionChange change;
        change.principal = id<PrincipalId>(field(obj, "principal"));
        change.max_pending = integer(field(obj, "max_pending"), 0);
        change.max_pending_bytes = optional_integer(field(obj, "max_pending_bytes"));
        change.retired = boolean(field(obj, "retired"));
        change.expected_max_pending = integer(field(obj, "expected_max_pending"), 0);
        change.expected_max_pending_bytes = optional_integer(field(obj, "expected_max_pending_bytes"));
        change.expected_retired = boolean(field(obj, "expected_retired"));
        request.changes.push_back(change);
    }
    if (!cell::digest_admission_reconfigure(request)) invalid();
    return request;
}

struct AdmissionAuditScope {
    cell::TenantId tenant;
    cell::PartitionId partition{};
};

// Schema 3: read-only admission backlog/counter audit scope.
inline AdmissionAuditScope parse_audit_config(std::string_view input) {
    using namespace detail;
    if (input.empty() || input.size() > max_config_bytes) invalid();
    UniqueKeys(input).check();
    boost::system::error_code ec;
    boost::json::parse_options options;
    options.max_depth = 4;
    const auto json = boost::json::parse(input, ec, {}, options);
    if (ec || !json.is_object()) invalid();
    const auto& root = object(json, {"schema", "tenant", "partition"});
    if (integer(field(root, "schema"), 3, 3) != 3) invalid();
    AdmissionAuditScope scope;
    scope.tenant = id<cell::TenantId>(field(root, "tenant"));
    scope.partition = cell::PartitionId{static_cast<std::uint32_t>(integer(
        field(root, "partition"), 0, cell::virtual_partition_count - 1))};
    return scope;
}

// Schema 4: bounded, auditable drain of historical undated legacy pending commands.
// The operator states the accepted-at cutoff, terminal retention horizon, batch limit
// and active partition epoch; the store rechecks every precondition under lock.
inline cell::LegacyBacklogDrainRequest parse_legacy_drain_config(std::string_view input) {
    using namespace detail;
    if (input.empty() || input.size() > max_config_bytes) invalid();
    UniqueKeys(input).check();
    boost::system::error_code ec;
    boost::json::parse_options options;
    options.max_depth = 4;
    const auto json = boost::json::parse(input, ec, {}, options);
    if (ec) invalid();
    const auto& root = object(json, {"schema", "tenant", "partition", "command", "epoch",
                                     "before_ms", "retention_ms", "limit"});
    if (integer(field(root, "schema"), 4, 4) != 4) invalid();
    cell::LegacyBacklogDrainRequest request;
    request.tenant = id<cell::TenantId>(field(root, "tenant"));
    request.partition = cell::PartitionId{static_cast<std::uint32_t>(integer(
        field(root, "partition"), 0, cell::virtual_partition_count - 1))};
    request.command = id<CommandId>(field(root, "command"));
    request.owner_epoch = cell::OwnerEpoch{integer(field(root, "epoch"), 1)};
    request.before_ms = integer(field(root, "before_ms"), 0);
    request.retention_ms = integer(field(root, "retention_ms"), 1,
                                   cell::max_legacy_drain_retention_ms);
    request.limit = static_cast<std::uint32_t>(integer(
        field(root, "limit"), 1, cell::max_legacy_drain_limit));
    if (!cell::digest_legacy_backlog_drain(request)) invalid();
    return request;
}

struct ConfigDocument {
    std::variant<cell::AuthorityProvisionRequest, cell::AdmissionReconfigureRequest,
                 AdmissionAuditScope, cell::LegacyBacklogDrainRequest> request;
};

inline ConfigDocument load_config_document(const std::filesystem::path& filename) {
    auto data = detail::read_bounded(filename, max_config_bytes, "provision.config_file");
    detail::UniqueKeys(data).check();
    boost::system::error_code ec;
    boost::json::parse_options options;
    options.max_depth = 4;
    const auto json = boost::json::parse(data, ec, {}, options);
    if (ec || !json.is_object()) detail::invalid();
    const auto* schema = json.as_object().if_contains("schema");
    if (!schema || !schema->is_int64()) detail::invalid();
    if (schema->as_int64() == 1) {
        auto config = parse_config(data);
        const auto key_path = config.key_file.is_absolute() ? config.key_file
                                                            : filename.parent_path() / config.key_file;
        config.request.signing_key.secret = parse_secret(
            detail::read_bounded(key_path, max_secret_bytes, "provision.secret_file"));
        detail::validate(config.request);
        return ConfigDocument{std::move(config.request)};
    }
    if (schema->as_int64() == 2) {
        return ConfigDocument{parse_reconfigure_config(data)};
    }
    if (schema->as_int64() == 3) {
        return ConfigDocument{parse_audit_config(data)};
    }
    if (schema->as_int64() == 4) {
        return ConfigDocument{parse_legacy_drain_config(data)};
    }
    detail::invalid();
}

struct Arguments {
    bool help{};
    std::filesystem::path config_file;
};
inline Arguments parse_arguments(std::span<const std::string_view> args) {
    if (args.size() == 1 && args[0] == "--help") return {true, {}};
    if (args.size() != 2 || args[0] != "--config" || args[1].empty() ||
        args[1].starts_with("--") || args[1].find('\0') != std::string_view::npos)
        throw ConfigError("provision.arguments");
    return {false, std::filesystem::path(std::u8string(args[1].begin(), args[1].end()))};
}

// Only fixed messages, typed scope, and confirmed entry counts may be disclosed. Never serialize
// Error.message, exception.what(), key references, file paths, secrets, or digests.
inline std::string report(std::string_view status, std::string_view code, std::string_view message,
                           const cell::AuthorityProvisionRequest* request = nullptr) {
    boost::json::object output;
    output["status"] = boost::json::string_view(status.data(), status.size());
    output["code"] = boost::json::string_view(code.data(), code.size());
    output["message"] = boost::json::string_view(message.data(), message.size());
    if (request) {
        output["scope"] = {{"tenant", request->tenant.str()}, {"partition", request->partition.value},
                            {"command", request->command.str()}, {"cell", request->cell.str()},
                            {"epoch", request->epoch.value}};
        if (status == "provisioned" || status == "replayed") {
            output["quota_count"] = request->quotas.size();
            output["admission_account_count"] = request->admission_accounts.size();
        }
    }
    return boost::json::serialize(output);
}
inline std::string unknown_report(const cell::AuthorityProvisionRequest& request) {
    return report("unknown", "cell.commit_unknown",
                  "Commit outcome unknown. Retry the same complete configuration and key material with the same command.",
                  &request);
}
inline std::string reconfigure_report(std::string_view status, std::string_view code,
                                      std::string_view message,
                                      const cell::AdmissionReconfigureRequest* request = nullptr) {
    boost::json::object output;
    output["status"] = boost::json::string_view(status.data(), status.size());
    output["code"] = boost::json::string_view(code.data(), code.size());
    output["message"] = boost::json::string_view(message.data(), message.size());
    if (request) {
        output["scope"] = {{"tenant", request->tenant.str()}, {"partition", request->partition.value},
                            {"command", request->command.str()}};
        if (status == "reconfigured" || status == "replayed")
            output["change_count"] = request->changes.size();
    }
    return boost::json::serialize(output);
}
inline std::string reconfigure_unknown_report(const cell::AdmissionReconfigureRequest& request) {
    return reconfigure_report("unknown", "cell.commit_unknown",
        "Commit outcome unknown. Retry the same complete configuration with the same command.", &request);
}
inline std::string audit_summary_report(const AdmissionAuditScope& scope,
                                        const cell::AdmissionAccountAudit& audit) {
    boost::json::object output;
    output["status"] = audit.clean() ? "clean" : "drift";
    output["code"] = audit.clean() ? "provision.ok" : "cell.admission_audit_drift";
    output["message"] = audit.clean()
        ? "Admission account audit is clean."
        : "Admission account audit found counter or input-byte drift.";
    output["scope"] = {{"tenant", scope.tenant.str()}, {"partition", scope.partition.value}};
    output["accounts"] = {{"total", audit.accounts}, {"retired", audit.retired_accounts},
                          {"pending", audit.pending_accounts},
                          {"pending_bytes", audit.pending_account_bytes}};
    output["receipts"] = {{"metered_pending", audit.metered_pending_receipts},
                          {"metered_pending_bytes", audit.metered_pending_bytes},
                          {"count_only_pending", audit.count_only_pending_receipts},
                          {"unmetered_pending", audit.unmetered_pending_receipts},
                          {"unmetered_pending_input_bytes", audit.unmetered_pending_input_bytes},
                          {"overdue_pending", audit.overdue_pending_receipts}};
    output["checks"] = {{"account_count_mismatch", audit.account_count_mismatches},
                        {"account_bytes_mismatch", audit.account_bytes_mismatches},
                        {"receipt_bytes_mismatch", audit.receipt_bytes_mismatches}};
    return boost::json::serialize(output);
}
inline std::string audit_error_report(const AdmissionAuditScope& scope, std::string_view code,
                                      std::string_view message) {
    boost::json::object output;
    output["status"] = "error";
    output["code"] = code;
    output["message"] = message;
    output["scope"] = {{"tenant", scope.tenant.str()}, {"partition", scope.partition.value}};
    return boost::json::serialize(output);
}
inline std::string drain_report(std::string_view status, std::string_view code,
                                std::string_view message,
                                const cell::LegacyBacklogDrainRequest& request,
                                const cell::LegacyBacklogDrainReport* report = nullptr) {
    boost::json::object output;
    output["status"] = boost::json::string_view(status.data(), status.size());
    output["code"] = boost::json::string_view(code.data(), code.size());
    output["message"] = boost::json::string_view(message.data(), message.size());
    output["scope"] = {{"tenant", request.tenant.str()},
                       {"partition", request.partition.value},
                       {"command", request.command.str()},
                       {"epoch", request.owner_epoch.value},
                       {"before_ms", request.before_ms},
                       {"retention_ms", request.retention_ms},
                       {"limit", request.limit}};
    if (report != nullptr) {
        output["counts"] = {{"scanned", report->scanned},
                            {"drained", report->drained},
                            {"skipped_evidence", report->skipped_evidence},
                            {"skipped", report->skipped},
                            {"deferred", report->deferred}};
    }
    return boost::json::serialize(output);
}
inline std::string drain_unknown_report(const cell::LegacyBacklogDrainRequest& request) {
    return drain_report("unknown", "cell.commit_unknown",
        "Commit outcome unknown. Retry the same complete configuration with the same command.",
        request);
}
inline std::string_view safe_rejection_code(std::string_view code) {
    for (const auto allowed : {"cell.invalid_authority", "cell.invalid_admission_change", "cell.identity_conflict",
             "cell.invalid_audit", "cell.invalid_legacy_drain", "cell.issuer_conflict",
             "cell.issuer_unverified", "cell.stale_owner", "cell.quota_conflict",
             "cell.schema_upgrade_required", "cell.admission_quota_conflict", "cell.admission_account_missing",
             "cell.admission_limit_below_usage", "cell.partition_missing", "cell.pool_exhausted",
             "cell.storage_corrupt"})
        if (code == allowed) return allowed;
    return "provision.not_committed";
}

} // namespace oly::app::provision

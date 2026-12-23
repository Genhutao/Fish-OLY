#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <oly/app/provision_config.hpp>

#include <cstdlib>
#include <iostream>
#include <string_view>
#include <variant>

namespace {
namespace provision = oly::app::provision;
constexpr int invalid_input = 2;
constexpr int not_committed = 3;
constexpr int unknown_commit = 4;
constexpr int audit_drift = 5;

int run(int argc, char** argv) {
    // Only two arguments are legal; bound argument collection before allocation.
    if (argc < 2 || argc > 3) throw provision::ConfigError("provision.arguments");
    std::array<std::string_view, 2> args{};
    for (int i = 1; i < argc; ++i) args[static_cast<std::size_t>(i - 1)] = argv[i];
    const auto options = provision::parse_arguments(
        std::span<const std::string_view>(args.data(), static_cast<std::size_t>(argc - 1)));
    if (options.help) {
        std::cout << "Usage: oly-provision --config <file> | --help\n"
                     "Explicit PostgreSQL control-plane operation; does not create credentials.\n"
                     "Schema 1 requires tenant, partition, command, cell, epoch, issuer, quotas.\n"
                     "issuer requires generation, issue_from_ms, issue_until_ms, max_window_ms, key_reference, key_file.\n"
                     "quotas contains {principal, unit, limit_amount}; at most 64 entries.\n"
                     "Optional admission_accounts defaults to [] and allows up to 64 entries with unique principals.\n"
                     "Each entry requires principal and max_pending. Optional max_pending_bytes requires migration 0014.\n"
                     "Omitting it preserves existing caps and creates new accounts without a byte limit.\n"
                     "Both limits require JSON integers in [0, 9223372036854775807] when present. null is invalid.\n"
                     "Config is strict JSON, at most 64 KiB; unknown and duplicate fields are rejected.\n"
                     "key_file contains 64 hex digits with optional LF or CRLF; relative paths use the config directory.\n"
                     "DSN is read only from OLY_PROVISION_DSN. Commands must be explicit and stable across retries.\n"
                     "On unknown, retry the same complete intent, command, and key material.\n"
                     "Schema 2 reconfigures existing admission accounts: tenant, partition, command, changes[].\n"
                     "Each change requires principal, max_pending, max_pending_bytes (integer or null), retired,\n"
                     "expected_max_pending, expected_max_pending_bytes (integer or null), expected_retired.\n"
                     "Schema 2 requires migration 0015. New limits must cover current pending usage; retired\n"
                     "accounts refuse new admissions while existing commands still drain. It creates no credentials.\n"
                     "Schema 3 audits admission counters/backlog read-only: tenant, partition. It reports only\n"
                     "aggregates and drift counts; it never modifies state or prints principal/command identities.\n"
                     "Schema 4 drains historical undated legacy pending commands (migration 0034): tenant, partition,\n"
                     "command, epoch, before_ms, retention_ms, limit (1..64). It terminalizes only evidence-free\n"
                     "requests and returns stored counts on exact replay. Requires migration 0034.\n"
                     "Use a dedicated admin DSN for writes; runtime least-privilege roles use a separate script.\n"
                     "Exit: 0 clean/confirmed/replayed, 2 input, 3 not committed/open/audit failure, 4 unknown,\n"
                     "5 audit drift.\n";
        return 0;
    }

    auto document = provision::load_config_document(options.config_file);
    const char* dsn = std::getenv("OLY_PROVISION_DSN");
    if (!dsn || !*dsn) throw provision::ConfigError("provision.dsn_required");
    oly::cell::PostgresStoreOptions store_options;
    store_options.connection_string = dsn;

    if (auto* request = std::get_if<oly::cell::AuthorityProvisionRequest>(&document.request)) {
        auto opened = oly::cell::PostgresCellStore::open(store_options);
        if (!opened) {
            std::cerr << provision::report("error", "provision.open_failed", "Database open failed.", request) << '\n';
            return not_committed;
        }
        // Once the write seam is entered, unexpected exceptions are conservative unknowns.
        // A thrown exception must never be interpreted as proof that COMMIT did not happen.
        try {
            const auto outcome = (*opened)->provision_authority(*request);
            if (const auto* confirmed = std::get_if<oly::cell::AuthorityProvisioned>(&outcome)) {
                std::cout << provision::report(confirmed->replayed ? "replayed" : "provisioned", "provision.ok",
                                              "Authority provisioning confirmed.", request) << '\n';
                return 0;
            }
            if (std::holds_alternative<oly::cell::AuthorityProvisionUnknown>(outcome)) {
                std::cerr << provision::unknown_report(*request) << '\n';
                return unknown_commit;
            }
            const auto& rejected = std::get<oly::cell::NotCommitted>(outcome);
            std::cerr << provision::report("not_committed", provision::safe_rejection_code(rejected.reason.code),
                                           "Authority provisioning was not committed.", request) << '\n';
            return not_committed;
        } catch (...) {
            std::cerr << provision::unknown_report(*request) << '\n';
            return unknown_commit;
        }
    }

    if (auto* scope = std::get_if<provision::AdmissionAuditScope>(&document.request)) {
        auto opened = oly::cell::PostgresCellStore::open(store_options);
        if (!opened) {
            std::cerr << provision::audit_error_report(
                *scope, "provision.open_failed", "Database open failed.") << '\n';
            return not_committed;
        }
        try {
            auto audit = (*opened)->audit_admission_accounts(scope->tenant, scope->partition);
            if (!audit) {
                std::cerr << provision::audit_error_report(
                    *scope, provision::safe_rejection_code(audit.error().code),
                    "Admission account audit could not complete.") << '\n';
                return not_committed;
            }
            const auto summary = provision::audit_summary_report(*scope, *audit);
            if (audit->clean()) {
                std::cout << summary << '\n';
                return 0;
            }
            std::cerr << summary << '\n';
            return audit_drift;
        } catch (...) {
            std::cerr << provision::audit_error_report(
                *scope, "provision.internal", "Admission account audit could not complete.") << '\n';
            return not_committed;
        }
    }

    if (auto* drain = std::get_if<oly::cell::LegacyBacklogDrainRequest>(&document.request)) {
        auto opened = oly::cell::PostgresCellStore::open(store_options);
        if (!opened) {
            std::cerr << provision::drain_report("error", "provision.open_failed",
                                                 "Database open failed.", *drain) << '\n';
            return not_committed;
        }
        try {
            const auto outcome = (*opened)->drain_legacy_backlog(*drain);
            if (const auto* done = std::get_if<oly::cell::LegacyBacklogDrainReport>(&outcome)) {
                std::cout << provision::drain_report(
                    done->replayed ? "replayed" : "drained", "provision.ok",
                    done->replayed ? "Legacy backlog drain replayed."
                                   : "Legacy backlog drain confirmed.",
                    *drain, done) << '\n';
                return 0;
            }
            if (std::holds_alternative<oly::cell::LegacyBacklogDrainUnknown>(outcome)) {
                std::cerr << provision::drain_unknown_report(*drain) << '\n';
                return unknown_commit;
            }
            const auto& rejected = std::get<oly::cell::NotCommitted>(outcome);
            std::cerr << provision::drain_report(
                "not_committed", provision::safe_rejection_code(rejected.reason.code),
                "Legacy backlog drain was not committed.", *drain) << '\n';
            return not_committed;
        } catch (...) {
            std::cerr << provision::drain_unknown_report(*drain) << '\n';
            return unknown_commit;
        }
    }

    const auto& request = std::get<oly::cell::AdmissionReconfigureRequest>(document.request);
    auto opened = oly::cell::PostgresCellStore::open(store_options);
    if (!opened) {
        std::cerr << provision::reconfigure_report("error", "provision.open_failed",
                                                   "Database open failed.", &request) << '\n';
        return not_committed;
    }
    try {
        const auto outcome = (*opened)->reconfigure_admission_accounts(request);
        if (const auto* confirmed = std::get_if<oly::cell::AdmissionReconfigured>(&outcome)) {
            std::cout << provision::reconfigure_report(
                confirmed->replayed ? "replayed" : "reconfigured", "provision.ok",
                "Admission account reconfiguration confirmed.", &request) << '\n';
            return 0;
        }
        if (std::holds_alternative<oly::cell::AdmissionReconfigureUnknown>(outcome)) {
            std::cerr << provision::reconfigure_unknown_report(request) << '\n';
            return unknown_commit;
        }
        const auto& rejected = std::get<oly::cell::NotCommitted>(outcome);
        std::cerr << provision::reconfigure_report(
            "not_committed", provision::safe_rejection_code(rejected.reason.code),
            "Admission account reconfiguration was not committed.", &request) << '\n';
        return not_committed;
    } catch (...) {
        std::cerr << provision::reconfigure_unknown_report(request) << '\n';
        return unknown_commit;
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const provision::ConfigError& error) {
        std::cerr << provision::report("error", error.code(), "Invalid provisioning input or unreadable input file.") << '\n';
        return invalid_input;
    } catch (...) {
        // Do not disclose filesystem, Boost, libpq, or standard exception text.
        std::cerr << "{\"status\":\"error\",\"code\":\"provision.internal\",\"message\":\"Provisioning could not complete.\"}\n";
        return not_committed;
    }
}

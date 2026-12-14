#include "oly/cell_svc/task_result_codec.hpp"
#include "oly/cell/commit_batch_codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace oly::cell_svc {
namespace {
using namespace cell;

// One field list serves both directions; no identity normalization or signing.
template <class A, class T>
void fields(A& a, T& v) {
    using V = std::remove_cv_t<T>;
    if constexpr (std::is_same_v<V, TaskKnownResult>)
        a(v.claim, v.intent, v.completion);
    else if constexpr (std::is_same_v<V, TaskResultRecord>)
        a(v.claim, v.codec_version, v.payload, v.payload_digest);
    else if constexpr (std::is_same_v<V, InstallCandidateRef>)
        a(v.id, v.batch_digest);
    else if constexpr (std::is_same_v<V, TaskInstallSuccessorBinding>)
        a(v.predecessor, v.successor);
    else if constexpr (std::is_same_v<V, TaskClaim>)
        a(v.task, v.generation, v.claim_until, v.evidence);
    else if constexpr (std::is_same_v<V, TaskRecord>)
        a(v.id, v.stream, v.origin, v.state, v.generation, v.attempt, v.ready_at,
          v.execution_deadline, v.ticket, v.input);
    else if constexpr (std::is_same_v<V, StreamKey>)
        a(v.tenant, v.stream);
    else if constexpr (std::is_same_v<V, CommitEvidence>)
        a(v.level, v.database_instance, v.role_generation, v.commit_position);
    else if constexpr (std::is_same_v<V, TaskClaimRef>)
        a(v.task, v.stream, v.epoch, v.generation, v.attempt);
    else if constexpr (std::is_same_v<V, TaskDispatchIntent>)
        a(v.claim, v.supplier, v.effect_key, v.supplier_supports_idempotency);
    else if constexpr (std::is_same_v<V, TaskCompletion>)
        a(v.kind, v.task, v.stream, v.generation, v.result, v.reason);
    else if constexpr (std::is_same_v<V, CommitBatch>)
        a(v.identity, v.digest, v.guard, v.now, v.terminal_state, v.result_code,
          v.result, v.retain_until, v.lifecycle, v.current_state, v.facts, v.acl,
          v.tasks, v.outbox, v.reservations, v.settlements);
    else if constexpr (std::is_same_v<V, CommandIdentity>)
        a(v.format, v.key, v.issuer_generation, v.issued_at, v.admission_until,
          v.authentication);
    else if constexpr (std::is_same_v<V, CommandKey>)
        a(v.resource, v.principal, v.action, v.command);
    else if constexpr (std::is_same_v<V, ContentId>)
        a(v.bytes);
    else if constexpr (std::is_same_v<V, RequestDigest>)
        a(v.version, v.hash);
    else if constexpr (std::is_same_v<V, CommitGuard>)
        a(v.partition, v.epoch, v.expected, v.required_permissions);
    else if constexpr (std::is_same_v<V, StreamVersion>)
        a(v.head, v.state, v.policy, v.acl);
    else if constexpr (std::is_same_v<V, FactDraft>)
        a(v.event, v.schema_version, v.kind, v.payload, v.caused_by);
    else if constexpr (std::is_same_v<V, AclChange>)
        a(v.principal, v.permissions);
    else if constexpr (std::is_same_v<V, OutboxRecord>)
        a(v.id, v.stream, v.origin, v.state, v.task, v.generation, v.effect_key,
          v.payload);
    else if constexpr (std::is_same_v<V, ChargeReservation>)
        a(v.ticket, v.principal, v.unit, v.amount);
    else if constexpr (std::is_same_v<V, ChargeSettlement>)
        a(v.ticket, v.state, v.actual);
    else if constexpr (std::is_same_v<V, Error>)
        a(v.code, v.message);
    else
        static_assert(!sizeof(V), "Missing task result wire field list");
}

template <class E> constexpr unsigned enum_max() {
    if constexpr (std::is_same_v<E, TaskState>) return 5;
    else if constexpr (std::is_same_v<E, CommandState>) return 5;
    else if constexpr (std::is_same_v<E, OutboxState>) return 4;
    else if constexpr (std::is_same_v<E, ReservationState>) return 2;
    else if constexpr (std::is_same_v<E, Durability>) return 1;
    else if constexpr (std::is_same_v<E, Lifecycle>) return 2;
    else if constexpr (std::is_same_v<E, TaskCompletion::Kind>) return 1;
    else static_assert(!sizeof(E), "Missing enum wire domain");
}

// Exact minimum encoded item sizes (all variable fields empty/absent).
template <class T> constexpr std::size_t minimum_item_bytes() {
    if constexpr (std::is_same_v<T, FactDraft>) return 29;
    else if constexpr (std::is_same_v<T, AclChange>) return 24;
    else if constexpr (std::is_same_v<T, TaskRecord>) return 95;
    else if constexpr (std::is_same_v<T, OutboxRecord>) return 82;
    else if constexpr (std::is_same_v<T, ChargeReservation>) return 44;
    else if constexpr (std::is_same_v<T, ChargeSettlement>) return 18;
    else static_assert(!sizeof(T), "Missing vector wire size");
}
template <class T> constexpr std::size_t count_limit() {
    if constexpr (std::is_same_v<T, FactDraft>) return max_commit_facts;
    else return 1024; // validate_batch contract for the other five vectors
}

struct Writer {
    std::vector<std::byte>* output{}; // nullptr performs allocation-free preflight
    std::size_t size{};
    const char* error{};
    std::size_t limit{max_task_result_payload_bytes};
    std::span<const std::byte> expected{}; // Optional allocation-free canonical comparison.

    void raw(std::span<const std::byte> bytes) {
        if (error) return;
        if (bytes.size() > limit - size) {
            error = "cell_svc.task_result_too_large";
            return;
        }
        if (!expected.empty() && (size > expected.size() ||
            bytes.size() > expected.size() - size ||
            !std::equal(bytes.begin(), bytes.end(), expected.begin() + size))) {
            error = "cell_svc.task_result_scope";
            return;
        }
        size += bytes.size();
        if (output) output->insert(output->end(), bytes.begin(), bytes.end());
    }
    template <class U> void integer(U v) {
        std::array<std::byte, sizeof(U)> bytes{};
        for (std::size_t i = bytes.size(); i != 0; --i) {
            bytes[i - 1] = static_cast<std::byte>(v & 0xffu);
            v >>= 8;
        }
        raw(bytes);
    }
    template <class... T> void operator()(const T&... v) { (one(v), ...); }
    void one(bool v) { integer(static_cast<std::uint8_t>(v)); }
    void one(std::int64_t v) { integer(std::bit_cast<std::uint64_t>(v)); }
    void one(std::uint32_t v) { integer(v); }
    void one(std::uint64_t v) { integer(v); }
    template <std::size_t N> void one(const std::array<std::byte, N>& v) { raw(v); }
    template <class Tag> void one(const UlidId<Tag>& v) { raw(v.bytes()); }
    template <class Tag, class Rep> void one(Number<Tag, Rep> v) { one(v.value); }
    void blob(std::span<const std::byte> v) {
        if (error) return;
        if (limit - size < 4 ||
            v.size() > limit - size - 4) {
            error = "cell_svc.task_result_too_large";
            return;
        }
        integer(static_cast<std::uint32_t>(v.size()));
        raw(v);
    }
    void one(const std::string& v) {
        blob(std::as_bytes(std::span<const char>(v.data(), v.size())));
    }
    void one(const std::vector<std::byte>& v) { blob(v); }
    template <class T> void one(const std::optional<T>& v) {
        one(v.has_value());
        if (v && !error) one(*v);
    }
    template <class T> void one(const std::vector<T>& v) {
        if (error) return;
        if (v.size() > count_limit<T>()) {
            error = "cell_svc.task_result_count";
            return;
        }
        integer(static_cast<std::uint32_t>(v.size()));
        for (const auto& item : v) {
            if (error) break;
            one(item);
        }
    }
    template <class T> void one(const T& v) {
        if (error) return;
        if constexpr (std::is_enum_v<T>) {
            const auto n = static_cast<std::underlying_type_t<T>>(v);
            if (n < 0 || static_cast<unsigned>(n) > enum_max<T>())
                error = "cell_svc.task_result_enum";
            else integer(static_cast<std::uint8_t>(n));
        } else fields(*this, v);
    }
};

struct Reader {
    std::span<const std::byte> remaining;
    const char* error{};
    bool preflight{}; // Traverse every length/tag without constructing owned payloads.

    void one(TaskResultRecord& v);

    bool need(std::size_t n) {
        if (error) return false;
        if (n <= remaining.size()) return true;
        error = "cell_svc.task_result_truncated";
        return false;
    }
    template <class U> U integer() {
        U v{};
        if (!need(sizeof(U))) return v;
        for (auto b : remaining.first(sizeof(U)))
            v = static_cast<U>((v << 8) | std::to_integer<unsigned>(b));
        remaining = remaining.subspan(sizeof(U));
        return v;
    }
    template <class... T> void operator()(T&... v) { (one(v), ...); }
    void one(bool& v) {
        auto n = integer<std::uint8_t>();
        if (n > 1) error = "cell_svc.task_result_tag";
        v = n == 1;
    }
    void one(std::int64_t& v) { v = std::bit_cast<std::int64_t>(integer<std::uint64_t>()); }
    void one(std::uint32_t& v) { v = integer<std::uint32_t>(); }
    void one(std::uint64_t& v) { v = integer<std::uint64_t>(); }
    template <std::size_t N> void one(std::array<std::byte, N>& v) {
        if (!need(N)) return;
        std::copy_n(remaining.begin(), N, v.begin());
        remaining = remaining.subspan(N);
    }
    template <class Tag> void one(UlidId<Tag>& v) {
        Ulid::Bytes bytes{};
        one(bytes);
        if (!error) v = UlidId<Tag>::from_bytes(bytes);
    }
    template <class Tag, class Rep> void one(Number<Tag, Rep>& v) { one(v.value); }
    std::span<const std::byte> blob() {
        const auto n = integer<std::uint32_t>();
        if (!need(n)) return {};
        auto bytes = remaining.first(n);
        remaining = remaining.subspan(n);
        return bytes;
    }
    void one(std::string& v) {
        const auto bytes = blob();
        if (!error && !preflight && !bytes.empty())
            v.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    void one(std::vector<std::byte>& v) {
        const auto bytes = blob();
        if (!error && !preflight) v.assign(bytes.begin(), bytes.end());
    }
    template <class T> void one(std::optional<T>& v) {
        bool present{};
        one(present);
        if (!error && present) {
            // Match vector decoding: explicit Number defaults require default
            // initialization. Read every field before publishing the owned value.
            T item;
            one(item);
            if (!error && !preflight) v = std::move(item);
        }
    }
    template <class T> void one(std::vector<T>& v) {
        const auto n = integer<std::uint32_t>();
        if (error) return;
        if (n > count_limit<T>() || n > remaining.size() / minimum_item_bytes<T>()) {
            error = "cell_svc.task_result_count";
            return;
        }
        // No reserve/resize on an untrusted count. Only fully read items grow v.
        for (std::uint32_t i = 0; i < n && !error; ++i) {
            // Default initialization accepts explicit Number defaults in aggregates.
            // one() reads every field; only a fully decoded item is moved into v.
            T item;
            one(item);
            if (!error && !preflight) v.push_back(std::move(item));
        }
    }
    template <class T> void one(T& v) {
        if (error) return;
        if constexpr (std::is_enum_v<T>) {
            const auto n = integer<std::uint8_t>();
            if (!error && n > enum_max<T>()) error = "cell_svc.task_result_enum";
            if (!error) v = static_cast<T>(n);
        } else fields(*this, v);
    }
};

Result<void> validate(const TaskKnownResult& v) {
    const auto& t = v.claim.task;
    const auto& r = v.intent.claim;
    const auto& c = v.completion;
    const auto& b = c.result;
    if (c.kind != TaskCompletion::Kind::delivered && c.kind != TaskCompletion::Kind::rejected)
        return unexpected(err("cell_svc.task_result_enum"));
    if (t.id.is_nil() || t.stream.tenant.is_nil() || t.stream.stream.is_nil() ||
        t.generation != v.claim.generation || r.task != t.id || r.stream != t.stream ||
        r.generation != v.claim.generation || r.attempt != t.attempt ||
        c.task != t.id || c.stream != t.stream || c.generation != v.claim.generation ||
        b.identity.key.resource != t.stream || b.identity.key.command != t.origin ||
        b.guard.epoch != r.epoch)
        return unexpected(err("cell_svc.task_result_scope"));
    // A pure prepare rejection has no outbound supplier/effect; its claim is still complete.
    if (c.kind == TaskCompletion::Kind::delivered &&
        (v.intent.supplier.empty() || v.intent.effect_key.empty()))
        return unexpected(err("cell_svc.task_result_intent"));
    return validate_batch(b); // Structural contract only, never authority or fresh admission.
}

constexpr std::array<std::byte, 4> magic{
    std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'R'}};
constexpr std::array<std::byte, 4> recovery_magic{
    std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'C'}};

// Also used on the nested immutable journal payload before any recovery allocation.
const char* preflight_original(std::span<const std::byte> payload) {
    if (payload.size() > max_task_result_payload_bytes)
        return "cell_svc.task_result_too_large";
    Reader reader{payload, nullptr, true};
    std::array<std::byte, 4> marker{};
    std::uint32_t version{}, schema{};
    reader(marker, version, schema);
    if (reader.error) return reader.error;
    if (marker != magic || version != task_result_codec_version || schema != cell_schema_version)
        return "cell_svc.task_result_version";
    TaskKnownResult scratch;
    reader(scratch);
    if (reader.error) return reader.error;
    return reader.remaining.empty() ? nullptr : "cell_svc.task_result_trailing";
}

void Reader::one(TaskResultRecord& v) {
    (*this)(v.claim, v.codec_version);
    const auto bytes = blob();
    if (error) return;
    if (v.codec_version != task_result_codec_version) {
        error = "cell_svc.task_result_version";
        return;
    }
    if (const auto* invalid = preflight_original(bytes)) {
        error = invalid;
        return;
    }
    one(v.payload_digest);
    if (!error && !preflight) v.payload.assign(bytes.begin(), bytes.end());
}

constexpr std::uint32_t recovery_v1 = 1;
constexpr std::size_t successor_binding_bytes = 2 * (16 + 32);
static_assert(116 + successor_binding_bytes <= 256);

std::uint32_t recovery_version(const TaskKnownResult& v) {
    return v.successor_binding ? task_result_recovery_codec_version : recovery_v1;
}
bool valid_binding_refs(const TaskInstallSuccessorBinding& binding) {
    return !binding.predecessor.id.is_nil() && !binding.predecessor.batch_digest.is_nil() &&
           !binding.successor.id.is_nil() && !binding.successor.batch_digest.is_nil() &&
           binding.predecessor != binding.successor;
}

template <class A, class T> void recovery_fields(A& a, T& v) {
    a(v.claim, v.intent, v.completion, v.journal_record, v.journal_confirmed,
      v.pending_install_confirmation, v.requires_revalidation);
    // Version 2 implies presence; the fixed binding has no optional tag.
    if (v.successor_binding) a(*v.successor_binding);
}

// Bounds each independently owned component as well as the complete recovery frame.
const char* measure_recovery(const TaskKnownResult& v, std::size_t& size) {
    if (v.successor_binding && (!v.journal_record || !v.pending_install_confirmation ||
        !valid_binding_refs(*v.successor_binding))) return "cell_svc.task_result_scope";
    Writer original;
    original(magic, task_result_codec_version, cell_schema_version, v);
    if (original.error) return original.error;
    if (v.journal_record) {
        if (v.journal_record->codec_version != task_result_codec_version)
            return "cell_svc.task_result_version";
        if (const auto* invalid = preflight_original(v.journal_record->payload)) return invalid;
    }
    if (v.pending_install_confirmation) {
        // A successor reference hashes canonical OLYB, including its 12-byte header.
        // Keep that existing component cap during allocation-free sizing as well.
        Writer pending{nullptr, v.successor_binding ? 12u : 0u, nullptr,
                       v.successor_binding ? max_commit_batch_payload_bytes
                                           : max_task_result_payload_bytes};
        pending(*v.pending_install_confirmation);
        if (pending.error) return pending.error;
    }
    Writer measure{nullptr, 0, nullptr, max_task_result_recovery_record_bytes};
    measure(recovery_magic, recovery_version(v), cell_schema_version);
    recovery_fields(measure, v);
    size = measure.size;
    return measure.error;
}

const char* read_recovery(Reader& reader, TaskKnownResult& v) {
    std::array<std::byte, 4> marker{};
    std::uint32_t version{}, schema{};
    reader(marker, version, schema);
    if (reader.error) return reader.error;
    if (marker != recovery_magic ||
        (version != recovery_v1 && version != task_result_recovery_codec_version) ||
        schema != cell_schema_version) return "cell_svc.task_result_version";
    const auto original_start = reader.remaining.size();
    reader(v);
    if (reader.error) return reader.error;
    if (original_start - reader.remaining.size() > max_task_result_payload_bytes - 12)
        return "cell_svc.task_result_too_large";
    // Retain presence tags even during allocation-free preflight: optional decoding
    // deliberately does not publish owned values in that pass.
    bool has_journal{};
    reader(has_journal);
    if (reader.error) return reader.error;
    if (has_journal) {
        TaskResultRecord record;
        reader(record);
        if (reader.error) return reader.error;
        if (!reader.preflight) v.journal_record = std::move(record);
    }
    reader(v.journal_confirmed);
    const auto pending_start = reader.remaining.size();
    bool has_pending{};
    reader(has_pending);
    if (reader.error) return reader.error;
    if (has_pending) {
        CommitBatch batch;
        reader(batch);
        if (reader.error) return reader.error;
        if (!reader.preflight) v.pending_install_confirmation = std::move(batch);
    }
    const auto pending_bytes = pending_start - reader.remaining.size();
    const auto pending_limit = version == task_result_recovery_codec_version
        ? max_commit_batch_payload_bytes - 12 : max_task_result_payload_bytes;
    if (pending_bytes > pending_limit + 1)
        return "cell_svc.task_result_too_large";
    reader(v.requires_revalidation);
    if (reader.error) return reader.error;
    if (version == task_result_recovery_codec_version) {
        TaskInstallSuccessorBinding binding;
        reader(binding);
        if (reader.error) return reader.error;
        if (!has_journal || !has_pending || !valid_binding_refs(binding))
            return "cell_svc.task_result_scope";
        if (!reader.preflight) v.successor_binding = std::move(binding);
    }
    return reader.remaining.empty() ? nullptr : "cell_svc.task_result_trailing";
}

bool same_result_scope(const TaskClaimRef& a, const TaskClaimRef& b) {
    // The journal's write epoch is current authority, not the original dispatch epoch.
    return a.task == b.task && a.stream == b.stream && a.generation == b.generation &&
           a.attempt == b.attempt;
}
Result<void> validate_recovery(const TaskKnownResult& v) {
    if (auto valid = validate(v); !valid) return valid;
    const auto& original = v.completion.result;
    if (v.pending_install_confirmation) {
        const auto& fresh = *v.pending_install_confirmation;
        const auto& identity = fresh.identity;
        const auto& expected = original.identity;
        if (identity.key != expected.key || identity.format != expected.format ||
            identity.issuer_generation != expected.issuer_generation ||
            identity.issued_at != expected.issued_at || identity.admission_until != expected.admission_until ||
            identity.authentication != expected.authentication || fresh.digest != original.digest)
            return unexpected(err("cell_svc.task_result_scope"));
        // Never validate a fresh batch as original evidence: its epoch, versions,
        // facts, results and timestamps are independently preserved.
        if (auto valid = validate_batch(fresh); !valid) return valid;
    }
    if (v.journal_record) {
        const auto& record = *v.journal_record;
        if (record.codec_version != task_result_codec_version)
            return unexpected(err("cell_svc.task_result_version"));
        if (!same_result_scope(record.claim, v.intent.claim) || record.claim.epoch.value <= 0)
            return unexpected(err("cell_svc.task_result_scope"));
        if (sha256(record.payload) != record.payload_digest)
            return unexpected(err("cell_svc.task_result_digest"));
        // Compare canonical wire bytes without allocating a second original result.
        // Structural preflight already established that record.payload is valid OLYR.
        Writer canonical{nullptr, 0, nullptr, max_task_result_payload_bytes, record.payload};
        canonical(magic, task_result_codec_version, cell_schema_version, v);
        if (canonical.error || canonical.size != record.payload.size())
            return unexpected(err("cell_svc.task_result_scope"));
    }
    if (v.successor_binding) {
        const auto& binding = *v.successor_binding;
        if (!v.journal_record || !v.pending_install_confirmation || !valid_binding_refs(binding))
            return unexpected(err("cell_svc.task_result_scope"));
        const auto& claim = v.journal_record->claim;
        const TaskResultKey key{claim.stream, claim.task, claim.generation, claim.attempt};
        // This is the same full-key/canonical OLYB reference used by the candidate
        // store. Never infer the predecessor from original completion bytes.
        auto successor = install_candidate_ref(key, *v.pending_install_confirmation);
        if (!successor) return unexpected(successor.error());
        if (*successor != binding.successor)
            return unexpected(err("cell_svc.task_result_scope"));
    }
    return {};
}

} // namespace

Result<std::vector<std::byte>> encode_task_known_result(const TaskKnownResult& value) {
    try {
        Writer measure;
        measure(magic, task_result_codec_version, cell::cell_schema_version, value);
        if (measure.error) return unexpected(err(measure.error));
        if (auto valid = validate(value); !valid) return unexpected(valid.error());
        std::vector<std::byte> bytes;
        bytes.reserve(measure.size);
        Writer writer{&bytes};
        writer(magic, task_result_codec_version, cell::cell_schema_version, value);
        if (writer.error) return unexpected(err(writer.error));
        return bytes;
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell_svc.task_result_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell_svc.task_result_too_large"));
    }
}

Result<TaskKnownResult> decode_task_known_result(std::span<const std::byte> payload) {
    if (payload.size() > max_task_result_payload_bytes)
        return unexpected(err("cell_svc.task_result_too_large"));
    try {
        Reader reader{payload};
        std::array<std::byte, 4> marker{};
        std::uint32_t version{}, schema{};
        reader(marker, version, schema);
        if (reader.error) return unexpected(err(reader.error));
        if (marker != magic || version != task_result_codec_version || schema != cell::cell_schema_version)
            return unexpected(err("cell_svc.task_result_version"));
        TaskKnownResult value;
        reader(value);
        if (reader.error) return unexpected(err(reader.error));
        if (!reader.remaining.empty()) return unexpected(err("cell_svc.task_result_trailing"));
        if (auto valid = validate(value); !valid) return unexpected(valid.error());
        return value;
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell_svc.task_result_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell_svc.task_result_too_large"));
    }
}

Result<std::size_t> measure_task_result_recovery_record(const TaskKnownResult& value) {
    std::size_t size{};
    if (const auto* invalid = measure_recovery(value, size)) return unexpected(err(invalid));
    return size;
}

Result<void> preflight_task_result_recovery_record(std::span<const std::byte> payload) {
    if (payload.size() > max_task_result_recovery_record_bytes)
        return unexpected(err("cell_svc.task_result_too_large"));
    TaskKnownResult scratch;
    Reader reader{payload, nullptr, true};
    if (const auto* invalid = read_recovery(reader, scratch)) return unexpected(err(invalid));
    return {};
}

Result<void> validate_task_result_recovery_record(const TaskKnownResult& value) {
    try {
        std::size_t size{};
        if (const auto* invalid = measure_recovery(value, size)) return unexpected(err(invalid));
        return validate_recovery(value);
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell_svc.task_result_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell_svc.task_result_too_large"));
    }
}

Result<std::vector<std::byte>> encode_task_result_recovery_record(const TaskKnownResult& value) {
    try {
        std::size_t size{};
        if (const auto* invalid = measure_recovery(value, size)) return unexpected(err(invalid));
        if (auto valid = validate_recovery(value); !valid) return unexpected(valid.error());
        std::vector<std::byte> bytes;
        bytes.reserve(size);
        Writer writer{&bytes, 0, nullptr, max_task_result_recovery_record_bytes};
        writer(recovery_magic, recovery_version(value), cell_schema_version);
        recovery_fields(writer, value);
        if (writer.error) return unexpected(err(writer.error));
        return bytes;
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell_svc.task_result_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell_svc.task_result_too_large"));
    }
}

Result<TaskKnownResult> decode_task_result_recovery_record(std::span<const std::byte> payload) {
    if (payload.size() > max_task_result_recovery_record_bytes)
        return unexpected(err("cell_svc.task_result_too_large"));
    try {
        // Complete structural pass, including nested journal evidence, before any
        // string/vector allocation or validate_batch/SHA-256 scratch allocation.
        if (auto valid = preflight_task_result_recovery_record(payload); !valid)
            return unexpected(valid.error());
        TaskKnownResult value;
        Reader reader{payload};
        if (const auto* invalid = read_recovery(reader, value)) return unexpected(err(invalid));
        if (auto valid = validate_recovery(value); !valid) return unexpected(valid.error());
        return value;
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell_svc.task_result_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell_svc.task_result_too_large"));
    }
}

} // namespace oly::cell_svc

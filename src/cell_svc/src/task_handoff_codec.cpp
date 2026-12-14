#include "oly/cell_svc/task_handoff_codec.hpp"

#include "oly/cell_svc/task_result_codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <new>
#include <stdexcept>
#include <utility>

namespace oly::cell_svc {
namespace {

constexpr std::array<std::byte, 4> magic{
    std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'H'}};
constexpr std::size_t checksum_bytes = 32;
constexpr std::size_t claim_ref_bytes = 72;
constexpr std::size_t minimum_frame_bytes = 124;
constexpr const char* scope_error = "cell_svc.task_handoff_scope";
constexpr const char* size_error = "cell_svc.task_handoff_too_large";

template <class Snapshot> bool valid_header(const Snapshot& v) {
    return !v.store_namespace.is_nil() && !v.handoff_id.is_nil() &&
           v.partition.value < cell::virtual_partition_count && v.source_epoch.value > 0;
}
bool valid_ref(const cell::TaskClaimRef& r, cell::PartitionId partition) {
    return !r.task.is_nil() && !r.stream.tenant.is_nil() && !r.stream.stream.is_nil() &&
           cell::partition_for(r.stream) == partition && r.epoch.value > 0 &&
           r.generation.value > 0 && r.attempt.value >= 0;
}
bool valid_result_scope(const TaskKnownResult& v, cell::PartitionId partition) {
    if (!valid_ref(v.intent.claim, partition) ||
        cell::partition_for(v.claim.task.stream) != partition ||
        cell::partition_for(v.completion.stream) != partition ||
        v.completion.result.guard.partition != partition) return false;
    if (v.journal_record && !valid_ref(v.journal_record->claim, partition)) return false;
    if (v.pending_install_confirmation &&
        (v.pending_install_confirmation->guard.partition != partition ||
         cell::partition_for(v.pending_install_confirmation->identity.key.resource) != partition))
        return false;
    return true;
}

struct Writer {
    std::vector<std::byte>& bytes;
    void raw(std::span<const std::byte> v) { bytes.insert(bytes.end(), v.begin(), v.end()); }
    template <class U> void integer(U v) {
        for (std::size_t i = sizeof(U); i > 0; --i)
            bytes.push_back(static_cast<std::byte>((v >> ((i - 1) * 8)) & 255u));
    }
    void number(std::int64_t v) { integer(std::bit_cast<std::uint64_t>(v)); }
    void string(const std::string& v) {
        integer(static_cast<std::uint32_t>(v.size()));
        raw(std::as_bytes(std::span<const char>(v.data(), v.size())));
    }
    void ref(const cell::TaskClaimRef& v) {
        raw(v.task.bytes()); raw(v.stream.tenant.bytes()); raw(v.stream.stream.bytes());
        number(v.epoch.value); number(v.generation.value); number(v.attempt.value);
    }
};

struct Reader {
    std::span<const std::byte> remaining;
    const char* error{};
    std::span<const std::byte> take(std::size_t n) {
        if (error) return {};
        if (n > remaining.size()) { error = "cell_svc.task_handoff_truncated"; return {}; }
        const auto out = remaining.first(n);
        remaining = remaining.subspan(n);
        return out;
    }
    template <class U> U integer() {
        const auto bytes = take(sizeof(U));
        U v{};
        for (const auto b : bytes) v = static_cast<U>((v << 8) | std::to_integer<unsigned>(b));
        return v;
    }
    std::int64_t number() { return std::bit_cast<std::int64_t>(integer<std::uint64_t>()); }
    template <class Id> Id id() {
        Ulid::Bytes bytes{};
        const auto data = take(bytes.size());
        if (!error) std::copy(data.begin(), data.end(), bytes.begin());
        return Id::from_bytes(bytes);
    }
    ContentId hash() {
        ContentId v;
        const auto data = take(v.bytes.size());
        if (!error) std::copy(data.begin(), data.end(), v.bytes.begin());
        return v;
    }
    std::span<const std::byte> string(std::size_t maximum) {
        const auto length = integer<std::uint32_t>();
        if (!error && length > maximum) { error = size_error; return {}; }
        return take(length);
    }
    cell::TaskClaimRef ref() {
        cell::TaskClaimRef v;
        v.task = id<cell::TaskId>();
        v.stream.tenant = id<cell::TenantId>();
        v.stream.stream = id<cell::StreamId>();
        v.epoch = cell::OwnerEpoch{number()};
        v.generation = cell::Generation{number()};
        v.attempt = cell::Attempt{number()};
        return v;
    }
};

struct Layout {
    TaskHandoffSnapshot snapshot;
    std::uint32_t known_count{}, unresolved_count{};
    std::span<const std::byte> error_code, error_message;
    std::array<std::span<const std::byte>, max_task_handoff_known_results> known;
    std::array<cell::TaskClaimRef, max_task_handoff_unresolved_claims> unresolved;
};

// No strings/vectors/hashes are allocated until the complete frame AND all
// nested OLYC v1/v2 structures have passed this pass. Stack storage has fixed bounds.
// The OLYH v1 framing and 64 MiB aggregate budget do not change with nested versions.
Result<void> preflight(std::span<const std::byte> payload, Layout& out) {
    if (payload.size() > max_task_handoff_snapshot_bytes) return unexpected(err(size_error));
    if (payload.size() < minimum_frame_bytes)
        return unexpected(err("cell_svc.task_handoff_truncated"));
    Reader r{payload.first(payload.size() - checksum_bytes)};
    const auto marker = r.take(magic.size());
    const auto version = r.integer<std::uint32_t>();
    const auto schema = r.integer<std::uint32_t>();
    const auto total = r.integer<std::uint32_t>();
    if (!std::equal(marker.begin(), marker.end(), magic.begin()) ||
        version != task_handoff_codec_version || schema != cell::cell_schema_version)
        return unexpected(err("cell_svc.task_handoff_version"));
    if (total != payload.size()) return unexpected(err("cell_svc.task_handoff_length"));
    auto& v = out.snapshot;
    v.store_namespace = r.hash();
    v.handoff_id = r.id<CommandId>();
    v.partition = cell::PartitionId{r.integer<std::uint32_t>()};
    v.source_epoch = cell::OwnerEpoch{r.number()};
    out.known_count = r.integer<std::uint32_t>();
    out.unresolved_count = r.integer<std::uint32_t>();
    if (r.error) return unexpected(err(r.error));
    if (!valid_header(v)) return unexpected(err(scope_error));
    if (out.known_count > max_task_handoff_known_results ||
        out.unresolved_count > max_task_handoff_unresolved_claims) return unexpected(err(size_error));
    out.error_code = r.string(max_task_handoff_error_code_bytes);
    out.error_message = r.string(max_task_handoff_error_message_bytes);
    for (std::uint32_t i = 0; i < out.known_count; ++i) {
        const auto length = r.integer<std::uint32_t>();
        if (r.error) return unexpected(err(r.error));
        if (!length || length > max_task_result_recovery_record_bytes) return unexpected(err(size_error));
        out.known[i] = r.take(length);
        if (r.error) return unexpected(err(r.error));
    }
    for (std::uint32_t i = 0; i < out.unresolved_count; ++i) {
        const auto length = r.integer<std::uint32_t>();
        if (r.error) return unexpected(err(r.error));
        if (length != claim_ref_bytes) return unexpected(err("cell_svc.task_handoff_length"));
        out.unresolved[i] = r.ref();
        if (r.error) return unexpected(err(r.error));
        if (!valid_ref(out.unresolved[i], v.partition)) return unexpected(err(scope_error));
    }
    if (r.error) return unexpected(err(r.error));
    if (!r.remaining.empty()) return unexpected(err("cell_svc.task_handoff_trailing"));
    for (std::uint32_t i = 0; i < out.known_count; ++i) {
        if (auto valid = preflight_task_result_recovery_record(out.known[i]); !valid)
            return unexpected(valid.error());
    }
    return {};
}

void assign_string(std::string& out, std::span<const std::byte> bytes) {
    if (!bytes.empty()) out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

} // namespace

Result<std::vector<std::byte>> encode_task_handoff_snapshot(const TaskHandoffSnapshot& value) {
    return encode_task_handoff_snapshot(TaskHandoffSnapshotView{
        value.store_namespace, value.handoff_id, value.partition, value.source_epoch, value.handoff});
}

Result<std::vector<std::byte>> encode_task_handoff_snapshot(TaskHandoffSnapshotView value) {
    try {
        if (!valid_header(value)) return unexpected(err(scope_error));
        const auto& h = value.handoff;
        if (h.known_results.size() > max_task_handoff_known_results ||
            h.unresolved_claims.size() > max_task_handoff_unresolved_claims ||
            h.collection_error.code.size() > max_task_handoff_error_code_bytes ||
            h.collection_error.message.size() > max_task_handoff_error_message_bytes)
            return unexpected(err(size_error));
        for (const auto& ref : h.unresolved_claims)
            if (!valid_ref(ref, value.partition)) return unexpected(err(scope_error));
        std::size_t total = minimum_frame_bytes + h.collection_error.code.size() +
            h.collection_error.message.size() + h.unresolved_claims.size() * (4 + claim_ref_bytes);
        std::array<std::size_t, max_task_handoff_known_results> sizes{};
        for (std::size_t i = 0; i < h.known_results.size(); ++i) {
            const auto& result = h.known_results[i];
            if (!valid_result_scope(result, value.partition)) return unexpected(err(scope_error));
            auto measured = measure_task_result_recovery_record(result);
            if (!measured) return unexpected(measured.error());
            if (*measured > max_task_result_recovery_record_bytes ||
                total > max_task_handoff_snapshot_bytes - 4 ||
                *measured > max_task_handoff_snapshot_bytes - total - 4)
                return unexpected(err(size_error));
            sizes[i] = *measured;
            total += 4 + *measured;
        }
        std::vector<std::byte> bytes;
        bytes.reserve(total);
        Writer w{bytes};
        w.raw(magic); w.integer(task_handoff_codec_version); w.integer(cell::cell_schema_version);
        w.integer(static_cast<std::uint32_t>(total));
        w.raw(value.store_namespace.bytes); w.raw(value.handoff_id.bytes());
        w.integer(value.partition.value); w.number(value.source_epoch.value);
        w.integer(static_cast<std::uint32_t>(h.known_results.size()));
        w.integer(static_cast<std::uint32_t>(h.unresolved_claims.size()));
        w.string(h.collection_error.code); w.string(h.collection_error.message);
        for (std::size_t i = 0; i < h.known_results.size(); ++i) {
            auto encoded = encode_task_result_recovery_record(h.known_results[i]);
            if (!encoded) return unexpected(encoded.error());
            if (encoded->size() != sizes[i]) return unexpected(err("cell_svc.task_handoff_length"));
            w.integer(static_cast<std::uint32_t>(encoded->size())); w.raw(*encoded);
        }
        for (const auto& ref : h.unresolved_claims) {
            w.integer(static_cast<std::uint32_t>(claim_ref_bytes)); w.ref(ref);
        }
        w.raw(sha256(bytes).bytes);
        return bytes;
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell_svc.task_handoff_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err(size_error));
    }
}

Result<TaskHandoffSnapshot> decode_task_handoff_snapshot(std::span<const std::byte> payload) {
    try {
        Layout layout;
        if (auto valid = preflight(payload, layout); !valid) return unexpected(valid.error());
        const auto digest = sha256(payload.first(payload.size() - checksum_bytes));
        if (!std::equal(digest.bytes.begin(), digest.bytes.end(), payload.end() - checksum_bytes))
            return unexpected(err("cell_svc.task_handoff_checksum"));
        auto& value = layout.snapshot;
        auto& h = value.handoff;
        assign_string(h.collection_error.code, layout.error_code);
        assign_string(h.collection_error.message, layout.error_message);
        h.known_results.reserve(layout.known_count);
        h.unresolved_claims.reserve(layout.unresolved_count);
        for (std::uint32_t i = 0; i < layout.known_count; ++i) {
            auto decoded = decode_task_result_recovery_record(layout.known[i]);
            if (!decoded) return unexpected(decoded.error());
            if (!valid_result_scope(*decoded, value.partition)) return unexpected(err(scope_error));
            h.known_results.push_back(std::move(*decoded));
        }
        for (std::uint32_t i = 0; i < layout.unresolved_count; ++i)
            h.unresolved_claims.push_back(layout.unresolved[i]);
        return std::move(value);
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell_svc.task_handoff_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err(size_error));
    }
}

} // namespace oly::cell_svc

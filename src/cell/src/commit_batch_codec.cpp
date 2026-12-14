#include <oly/cell/commit_batch_codec.hpp>
#include <oly/core/hash.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace oly::cell {
namespace {

// Kept local to the cell codec: the svc task-result format evolves independently.
template <class A, class T>
void fields(A& a, T& v) {
    using V = std::remove_cv_t<T>;
    if constexpr (std::is_same_v<V, CommitBatch>)
        a(v.identity, v.digest, v.guard, v.now, v.terminal_state, v.result_code,
          v.result, v.retain_until, v.lifecycle, v.current_state, v.facts, v.acl,
          v.tasks, v.outbox, v.reservations, v.settlements);
    else if constexpr (std::is_same_v<V, CommandIdentity>)
        a(v.format, v.key, v.issuer_generation, v.issued_at, v.admission_until,
          v.authentication);
    else if constexpr (std::is_same_v<V, CommandKey>)
        a(v.resource, v.principal, v.action, v.command);
    else if constexpr (std::is_same_v<V, StreamKey>)
        a(v.tenant, v.stream);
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
    else if constexpr (std::is_same_v<V, TaskRecord>)
        a(v.id, v.stream, v.origin, v.state, v.generation, v.attempt, v.ready_at,
          v.execution_deadline, v.ticket, v.input);
    else if constexpr (std::is_same_v<V, OutboxRecord>)
        a(v.id, v.stream, v.origin, v.state, v.task, v.generation, v.effect_key,
          v.payload);
    else if constexpr (std::is_same_v<V, ChargeReservation>)
        a(v.ticket, v.principal, v.unit, v.amount);
    else if constexpr (std::is_same_v<V, ChargeSettlement>)
        a(v.ticket, v.state, v.actual);
    else
        static_assert(!sizeof(V), "Missing CommitBatch wire field list");
}

template <class E> constexpr unsigned enum_max() {
    if constexpr (std::is_same_v<E, TaskState>) return 5;
    else if constexpr (std::is_same_v<E, CommandState>) return 5;
    else if constexpr (std::is_same_v<E, OutboxState>) return 4;
    else if constexpr (std::is_same_v<E, ReservationState>) return 2;
    else if constexpr (std::is_same_v<E, Lifecycle>) return 2;
    else static_assert(!sizeof(E), "Missing CommitBatch enum wire domain");
}

template <class T> constexpr std::size_t minimum_item_bytes() {
    if constexpr (std::is_same_v<T, FactDraft>) return 29;
    else if constexpr (std::is_same_v<T, AclChange>) return 24;
    else if constexpr (std::is_same_v<T, TaskRecord>) return 95;
    else if constexpr (std::is_same_v<T, OutboxRecord>) return 82;
    else if constexpr (std::is_same_v<T, ChargeReservation>) return 44;
    else if constexpr (std::is_same_v<T, ChargeSettlement>) return 18;
    else static_assert(!sizeof(T), "Missing CommitBatch vector wire size");
}
template <class T> constexpr std::size_t count_limit() {
    if constexpr (std::is_same_v<T, FactDraft>) return max_commit_facts;
    else return 1024;
}

struct Writer {
    std::vector<std::byte>* output{};
    std::size_t size{};
    const char* error{};

    void raw(std::span<const std::byte> bytes) {
        if (error) return;
        if (size > max_commit_batch_payload_bytes ||
            bytes.size() > max_commit_batch_payload_bytes - size) {
            error = "cell.commit_batch_too_large";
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
        if (v.size() > std::numeric_limits<std::uint32_t>::max()) {
            error = "cell.commit_batch_too_large";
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
            error = "cell.commit_batch_count";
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
                error = "cell.commit_batch_enum";
            else integer(static_cast<std::uint8_t>(n));
        } else fields(*this, v);
    }
};

struct Reader {
    std::span<const std::byte> remaining;
    const char* error{};
    bool preflight{};

    bool need(std::size_t n) {
        if (error) return false;
        if (n <= remaining.size()) return true;
        error = "cell.commit_batch_truncated";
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
        const auto n = integer<std::uint8_t>();
        if (!error && n > 1) error = "cell.commit_batch_tag";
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
        const auto bytes = remaining.first(n);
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
            T item;
            one(item);
            if (!error && !preflight) v = std::move(item);
        }
    }
    template <class T> void one(std::vector<T>& v) {
        const auto n = integer<std::uint32_t>();
        if (error) return;
        if (n > count_limit<T>() || n > remaining.size() / minimum_item_bytes<T>()) {
            error = "cell.commit_batch_count";
            return;
        }
        // Deliberately no reserve/resize: in preflight, even count-driven allocations
        // are absent; during decode only completely read items are appended.
        for (std::uint32_t i = 0; i < n && !error; ++i) {
            T item;
            one(item);
            if (!error && !preflight) v.push_back(std::move(item));
        }
    }
    template <class T> void one(T& v) {
        if (error) return;
        if constexpr (std::is_enum_v<T>) {
            const auto n = integer<std::uint8_t>();
            if (!error && n > enum_max<T>()) error = "cell.commit_batch_enum";
            if (!error) v = static_cast<T>(n);
        } else fields(*this, v);
    }
};

constexpr std::array<std::byte, 4> magic{
    std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'B'}};

const char* check_header(Reader& reader) {
    std::array<std::byte, 4> marker{};
    std::uint32_t version{}, schema{};
    reader(marker, version, schema);
    if (reader.error) return reader.error;
    if (marker != magic || version != commit_batch_codec_version || schema != cell_schema_version)
        return "cell.commit_batch_version";
    return nullptr;
}

} // namespace

Result<std::vector<std::byte>> encode_commit_batch(const CommitBatch& value) {
    try {
        Writer measure;
        measure(magic, commit_batch_codec_version, cell_schema_version, value);
        if (measure.error) return unexpected(err(measure.error));
        if (auto valid = validate_batch(value); !valid) return unexpected(valid.error());
        std::vector<std::byte> bytes;
        bytes.reserve(measure.size);
        Writer writer{&bytes};
        writer(magic, commit_batch_codec_version, cell_schema_version, value);
        if (writer.error) return unexpected(err(writer.error));
        return bytes;
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell.commit_batch_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell.commit_batch_too_large"));
    }
}

Result<CommitBatch> decode_commit_batch(std::span<const std::byte> payload) {
    if (payload.size() > max_commit_batch_payload_bytes)
        return unexpected(err("cell.commit_batch_too_large"));
    try {
        // Validate every length, count, optional tag and enum before any owned
        // string/vector payload allocation occurs.
        Reader preflight{payload, nullptr, true};
        if (const auto* invalid = check_header(preflight)) return unexpected(err(invalid));
        CommitBatch structural;
        preflight(structural);
        if (preflight.error) return unexpected(err(preflight.error));
        if (!preflight.remaining.empty()) return unexpected(err("cell.commit_batch_trailing"));

        Reader reader{payload};
        if (const auto* invalid = check_header(reader)) return unexpected(err(invalid));
        CommitBatch value;
        reader(value);
        if (reader.error) return unexpected(err(reader.error));
        if (!reader.remaining.empty()) return unexpected(err("cell.commit_batch_trailing"));
        if (auto valid = validate_batch(value); !valid) return unexpected(valid.error());
        return value;
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell.commit_batch_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell.commit_batch_too_large"));
    }
}

Result<InstallCandidateRef> install_candidate_ref(const TaskResultKey& key,
                                                   const CommitBatch& batch) {
    auto measured = measure_install_candidate_ref(key, batch);
    if (!measured) return unexpected(measured.error());
    return measured->ref;
}

Result<MeasuredInstallCandidateRef> measure_install_candidate_ref(const TaskResultKey& key,
                                                                 const CommitBatch& batch) {
    try {
        auto encoded = encode_commit_batch(batch);
        if (!encoded) return unexpected(encoded.error());

        const auto digest = sha256(*encoded);
        constexpr char domain[] = "oly.cell.install_candidate_ref.v1";
        // Keep only the fixed v1 domain/key prefix here; hash the encoded frame
        // in place instead of copying it into a second batch-sized allocation.
        std::array<std::byte, sizeof(domain) - 1 + 16 * 3 + 8 * 2> prefix{};
        const auto domain_bytes = std::as_bytes(
            std::span<const char>(domain, sizeof(domain) - 1));
        auto next = std::copy(domain_bytes.begin(), domain_bytes.end(), prefix.begin());
        const auto append_id = [&next](const auto& id) {
            const auto& bytes = id.bytes();
            next = std::copy(bytes.begin(), bytes.end(), next);
        };
        const auto append_i64 = [&next](const std::int64_t value) {
            const auto u = static_cast<std::uint64_t>(value);
            for (int shift = 56; shift >= 0; shift -= 8)
                *next++ = static_cast<std::byte>((u >> shift) & 0xffu);
        };
        append_id(key.stream.tenant);
        append_id(key.stream.stream);
        append_id(key.task);
        append_i64(key.generation.value);
        append_i64(key.attempt.value);
        const auto id_hash = sha256_concat(prefix, *encoded);
        Ulid::Bytes id_bytes{};
        std::copy_n(id_hash.bytes.begin(), id_bytes.size(), id_bytes.begin());
        return MeasuredInstallCandidateRef{{CommandId::from_bytes(id_bytes), digest}, encoded->size()};
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell.commit_batch_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell.commit_batch_too_large"));
    }
}

} // namespace oly::cell

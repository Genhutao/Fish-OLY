#include "oly/memory/memory_context.hpp"

#include "oly/core/hash.hpp"

#include <algorithm>
#include <limits>

namespace oly::memory {
namespace {

template <typename Id>
void append_id(std::vector<std::byte>& out, const Id& id) {
    const auto b = id.bytes();
    out.insert(out.end(), b.begin(), b.end());
}

void append_u64(std::vector<std::byte>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::byte>((v >> (i * 8)) & 0xffu));
    }
}

void append_u32(std::vector<std::byte>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((v >> (i * 8)) & 0xffu));
    }
}

void append_text(std::vector<std::byte>& out, std::string_view text) {
    append_u32(out, static_cast<std::uint32_t>(text.size()));
    for (const unsigned char c : text) out.push_back(static_cast<std::byte>(c));
}

void append_bytes32(std::vector<std::byte>& out, const ContentId& digest) {
    out.insert(out.end(), digest.bytes.begin(), digest.bytes.end());
}

void append_domain(std::vector<std::byte>& out, std::string_view domain) {
    append_text(out, domain);
}

std::vector<std::byte> policy_bytes(const MemoryContextPinRequest& request) {
    std::vector<std::byte> out;
    append_domain(out, "oly.memory.context-policy.v1");
    const auto& r = request.recall;
    append_id(out, r.scope.tenant);
    append_id(out, r.scope.world);
    append_id(out, r.scope.owner);
    append_id(out, r.scope.persona);
    append_id(out, r.scope.session);
    const PrincipalId req = r.requester.is_nil() ? r.scope.owner : r.requester;
    append_id(out, req);
    if (r.share_grant) {
        out.push_back(std::byte{1});
        append_id(out, *r.share_grant);
    } else {
        out.push_back(std::byte{0});
    }
    append_u64(out, request.turn_seq);
    append_text(out, r.query);
    append_u64(out, static_cast<std::uint64_t>(r.mode));
    append_u64(out, static_cast<std::uint64_t>(r.vector_consistency));
    out.push_back(static_cast<std::byte>(r.include_ancestors ? 1 : 0));
    out.push_back(static_cast<std::byte>(r.include_persona_sessions ? 1 : 0));
    if (r.kind) {
        out.push_back(std::byte{1});
        append_u64(out, static_cast<std::uint64_t>(*r.kind));
    } else {
        out.push_back(std::byte{0});
    }
    const auto opt_str = [&out](const std::optional<std::string>& s) {
        if (s) {
            out.push_back(std::byte{1});
            append_text(out, *s);
        } else {
            out.push_back(std::byte{0});
        }
    };
    opt_str(r.subject);
    opt_str(r.predicate);
    opt_str(r.object);
    const auto opt_i64 = [&out](const std::optional<std::int64_t>& v) {
        if (v) {
            out.push_back(std::byte{1});
            append_u64(out, static_cast<std::uint64_t>(*v));
        } else {
            out.push_back(std::byte{0});
        }
    };
    opt_i64(r.valid_at_ms);
    opt_i64(r.as_of_ms);
    append_u64(out, static_cast<std::uint64_t>(r.reference_time_ms));
    append_u64(out, static_cast<std::uint64_t>(r.recency_window_ms));
    append_u64(out, r.limit);
    append_u64(out, r.rrf_k);
    append_u64(out, r.lexical_weight_q16);
    append_u64(out, static_cast<std::uint64_t>(request.origin));
    append_text(out, request.policy_label);
    return out;
}

} // namespace

const char* memory_context_origin_name(MemoryContextOrigin origin) noexcept {
    switch (origin) {
    case MemoryContextOrigin::explicit_request: return "explicit";
    case MemoryContextOrigin::autonomy: return "autonomy";
    }
    return "explicit";
}

std::optional<MemoryContextOrigin> memory_context_origin_from_name(
    std::string_view name) noexcept {
    if (name == "explicit") return MemoryContextOrigin::explicit_request;
    if (name == "autonomy") return MemoryContextOrigin::autonomy;
    return std::nullopt;
}

ContentId memory_context_policy_digest(const MemoryContextPinRequest& request) {
    const auto bytes = policy_bytes(request);
    return sha256(bytes);
}

ContentId memory_context_binding_key(cell::TenantId tenant, world::WorldId world,
                                     SessionId session, std::uint64_t turn_seq,
                                     const ContentId& policy_digest) {
    std::vector<std::byte> out;
    append_domain(out, "oly.memory.context-binding.v1");
    append_id(out, tenant);
    append_id(out, world);
    append_id(out, session);
    append_u64(out, turn_seq);
    append_bytes32(out, policy_digest);
    return sha256(out);
}

MemoryContextId memory_context_derive_id(cell::TenantId tenant, world::WorldId world,
                                         const ContentId& binding_key) {
    std::vector<std::byte> out;
    append_domain(out, "oly.memory.context-id.v1");
    append_id(out, tenant);
    append_id(out, world);
    append_bytes32(out, binding_key);
    const auto digest = sha256(out);
    Ulid::Bytes bytes{};
    std::copy_n(digest.bytes.begin(), 16, bytes.begin());
    // Keep canonical ULID first character within 0..7 (top 2 bits zero).
    bytes[0] = static_cast<std::byte>(static_cast<unsigned char>(bytes[0]) & 0x3fu);
    if (bytes == Ulid::Bytes{}) bytes.back() = std::byte{1};
    return MemoryContextId::from_bytes(bytes);
}

Result<void> validate_memory_context_pin_request(const MemoryContextPinRequest& request) {
    auto rv = validate_memory_recall_request(request.recall);
    if (!rv) return unexpected(rv.error());
    if (request.recall.limit == 0 || request.recall.limit > max_memory_context_items) {
        return unexpected(err("memory.invalid_limit",
                              "pinned context recall limit must be 1..64"));
    }
    if (request.turn_seq > static_cast<std::uint64_t>(
                               std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("memory.invalid_query", "context turn_seq out of range"));
    }
    if (request.ttl_ms < min_memory_context_ttl_ms ||
        request.ttl_ms > max_memory_context_ttl_ms) {
        return unexpected(err("memory.invalid_query", "context ttl_ms out of range"));
    }
    switch (request.origin) {
    case MemoryContextOrigin::explicit_request:
    case MemoryContextOrigin::autonomy: break;
    default:
        return unexpected(err("memory.invalid_query", "unsupported context origin"));
    }
    if (request.policy_label.size() > max_memory_context_label) {
        return unexpected(err("memory.invalid_query", "context policy_label too long"));
    }
    return {};
}

Result<void> validate_get_memory_context_request(const GetMemoryContextRequest& request) {
    if (request.tenant.is_nil() || request.world.is_nil() || request.requester.is_nil()) {
        return unexpected(err("memory.invalid_scope", "context get tenant/world/requester"));
    }
    const bool by_id = request.context_id.has_value();
    const bool by_binding = request.session.has_value() && request.policy_digest.has_value();
    if (by_id == by_binding || (request.context_id && request.context_id->is_nil()) ||
        (request.session && request.session->is_nil()) ||
        (!by_id && !by_binding)) {
        return unexpected(err("memory.invalid_query",
                              "context get requires exactly one of context_id or binding"));
    }
    if (!by_id) {
        if (request.turn_seq > static_cast<std::uint64_t>(
                                   std::numeric_limits<std::int64_t>::max())) {
            return unexpected(err("memory.invalid_query", "context turn_seq out of range"));
        }
        if (!request.session) {
            return unexpected(err("memory.invalid_query", "context session required"));
        }
    } else if (request.session.has_value() || request.policy_digest.has_value()) {
        return unexpected(err("memory.invalid_query",
                              "context_id lookup cannot mix binding fields"));
    }
    return {};
}

ContentId memory_context_items_digest(const std::vector<MemoryContextItem>& items) {
    std::vector<std::byte> out;
    append_domain(out, "oly.memory.context-items.v1");
    append_u32(out, static_cast<std::uint32_t>(items.size()));
    for (const auto& item : items) {
        append_u32(out, item.ordinal);
        append_id(out, item.scope.tenant);
        append_id(out, item.scope.world);
        append_id(out, item.scope.owner);
        append_id(out, item.scope.persona);
        append_id(out, item.scope.session);
        append_id(out, item.memory);
        append_u64(out, item.candidate_revision);
        append_u64(out, item.overlay_revision);
        if (item.share_grant) {
            out.push_back(std::byte{1});
            append_id(out, *item.share_grant);
        } else {
            out.push_back(std::byte{0});
        }
        const auto content_hash = sha256(std::span<const std::byte>{
            reinterpret_cast<const std::byte*>(item.content.data()), item.content.size()});
        append_bytes32(out, content_hash);
    }
    return sha256(out);
}

} // namespace oly::memory

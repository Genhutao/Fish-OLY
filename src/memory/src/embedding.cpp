#include "oly/memory/embedding.hpp"

#include "oly/net/outbound_http.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <cstdint>
#include <utility>

namespace oly::memory {
namespace {

namespace bj = boost::json;

bool visible_ascii(std::string_view text) {
    if (text.empty()) return false;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x21u || c > 0x7eu) return false;
    }
    return true;
}

std::string normalized_model_version(std::string_view value) {
    return value.empty() ? std::string{"v1"} : std::string{value};
}

} // namespace

Result<void> validate_http_embedding_options(const HttpEmbeddingOptions& options) {
    if (!visible_ascii(options.model_id) || options.model_id.size() > 128) {
        return unexpected(err("memory.invalid_options", "embedding model_id must be visible ASCII <=128"));
    }
    if (!options.model_version.empty() &&
        (!visible_ascii(options.model_version) || options.model_version.size() > 64)) {
        return unexpected(err("memory.invalid_options", "embedding model_version must be visible ASCII <=64"));
    }
    if (options.dimensions < min_memory_embedding_dimensions ||
        options.dimensions > max_memory_embedding_dimensions) {
        return unexpected(err("memory.invalid_options", "embedding dimensions must be 8..4096"));
    }
    auto parsed_url = net::parse_outbound_url(options.url);
    if (!parsed_url) return unexpected(parsed_url.error());
    if (options.max_batch == 0 || options.max_batch > max_memory_embedding_batch) {
        return unexpected(err("memory.invalid_options", "embedding batch must be 1..32"));
    }
    if (options.timeout.count() < 100 || options.timeout.count() > 30000) {
        return unexpected(err("memory.invalid_options", "embedding timeout must be 100..30000ms"));
    }
    if (options.max_response_bytes < 4096 || options.max_response_bytes > (32u << 20)) {
        return unexpected(err("memory.invalid_options", "embedding response cap out of range"));
    }
    for (const char raw : options.api_key) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x20u || c > 0x7eu || c == '\r' || c == '\n') {
            return unexpected(err("memory.invalid_options", "api_key must be single-line ASCII"));
        }
    }
    return {};
}

HttpMemoryEmbeddingProvider::HttpMemoryEmbeddingProvider(HttpEmbeddingOptions options)
    : options_(std::move(options)),
      profile_{options_.model_id, normalized_model_version(options_.model_version),
               options_.dimensions} {}

Result<std::vector<std::vector<double>>> HttpMemoryEmbeddingProvider::embed(
    std::span<const std::string_view> texts) const {
    if (texts.empty() || texts.size() > options_.max_batch) {
        return unexpected(err("memory.invalid_query", "embedding batch count outside 1..max_batch"));
    }
    bj::object req_body;
    req_body["model"] = options_.model_id;
    bj::array input;
    for (const auto text : texts) {
        if (text.empty() || text.size() > max_scoped_memory_content) {
            return unexpected(err("memory.invalid_query", "embedding text must be non-empty"));
        }
        input.push_back(bj::value(text));
    }
    req_body["input"] = std::move(input);
    const std::string body = bj::serialize(bj::value{std::move(req_body)});

    net::OutboundHttpPostOptions post_opts;
    post_opts.content_type = "application/json";
    post_opts.timeout = options_.timeout;
    post_opts.max_response_bytes = options_.max_response_bytes;
    post_opts.ca_file = options_.ca_file;
    post_opts.max_request_bytes = std::max<std::size_t>(post_opts.max_request_bytes, body.size() + 64);
    if (post_opts.max_request_bytes > (16u << 20)) {
        return unexpected(err("memory.invalid_query", "embedding request body too large"));
    }
    if (!options_.api_key.empty()) {
        post_opts.authorization = "Bearer " + options_.api_key;
    }

    auto res = net::outbound_http_post(options_.url, body, post_opts);
    if (!res) {
        return unexpected(err("memory.embedding_unavailable",
                              "embedding endpoint request failed: " + res.error().code));
    }
    if (res->status == 429 || res->status >= 500 || res->status == 408) {
        return unexpected(err("memory.embedding_unavailable",
                              "embedding endpoint temporarily unavailable (HTTP " +
                                  std::to_string(res->status) + ")"));
    }
    if (res->status != 200) {
        return unexpected(err("memory.embedding_provider_rejected",
                              "embedding endpoint rejected request (HTTP " +
                                  std::to_string(res->status) + ")"));
    }

    try {
        boost::system::error_code ec;
        auto parsed = bj::parse(res->body, ec);
        if (ec || !parsed.is_object()) {
            return unexpected(err("memory.embedding_invalid_response",
                                  "embedding response is not valid JSON object"));
        }
        const auto& root = parsed.as_object();
        const auto* data_v = root.if_contains("data");
        if (data_v == nullptr || !data_v->is_array()) {
            return unexpected(err("memory.embedding_invalid_response",
                                  "embedding response lacks data array"));
        }
        const auto& data = data_v->as_array();
        if (data.size() != texts.size()) {
            return unexpected(err("memory.embedding_invalid_response",
                                  "embedding response count differs from batch count"));
        }
        std::vector<std::optional<std::vector<double>>> slots(texts.size());
        for (const auto& item_v : data) {
            if (!item_v.is_object()) {
                return unexpected(err("memory.embedding_invalid_response", "embedding item not object"));
            }
            const auto& item = item_v.as_object();
            const auto* index_v = item.if_contains("index");
            const auto* emb_v = item.if_contains("embedding");
            if (index_v == nullptr || !index_v->is_number() || emb_v == nullptr || !emb_v->is_array()) {
                return unexpected(err("memory.embedding_invalid_response",
                                      "embedding item missing index or vector"));
            }
            const auto idx = index_v->to_number<std::int64_t>();
            if (idx < 0 || static_cast<std::size_t>(idx) >= texts.size() ||
                slots[static_cast<std::size_t>(idx)].has_value()) {
                return unexpected(err("memory.embedding_invalid_response",
                                      "embedding item index out of range or duplicate"));
            }
            const auto& arr = emb_v->as_array();
            if (arr.size() != options_.dimensions) {
                return unexpected(err("memory.embedding_invalid_response",
                                      "embedding vector dimension mismatch"));
            }
            std::vector<double> values;
            values.reserve(arr.size());
            for (const auto& v : arr) {
                if (!v.is_number()) {
                    return unexpected(err("memory.embedding_invalid_response",
                                          "embedding component must be numeric"));
                }
                values.push_back(v.to_number<double>());
            }
            auto valid = validate_embedding_values(values, options_.dimensions);
            if (!valid) return unexpected(valid.error());
            slots[static_cast<std::size_t>(idx)] = std::move(values);
        }
        std::vector<std::vector<double>> out;
        out.reserve(texts.size());
        for (auto& slot : slots) {
            if (!slot.has_value()) {
                return unexpected(err("memory.embedding_invalid_response",
                                      "embedding response missing an index"));
            }
            out.push_back(std::move(*slot));
        }
        return out;
    } catch (const std::exception&) {
        return unexpected(err("memory.embedding_invalid_response",
                              "embedding response decode failed"));
    }
}

Result<void> validate_memory_embedding_pending_query(
    const MemoryEmbeddingPendingQuery& query) {
    if (query.tenant.is_nil() || (query.world && query.world->is_nil())) {
        return unexpected(err("memory.invalid_scope", "pending embedding tenant/world invalid"));
    }
    auto prof = validate_memory_embedding_profile(query.profile);
    if (!prof) return unexpected(prof.error());
    if (query.limit == 0 || query.limit > 64) {
        return unexpected(err("memory.invalid_limit", "pending embedding limit must be 1..64"));
    }
    return {};
}

Result<void> validate_memory_embedding_record(const MemoryEmbeddingRecord& record) {
    if (validate_memory_scope(record.scope).has_value() == false ||
        record.memory.is_nil() || record.candidate_revision == 0 ||
        record.candidate_revision > static_cast<std::uint64_t>(
                                      std::numeric_limits<std::int64_t>::max()) ||
        record.overlay_revision > static_cast<std::uint64_t>(
                                      std::numeric_limits<std::int64_t>::max()) ||
        record.content.empty()) {
        return unexpected(err("memory.invalid_embedding", "invalid embedding record identity"));
    }
    auto prof = validate_memory_embedding_profile(record.profile);
    if (!prof) return unexpected(err("memory.invalid_query", prof.error().message));
    return validate_embedding_values(record.values, record.profile.dimensions);
}

Result<std::pair<MemoryEmbeddingProfile, std::vector<double>>> resolve_recall_query_vector(
    const MemoryRecallRequest& request,
    const std::shared_ptr<const MemoryEmbeddingProvider>& provider) {
    std::optional<MemoryEmbeddingProfile> profile = request.embedding_profile;
    if (!profile && provider) profile = provider->profile();
    if (!profile) {
        return unexpected(err("memory.embedding_unavailable",
                              "embedding profile/provider is required for vector recall"));
    }
    auto pv = validate_memory_embedding_profile(*profile);
    if (!pv) return unexpected(err("memory.invalid_query", pv.error().message));
    if (request.query_embedding) {
        auto vv = validate_embedding_values(*request.query_embedding, profile->dimensions);
        if (!vv) return unexpected(vv.error());
        return std::make_pair(*profile, *request.query_embedding);
    }
    if (!provider) {
        return unexpected(err("memory.embedding_unavailable",
                              "no embedding provider configured for query vector"));
    }
    std::string_view qtext = request.query;
    auto out = provider->embed(std::span<const std::string_view>{&qtext, 1});
    if (!out) return unexpected(out.error());
    if (out->size() != 1) {
        return unexpected(err("memory.embedding_invalid_response",
                              "query embedding count mismatch"));
    }
    auto vv = validate_embedding_values((*out)[0], profile->dimensions);
    if (!vv) return unexpected(vv.error());
    return std::make_pair(*profile, std::move((*out)[0]));
}

Result<std::vector<std::byte>> pack_embedding_f32_le(const std::vector<double>& values,
                                                     std::uint32_t dimensions) {
    auto valid = validate_embedding_values(values, dimensions);
    if (!valid) return unexpected(valid.error());
    std::vector<std::byte> out;
    out.reserve(static_cast<std::size_t>(dimensions) * 4u);
    for (const double v : values) {
        const float f = static_cast<float>(v);
        const std::uint32_t bits = std::bit_cast<std::uint32_t>(f);
        out.push_back(static_cast<std::byte>(bits & 0xffu));
        out.push_back(static_cast<std::byte>((bits >> 8) & 0xffu));
        out.push_back(static_cast<std::byte>((bits >> 16) & 0xffu));
        out.push_back(static_cast<std::byte>((bits >> 24) & 0xffu));
    }
    return out;
}

Result<std::vector<double>> unpack_embedding_f32_le(std::span<const std::byte> bytes) {
    if (bytes.empty() || bytes.size() % 4u != 0 ||
        bytes.size() / 4u > max_memory_embedding_dimensions) {
        return unexpected(err("memory.storage_corrupt", "packed embedding byte length invalid"));
    }
    std::vector<double> out;
    out.reserve(bytes.size() / 4u);
    for (std::size_t i = 0; i < bytes.size(); i += 4u) {
        const std::uint32_t bits =
            static_cast<std::uint32_t>(std::to_integer<unsigned>(bytes[i])) |
            (static_cast<std::uint32_t>(std::to_integer<unsigned>(bytes[i + 1])) << 8u) |
            (static_cast<std::uint32_t>(std::to_integer<unsigned>(bytes[i + 2])) << 16u) |
            (static_cast<std::uint32_t>(std::to_integer<unsigned>(bytes[i + 3])) << 24u);
        const float f = std::bit_cast<float>(bits);
        if (!std::isfinite(static_cast<double>(f))) {
            return unexpected(err("memory.storage_corrupt", "packed embedding non-finite"));
        }
        out.push_back(static_cast<double>(f));
    }
    return out;
}

} // namespace oly::memory

// OLY · app: strict production bootstrap inputs for oly-server.
// Production installs no sample world, fixed identities or development token. The
// operator must supply an explicit platform owner and a pre-shared bootstrap token
// file; the token is only accepted for minting an initial owner token and is never
// logged or echoed in validation errors.
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace oly::app::server_bootstrap {

inline constexpr std::size_t min_token_chars = 32;
inline constexpr std::size_t max_token_chars = 256;
inline constexpr std::size_t max_token_file_bytes = 4097;

// Lookup returns the raw environment value for a key, or nullopt when unset.
template <typename Lookup>
[[nodiscard]] Result<PrincipalId> parse_platform_owner(Lookup&& get) {
    const auto text = get("OLY_PLATFORM_OWNER");
    if (!text) {
        return unexpected(err("server_bootstrap.platform_owner_missing",
                              "OLY_PLATFORM_OWNER is required in production mode"));
    }
    const auto parsed = text->empty() ? std::nullopt : PrincipalId::from_string(*text);
    if (!parsed || parsed->is_nil()) {
        return unexpected(err("server_bootstrap.platform_owner_invalid",
                              "OLY_PLATFORM_OWNER must be a non-nil ULID"));
    }
    return *parsed;
}

// Secret files may carry one trailing LF or CRLF; everything else is token material.
// Only visible ASCII is accepted and the value length is bounded on both sides.
[[nodiscard]] inline Result<std::string> validate_bootstrap_token(
    const std::string_view raw) {
    std::string_view text = raw;
    if (text.ends_with('\n')) {
        text.remove_suffix(1);
        if (text.ends_with('\r')) text.remove_suffix(1);
    }
    if (text.size() < min_token_chars || text.size() > max_token_chars) {
        return unexpected(err("server_bootstrap.bootstrap_token_invalid",
                              "bootstrap token must be 32..256 visible ASCII characters"));
    }
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x21 || u > 0x7e) {
            return unexpected(err("server_bootstrap.bootstrap_token_invalid",
                                  "bootstrap token must contain only visible ASCII characters"));
        }
    }
    return std::string{text};
}

[[nodiscard]] inline Result<std::string> load_bootstrap_token_file(
    const std::filesystem::path& path) {
    if (path.empty()) {
        return unexpected(err("server_bootstrap.bootstrap_token_file_missing",
                              "OLY_API_BOOTSTRAP_TOKEN_FILE is required in production mode"));
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return unexpected(err("server_bootstrap.bootstrap_token_file_unreadable",
                              "bootstrap token file cannot be opened"));
    }
    std::string raw(max_token_file_bytes + 1, '\0');
    in.read(raw.data(), static_cast<std::streamsize>(raw.size()));
    const auto got = static_cast<std::size_t>(in.gcount());
    if (in.bad() || got > max_token_file_bytes) {
        return unexpected(err("server_bootstrap.bootstrap_token_file_invalid",
                              "bootstrap token file must be a bounded single-line secret"));
    }
    raw.resize(got);
    return validate_bootstrap_token(raw);
}

}  // namespace oly::app::server_bootstrap

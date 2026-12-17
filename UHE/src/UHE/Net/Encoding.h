#pragma once
/**
 * @file Encoding.h
 * @brief The byte encodings the WebSocket handshake and frames need: SHA-1, base64 and UTF-8 validation.
 *
 * Small pure functions so the transport needs no third-party library. SHA-1
 * is here because RFC 6455 derives Sec-WebSocket-Accept from it, not as a
 * security primitive: never use it to protect anything.
 */
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "UHE/Core/Core.h"

namespace UHE::Net
{

using Sha1Digest = std::array<u8, 20>;

[[nodiscard]] UHE_API Sha1Digest Sha1(std::span<const u8> bytes);
[[nodiscard]] UHE_API Sha1Digest Sha1(std::string_view text);

/// @brief Standard base64 (RFC 4648 §4) with '=' padding.
[[nodiscard]] UHE_API std::string Base64Encode(std::span<const u8> bytes);

/// @brief Decodes padded standard base64; std::nullopt for any other character or a length not a multiple of 4.
[[nodiscard]] UHE_API std::optional<std::vector<u8>> Base64Decode(std::string_view text);

/// @brief Whether \p bytes are well-formed UTF-8: no overlong forms, surrogates or code points past U+10FFFF.
[[nodiscard]] UHE_API bool IsValidUtf8(std::span<const u8> bytes);

} // namespace UHE::Net

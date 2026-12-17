#pragma once
/**
 * @file WebSocketProtocol.h
 * @brief RFC 6455 as pure functions over bytes: the opening handshake and the framing.
 *
 * Nothing here touches a socket, so tests/net and tests/fuzz drive it with
 * buffers. A peer's bytes are untrusted: parsers read only the span they are
 * given, a frame header is checked before any of its payload is buffered,
 * and every violation names the close status the connection is failed with.
 * No extension is negotiated, so the reserved bits are always zero.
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

enum class Opcode : u8
{
    Continuation = 0x0,
    Text = 0x1,
    Binary = 0x2,
    Close = 0x8,
    Ping = 0x9,
    Pong = 0xA,
};

/// @brief Close status codes (RFC 6455 §7.4.1) the transport sends or reports.
namespace CloseCode
{
inline constexpr u16 Normal = 1000;
inline constexpr u16 ProtocolError = 1002;
/// Reported, never sent: the peer's close frame carried no code.
inline constexpr u16 NoStatus = 1005;
/// Reported, never sent: the connection ended without a close handshake.
inline constexpr u16 Abnormal = 1006;
inline constexpr u16 InvalidPayload = 1007;
inline constexpr u16 PolicyViolation = 1008;
inline constexpr u16 MessageTooBig = 1009;
} // namespace CloseCode

/// @brief Whether a close frame may carry \p code: the defined codes and 3000-4999, not 1005/1006/1015.
[[nodiscard]] UHE_API bool IsValidCloseCode(u16 code);

/// @brief Which end of the connection a reader or writer is: a client masks what it sends, a server never does.
enum class Role : u8
{
    Server,
    Client,
};

/// @brief A header block longer than this without its blank line is refused.
inline constexpr size_t kMaxHandshakeSize = 8192;

enum class ParseStatus : u8
{
    NeedMore,
    Done,
    Invalid,
};

/// @brief A client's upgrade request, as far as the bytes so far hold it.
struct UpgradeRequest
{
    ParseStatus status = ParseStatus::NeedMore;
    size_t size = 0;    ///< Done: bytes up to and including the blank line; frames may follow
    std::string path;   ///< Done: the request target, e.g. "/" or "/sim?id=3"
    std::string key;    ///< Done: Sec-WebSocket-Key
    u16 httpStatus = 0; ///< Invalid: the HTTP status to refuse with (400, 405 or 426)
    std::string error;  ///< Invalid: why
};

/// @brief A server's answer to our upgrade request.
struct UpgradeResponse
{
    ParseStatus status = ParseStatus::NeedMore;
    size_t size = 0;   ///< Done: bytes up to and including the blank line; frames may follow
    std::string error; ///< Invalid: why
};

/// @brief base64(SHA-1(key + the RFC 6455 GUID)): what Sec-WebSocket-Accept must be for \p key.
[[nodiscard]] UHE_API std::string WebSocketAcceptKey(std::string_view key);

/**
 * @brief Parses an HTTP/1.1 GET upgrade request from the start of \p bytes.
 *
 * Requires `Host`, `Upgrade: websocket`, `Connection` naming `Upgrade`,
 * `Sec-WebSocket-Version: 13` and a `Sec-WebSocket-Key` that is base64 of 16
 * bytes. Header names and the tokens are case-insensitive.
 */
[[nodiscard]] UHE_API UpgradeRequest ParseUpgradeRequest(std::span<const u8> bytes);

/// @brief The 101 Switching Protocols response accepting \p key.
[[nodiscard]] UHE_API std::string BuildUpgradeResponse(std::string_view key);

/// @brief A response refusing the upgrade with \p httpStatus; a 426 names the version we speak.
[[nodiscard]] UHE_API std::string BuildRefusal(u16 httpStatus);

/// @brief The client's upgrade request; \p host is the Host header value, "host:port".
[[nodiscard]] UHE_API std::string BuildUpgradeRequest(std::string_view host, std::string_view path,
                                                      std::string_view key);

/// @brief Parses the server's response to a request sent with \p key: a 101 with the matching accept value.
[[nodiscard]] UHE_API UpgradeResponse ParseUpgradeResponse(std::span<const u8> bytes, std::string_view key);

using MaskKey = std::array<u8, 4>;

/**
 * @brief Appends one frame to \p out, with the shortest length encoding.
 *
 * A client passes a fresh \p mask for every frame; a server passes none.
 * A message split into fragments is its first opcode with \p fin false, then
 * Continuation frames, the last with \p fin true.
 */
UHE_API void AppendFrame(std::vector<u8>& out, Opcode opcode, std::span<const u8> payload, bool fin = true,
                         const std::optional<MaskKey>& mask = std::nullopt);

/// @brief Appends a close frame; \p reason is cut to the 123 bytes a control frame leaves, at a UTF-8 boundary.
UHE_API void AppendCloseFrame(std::vector<u8>& out, u16 code, std::string_view reason,
                              const std::optional<MaskKey>& mask = std::nullopt);

enum class ReadKind : u8
{
    NeedMore, ///< the bytes do not hold a whole frame yet
    Fragment, ///< a frame of a message still in progress was consumed
    Message,  ///< a whole text or binary message
    Ping,
    Pong,
    Close,
    Error, ///< the peer broke the protocol; fail the connection with code
};

struct ReadResult
{
    ReadKind kind = ReadKind::NeedMore;
    size_t consumed = 0;     ///< bytes of the frame read; 0 for NeedMore and Error
    bool binary = false;     ///< Message: binary rather than text
    std::vector<u8> payload; ///< Message data, or Ping/Pong application data
    u16 code = 0;            ///< Close: the peer's status (NoStatus when it sent none); Error: the status to close with
    std::string reason;      ///< Close: the peer's reason; Error: what was wrong
};

/**
 * @brief Reads frames and reassembles fragmented messages for one end of one connection.
 *
 * Each Read looks at one frame at the front of the bytes and says how many it
 * consumed. A server's reader refuses unmasked frames and a client's refuses
 * masked ones. A message larger than the limit is refused from the frame
 * header that announces it, before its payload arrives. Text and close
 * reasons must be UTF-8. After an Error the reader is spent.
 */
class UHE_API MessageReader
{
public:
    MessageReader(Role role, size_t maxMessageSize);

    [[nodiscard]] ReadResult Read(std::span<const u8> bytes);

private:
    std::vector<u8> m_Partial;
    size_t m_MaxMessageSize;
    Role m_Role;
    bool m_InMessage = false;
    bool m_PartialBinary = false;
};

} // namespace UHE::Net

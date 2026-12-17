#include "uhepch.h"
#include "UHE/Net/WebSocketProtocol.h"
#include <algorithm>
#include "UHE/Net/Encoding.h"

namespace UHE::Net
{
namespace
{
constexpr std::string_view kWebSocketGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr size_t kMaxControlPayload = 125;

struct HeaderField
{
    std::string_view name;
    std::string_view value;
};

char ToLower(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool EqualsNoCase(std::string_view a, std::string_view b)
{
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return ToLower(x) == ToLower(y); });
}

std::string_view Trim(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}

/// @brief Whether a comma-separated header value such as "keep-alive, Upgrade" lists \p token.
bool HasToken(std::string_view list, std::string_view token)
{
    while (!list.empty())
    {
        const size_t comma = list.find(',');
        if (EqualsNoCase(Trim(list.substr(0, comma)), token))
            return true;
        if (comma == std::string_view::npos)
            break;
        list.remove_prefix(comma + 1);
    }
    return false;
}

/// @brief Where the header block ends (after its blank line), or 0 while it is incomplete.
size_t HeaderBlockEnd(std::span<const u8> bytes)
{
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const size_t at = text.find("\r\n\r\n");
    return at == std::string_view::npos ? 0 : at + 4;
}

/// @brief Splits a complete header block into its start line and fields; false when a field line is malformed.
bool SplitHeaderBlock(std::span<const u8> bytes, size_t end, std::string_view& startLine,
                      std::vector<HeaderField>& fields)
{
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), end - 2);
    size_t lineEnd = text.find("\r\n");
    startLine = text.substr(0, lineEnd);
    text.remove_prefix(lineEnd + 2);
    while (!text.empty())
    {
        lineEnd = text.find("\r\n");
        const std::string_view line = text.substr(0, lineEnd);
        text.remove_prefix(lineEnd + 2);
        const size_t colon = line.find(':');
        if (colon == 0 || colon == std::string_view::npos)
            return false;
        const std::string_view name = line.substr(0, colon);
        if (name.find_first_of(" \t") != std::string_view::npos)
            return false;
        fields.push_back({name, Trim(line.substr(colon + 1))});
    }
    return true;
}

const HeaderField* FindField(const std::vector<HeaderField>& fields, std::string_view name)
{
    for (const HeaderField& field : fields)
        if (EqualsNoCase(field.name, name))
            return &field;
    return nullptr;
}

size_t CountFields(const std::vector<HeaderField>& fields, std::string_view name)
{
    return static_cast<size_t>(std::count_if(fields.begin(), fields.end(),
                                             [name](const HeaderField& f) { return EqualsNoCase(f.name, name); }));
}

UpgradeRequest RefuseRequest(u16 httpStatus, std::string error)
{
    UpgradeRequest request;
    request.status = ParseStatus::Invalid;
    request.httpStatus = httpStatus;
    request.error = std::move(error);
    return request;
}

UpgradeResponse RefuseResponse(std::string error)
{
    UpgradeResponse response;
    response.status = ParseStatus::Invalid;
    response.error = std::move(error);
    return response;
}

bool IsKnownOpcode(u8 opcode)
{
    switch (static_cast<Opcode>(opcode))
    {
        case Opcode::Continuation:
        case Opcode::Text:
        case Opcode::Binary:
        case Opcode::Close:
        case Opcode::Ping:
        case Opcode::Pong:
            return true;
    }
    return false;
}

ReadResult Fail(u16 code, std::string reason)
{
    ReadResult result;
    result.kind = ReadKind::Error;
    result.code = code;
    result.reason = std::move(reason);
    return result;
}

void AppendUnmasked(std::vector<u8>& out, std::span<const u8> payload, const u8* mask)
{
    const size_t at = out.size();
    out.insert(out.end(), payload.begin(), payload.end());
    if (mask)
        for (size_t i = 0; i < payload.size(); ++i)
            out[at + i] ^= mask[i & 3];
}
} // namespace

bool IsValidCloseCode(u16 code)
{
    if (code >= 3000 && code <= 4999)
        return true;
    switch (code)
    {
        case 1000:
        case 1001:
        case 1002:
        case 1003:
        case 1007:
        case 1008:
        case 1009:
        case 1010:
        case 1011:
        case 1012:
        case 1013:
        case 1014:
            return true;
        default:
            return false;
    }
}

std::string WebSocketAcceptKey(std::string_view key)
{
    std::string text;
    text.reserve(key.size() + kWebSocketGuid.size());
    text.append(key).append(kWebSocketGuid);
    const Sha1Digest digest = Sha1(text);
    return Base64Encode(digest);
}

UpgradeRequest ParseUpgradeRequest(std::span<const u8> bytes)
{
    const size_t end = HeaderBlockEnd(bytes.first(std::min(bytes.size(), kMaxHandshakeSize)));
    if (end == 0)
    {
        if (bytes.size() >= kMaxHandshakeSize)
            return RefuseRequest(400, "request header block over " + std::to_string(kMaxHandshakeSize) + " bytes");
        return {};
    }

    std::string_view startLine;
    std::vector<HeaderField> fields;
    if (!SplitHeaderBlock(bytes, end, startLine, fields))
        return RefuseRequest(400, "malformed header line");

    const size_t firstSpace = startLine.find(' ');
    const size_t secondSpace = startLine.find(' ', firstSpace + 1);
    if (firstSpace == std::string_view::npos || secondSpace == std::string_view::npos)
        return RefuseRequest(400, "malformed request line");
    const std::string_view method = startLine.substr(0, firstSpace);
    const std::string_view target = startLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);
    const std::string_view version = startLine.substr(secondSpace + 1);
    if (version != "HTTP/1.1")
        return RefuseRequest(400, "not HTTP/1.1");
    if (method != "GET")
        return RefuseRequest(405, "method is not GET");
    if (target.empty() || target.front() != '/')
        return RefuseRequest(400, "request target is not a path");

    if (!FindField(fields, "Host"))
        return RefuseRequest(400, "no Host header");
    const HeaderField* upgrade = FindField(fields, "Upgrade");
    if (!upgrade || !HasToken(upgrade->value, "websocket"))
        return RefuseRequest(400, "Upgrade is not websocket");
    const HeaderField* connection = FindField(fields, "Connection");
    if (!connection || !HasToken(connection->value, "Upgrade"))
        return RefuseRequest(400, "Connection does not name Upgrade");
    const HeaderField* wsVersion = FindField(fields, "Sec-WebSocket-Version");
    if (!wsVersion || wsVersion->value != "13")
        return RefuseRequest(426, "Sec-WebSocket-Version is not 13");
    if (CountFields(fields, "Sec-WebSocket-Key") != 1)
        return RefuseRequest(400, "not exactly one Sec-WebSocket-Key");
    const std::string_view key = FindField(fields, "Sec-WebSocket-Key")->value;
    const std::optional<std::vector<u8>> nonce = Base64Decode(key);
    if (!nonce || nonce->size() != 16)
        return RefuseRequest(400, "Sec-WebSocket-Key is not base64 of 16 bytes");

    UpgradeRequest request;
    request.status = ParseStatus::Done;
    request.size = end;
    request.path = target;
    request.key = key;
    return request;
}

std::string BuildUpgradeResponse(std::string_view key)
{
    return "HTTP/1.1 101 Switching Protocols\r\n"
           "Upgrade: websocket\r\n"
           "Connection: Upgrade\r\n"
           "Sec-WebSocket-Accept: " +
           WebSocketAcceptKey(key) + "\r\n\r\n";
}

std::string BuildRefusal(u16 httpStatus)
{
    switch (httpStatus)
    {
        case 405:
            return "HTTP/1.1 405 Method Not Allowed\r\nAllow: GET\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        case 426:
            return "HTTP/1.1 426 Upgrade Required\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                   "Connection: close\r\nContent-Length: 0\r\n\r\n";
        default:
            return "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
    }
}

std::string BuildUpgradeRequest(std::string_view host, std::string_view path, std::string_view key)
{
    std::string request;
    request.append("GET ").append(path).append(" HTTP/1.1\r\nHost: ").append(host);
    request.append("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ").append(key);
    request.append("\r\nSec-WebSocket-Version: 13\r\n\r\n");
    return request;
}

UpgradeResponse ParseUpgradeResponse(std::span<const u8> bytes, std::string_view key)
{
    const size_t end = HeaderBlockEnd(bytes.first(std::min(bytes.size(), kMaxHandshakeSize)));
    if (end == 0)
    {
        if (bytes.size() >= kMaxHandshakeSize)
            return RefuseResponse("response header block over " + std::to_string(kMaxHandshakeSize) + " bytes");
        return {};
    }

    std::string_view statusLine;
    std::vector<HeaderField> fields;
    if (!SplitHeaderBlock(bytes, end, statusLine, fields))
        return RefuseResponse("malformed header line");
    if (!statusLine.starts_with("HTTP/1.1 101"))
        return RefuseResponse("server answered " + std::string(statusLine.substr(0, 64)));
    const HeaderField* upgrade = FindField(fields, "Upgrade");
    if (!upgrade || !HasToken(upgrade->value, "websocket"))
        return RefuseResponse("Upgrade is not websocket");
    const HeaderField* connection = FindField(fields, "Connection");
    if (!connection || !HasToken(connection->value, "Upgrade"))
        return RefuseResponse("Connection does not name Upgrade");
    const HeaderField* accept = FindField(fields, "Sec-WebSocket-Accept");
    if (!accept || accept->value != WebSocketAcceptKey(key))
        return RefuseResponse("Sec-WebSocket-Accept does not match the key");
    // We ask for neither, and a server may not impose one.
    if (FindField(fields, "Sec-WebSocket-Extensions") || FindField(fields, "Sec-WebSocket-Protocol"))
        return RefuseResponse("server selected an extension or subprotocol we did not offer");

    UpgradeResponse response;
    response.status = ParseStatus::Done;
    response.size = end;
    return response;
}

void AppendFrame(std::vector<u8>& out, Opcode opcode, std::span<const u8> payload, bool fin,
                 const std::optional<MaskKey>& mask)
{
    const u8 maskBit = mask ? 0x80 : 0x00;
    const u64 size = payload.size();
    out.push_back(static_cast<u8>((fin ? 0x80 : 0x00) | static_cast<u8>(opcode)));
    if (size < 126)
        out.push_back(static_cast<u8>(maskBit | size));
    else if (size <= 0xFFFF)
    {
        out.push_back(maskBit | 126);
        out.push_back(static_cast<u8>(size >> 8));
        out.push_back(static_cast<u8>(size));
    }
    else
    {
        out.push_back(maskBit | 127);
        for (int shift = 56; shift >= 0; shift -= 8)
            out.push_back(static_cast<u8>(size >> shift));
    }
    if (mask)
        out.insert(out.end(), mask->begin(), mask->end());
    AppendUnmasked(out, payload, mask ? mask->data() : nullptr);
}

void AppendCloseFrame(std::vector<u8>& out, u16 code, std::string_view reason, const std::optional<MaskKey>& mask)
{
    size_t reasonSize = std::min(reason.size(), kMaxControlPayload - 2);
    while (reasonSize > 0 && reasonSize < reason.size() && (static_cast<u8>(reason[reasonSize]) & 0xC0) == 0x80)
        --reasonSize;
    std::array<u8, kMaxControlPayload> payload{};
    payload[0] = static_cast<u8>(code >> 8);
    payload[1] = static_cast<u8>(code);
    std::copy_n(reason.begin(), reasonSize, payload.begin() + 2);
    AppendFrame(out, Opcode::Close, std::span(payload).first(2 + reasonSize), true, mask);
}

MessageReader::MessageReader(Role role, size_t maxMessageSize) : m_MaxMessageSize(maxMessageSize), m_Role(role) {}

ReadResult MessageReader::Read(std::span<const u8> bytes)
{
    if (bytes.size() < 2)
        return {};
    const bool fin = (bytes[0] & 0x80) != 0;
    const u8 opcode = bytes[0] & 0x0F;
    const bool masked = (bytes[1] & 0x80) != 0;
    const u8 shortLength = bytes[1] & 0x7F;
    const bool control = (opcode & 0x08) != 0;

    if ((bytes[0] & 0x70) != 0)
        return Fail(CloseCode::ProtocolError, "reserved bits set");
    if (!IsKnownOpcode(opcode))
        return Fail(CloseCode::ProtocolError, "reserved opcode " + std::to_string(opcode));
    if (m_Role == Role::Server && !masked)
        return Fail(CloseCode::ProtocolError, "unmasked client frame");
    if (m_Role == Role::Client && masked)
        return Fail(CloseCode::ProtocolError, "masked server frame");
    if (control && !fin)
        return Fail(CloseCode::ProtocolError, "fragmented control frame");
    if (control && shortLength > kMaxControlPayload)
        return Fail(CloseCode::ProtocolError, "control frame over 125 bytes");

    size_t header = 2;
    u64 length = shortLength;
    if (shortLength == 126)
    {
        if (bytes.size() < 4)
            return {};
        length = (static_cast<u64>(bytes[2]) << 8) | bytes[3];
        header = 4;
        if (length < 126)
            return Fail(CloseCode::ProtocolError, "length not in its shortest encoding");
    }
    else if (shortLength == 127)
    {
        if (bytes.size() < 10)
            return {};
        length = 0;
        for (size_t i = 2; i < 10; ++i)
            length = (length << 8) | bytes[i];
        header = 10;
        if ((length >> 63) != 0)
            return Fail(CloseCode::ProtocolError, "64-bit length with its top bit set");
        if (length <= 0xFFFF)
            return Fail(CloseCode::ProtocolError, "length not in its shortest encoding");
    }

    const auto type = static_cast<Opcode>(opcode);
    if (!control)
    {
        if (type == Opcode::Continuation && !m_InMessage)
            return Fail(CloseCode::ProtocolError, "continuation frame with no message to continue");
        if (type != Opcode::Continuation && m_InMessage)
            return Fail(CloseCode::ProtocolError, "new message before the fragmented one ended");
        // m_Partial never exceeds the limit, so the subtraction cannot wrap.
        if (length > m_MaxMessageSize - m_Partial.size())
            return Fail(CloseCode::MessageTooBig, "message over " + std::to_string(m_MaxMessageSize) + " bytes");
    }

    const u8* mask = nullptr;
    if (masked)
    {
        if (bytes.size() < header + 4)
            return {};
        mask = bytes.data() + header;
        header += 4;
    }
    if (bytes.size() - header < length)
        return {};
    // A control frame is at most 125 bytes and a data frame at most the message limit, so it fits a size_t.
    const auto payload = bytes.subspan(header, static_cast<size_t>(length));

    ReadResult result;
    result.consumed = header + payload.size();
    switch (type)
    {
        case Opcode::Ping:
        case Opcode::Pong:
            result.kind = type == Opcode::Ping ? ReadKind::Ping : ReadKind::Pong;
            AppendUnmasked(result.payload, payload, mask);
            return result;
        case Opcode::Close:
        {
            if (payload.size() == 1)
                return Fail(CloseCode::ProtocolError, "close frame with a one-byte payload");
            result.kind = ReadKind::Close;
            result.code = CloseCode::NoStatus;
            if (payload.empty())
                return result;
            std::vector<u8> body;
            AppendUnmasked(body, payload, mask);
            result.code = static_cast<u16>((body[0] << 8) | body[1]);
            if (!IsValidCloseCode(result.code))
                return Fail(CloseCode::ProtocolError, "invalid close code " + std::to_string(result.code));
            const auto reason = std::span<const u8>(body).subspan(2);
            if (!IsValidUtf8(reason))
                return Fail(CloseCode::InvalidPayload, "close reason is not UTF-8");
            result.reason.assign(reason.begin(), reason.end());
            return result;
        }
        default:
            break;
    }

    if (type != Opcode::Continuation)
        m_PartialBinary = type == Opcode::Binary;
    if (fin && !m_InMessage)
        AppendUnmasked(result.payload, payload, mask);
    else
    {
        AppendUnmasked(m_Partial, payload, mask);
        m_InMessage = !fin;
        if (!fin)
        {
            result.kind = ReadKind::Fragment;
            return result;
        }
        result.payload = std::move(m_Partial);
        m_Partial.clear();
    }
    result.kind = ReadKind::Message;
    result.binary = m_PartialBinary;
    if (!result.binary && !IsValidUtf8(result.payload))
        return Fail(CloseCode::InvalidPayload, "text message is not UTF-8");
    return result;
}

} // namespace UHE::Net

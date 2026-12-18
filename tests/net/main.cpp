// WebSocket transport harness: SHA-1, base64 and UTF-8, the RFC 6455
// handshake and framing as pure functions over buffers, then a server and two
// clients on 127.0.0.1 (a port the system picks) exchanging messages, a raw
// socket breaking the protocol on purpose, and both close directions.

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include "UHE/Net/Encoding.h"
#include "UHE/Net/Socket.h"
#include "UHE/Net/WebSocket.h"
#include "UHE/Net/WebSocketProtocol.h"

using namespace UHE::Net;
using namespace std::chrono_literals;

namespace
{
int g_failures = 0;

void check(bool condition, const std::string& what)
{
    std::cout << (condition ? "  ok   - " : "  FAIL - ") << what << '\n';
    g_failures += condition ? 0 : 1;
}

void section(const char* name)
{
    std::cout << "\n[ " << name << " ]\n";
}

std::string Hex(std::span<const u8> bytes)
{
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    for (u8 byte : bytes)
    {
        out += kDigits[byte >> 4];
        out += kDigits[byte & 15];
    }
    return out;
}

std::span<const u8> Bytes(std::string_view text)
{
    return {reinterpret_cast<const u8*>(text.data()), text.size()};
}

std::vector<u8> Pattern(size_t size)
{
    std::vector<u8> bytes(size);
    for (size_t i = 0; i < size; ++i)
        bytes[i] = static_cast<u8>((i * 131 + i / 251) & 0xFF);
    return bytes;
}

std::vector<u8> Frame(Opcode opcode, std::span<const u8> payload, bool fin = true,
                      const std::optional<MaskKey>& mask = MaskKey{1, 2, 3, 4})
{
    std::vector<u8> out;
    AppendFrame(out, opcode, payload, fin, mask);
    return out;
}

constexpr std::string_view kRfcRequest = "GET /chat HTTP/1.1\r\n"
                                         "Host: server.example.com\r\n"
                                         "Upgrade: websocket\r\n"
                                         "Connection: Upgrade\r\n"
                                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                         "Origin: http://example.com\r\n"
                                         "Sec-WebSocket-Version: 13\r\n\r\n";

UpgradeRequest ParseRequestWith(std::string_view from, std::string_view to)
{
    std::string request(kRfcRequest);
    request.replace(request.find(from), from.size(), to);
    return ParseUpgradeRequest(Bytes(request));
}

void TestEncodings()
{
    section("sha-1 and base64");
    check(Hex(Sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d", "SHA-1(\"abc\")");
    check(Hex(Sha1("")) == "da39a3ee5e6b4b0d3255bfef95601890afd80709", "SHA-1(\"\")");
    check(Hex(Sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
              "84983e441c3bd26ebaae4aa1f95129e5e54670f1",
          "SHA-1 of 56 bytes, whose length spills into a second padding block");
    check(Hex(Sha1(std::string(1000000, 'a'))) == "34aa973cd4c4daa4f61eeb2bdbad27316534016f",
          "SHA-1 of a million 'a's");

    const std::pair<std::string_view, std::string_view> vectors[] = {
        {"", ""},
        {"f", "Zg=="},
        {"fo", "Zm8="},
        {"foo", "Zm9v"},
        {"foob", "Zm9vYg=="},
        {"fooba", "Zm9vYmE="},
        {"foobar", "Zm9vYmFy"},
    };
    bool encoded = true;
    bool decoded = true;
    for (const auto& [plain, base64] : vectors)
    {
        encoded = encoded && Base64Encode(Bytes(plain)) == base64;
        const auto back = Base64Decode(base64);
        decoded = decoded && back && std::string(back->begin(), back->end()) == plain;
    }
    check(encoded, "base64 encodes the RFC 4648 vectors");
    check(decoded, "base64 decodes them back");
    check(!Base64Decode("Zm9") && !Base64Decode("Zm=v") && !Base64Decode("Zm9v!A==") && !Base64Decode("===="),
          "base64 refuses a bad length, inner padding, foreign characters and all-padding");

    section("utf-8");
    check(IsValidUtf8(Bytes("h\xC3\xA9llo \xE2\x82\xAC \xF0\x9D\x84\x9E")), "2-, 3- and 4-byte sequences pass");
    check(!IsValidUtf8(Bytes("\xC0\x80")), "an overlong NUL fails");
    check(!IsValidUtf8(Bytes("\xED\xA0\x80")), "a UTF-16 surrogate fails");
    check(!IsValidUtf8(Bytes("\xF4\x90\x80\x80")), "a code point past U+10FFFF fails");
    check(!IsValidUtf8(Bytes("\xE2\x82")), "a truncated sequence fails");
    check(!IsValidUtf8(Bytes("\x80")), "a lone continuation byte fails");
}

void TestHandshake()
{
    section("handshake");
    check(WebSocketAcceptKey("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=",
          "the RFC 6455 example key gives its example accept value");

    const UpgradeRequest request = ParseUpgradeRequest(Bytes(kRfcRequest));
    check(request.status == ParseStatus::Done && request.path == "/chat" && request.key == "dGhlIHNhbXBsZSBub25jZQ==" &&
              request.size == kRfcRequest.size(),
          "the RFC example request parses, with its path, key and size");

    bool needMore = true;
    for (size_t size = 0; size < kRfcRequest.size(); ++size)
        needMore = needMore && ParseUpgradeRequest(Bytes(kRfcRequest.substr(0, size))).status == ParseStatus::NeedMore;
    check(needMore, "every prefix of the request asks for more");

    const std::string withFrame = std::string(kRfcRequest) + "\x81\x80";
    const UpgradeRequest followed = ParseUpgradeRequest(Bytes(withFrame));
    check(followed.status == ParseStatus::Done && followed.size == kRfcRequest.size(),
          "bytes after the blank line are left for the frames");

    check(ParseRequestWith("Connection: Upgrade", "connection: keep-alive, upgrade").status == ParseStatus::Done &&
              ParseRequestWith("Upgrade: websocket", "UPGRADE:   WebSocket  ").status == ParseStatus::Done,
          "header names and tokens are case-insensitive, Connection may list several");

    const auto refused = [](const UpgradeRequest& r, u16 status)
    { return r.status == ParseStatus::Invalid && r.httpStatus == status && !r.error.empty(); };
    check(refused(ParseRequestWith("GET /chat", "POST /chat"), 405), "a POST is refused with 405");
    check(refused(ParseRequestWith("HTTP/1.1\r\nHost", "HTTP/1.0\r\nHost"), 400), "HTTP/1.0 is refused");
    check(refused(ParseRequestWith("Upgrade: websocket\r\n", ""), 400), "a missing Upgrade is refused");
    check(refused(ParseRequestWith("Connection: Upgrade", "Connection: keep-alive"), 400),
          "a Connection without Upgrade is refused");
    check(refused(ParseRequestWith("Host: server.example.com\r\n", ""), 400), "a missing Host is refused");
    check(refused(ParseRequestWith("Version: 13", "Version: 8"), 426), "another protocol version is refused with 426");
    check(refused(ParseRequestWith("dGhlIHNhbXBsZSBub25jZQ==", "c2hvcnQ="), 400),
          "a key that is not 16 bytes is refused");
    check(refused(ParseRequestWith("dGhlIHNhbXBsZSBub25jZQ==", "dGhlIHNhbXBsZSBub25jZQ$="), 400),
          "a key that is not base64 is refused");
    check(refused(ParseRequestWith("Origin: http://example.com\r\n", "Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n"),
                  400),
          "two keys are refused");
    check(refused(ParseRequestWith("Origin: http://example.com", "no colon here"), 400),
          "a header line without a colon is refused");
    check(refused(ParseUpgradeRequest(Bytes(std::string(kMaxHandshakeSize, 'x'))), 400),
          "a header block that never ends is refused at the size limit");
    check(BuildRefusal(426).find("Sec-WebSocket-Version: 13") != std::string::npos, "a 426 names the version we speak");

    const std::string key = "AQIDBAUGBwgJCgsMDQ4PEA==";
    const std::string built = BuildUpgradeRequest("127.0.0.1:9000", "/sim?id=3", key);
    const UpgradeRequest roundTrip = ParseUpgradeRequest(Bytes(built));
    check(roundTrip.status == ParseStatus::Done && roundTrip.path == "/sim?id=3" && roundTrip.key == key,
          "our client's request is one our server accepts");

    const std::string response = BuildUpgradeResponse(key);
    const UpgradeResponse accepted = ParseUpgradeResponse(Bytes(response), key);
    check(accepted.status == ParseStatus::Done && accepted.size == response.size(),
          "our server's response is one our client accepts");
    check(ParseUpgradeResponse(Bytes(response), "dGhlIHNhbXBsZSBub25jZQ==").status == ParseStatus::Invalid,
          "an accept value for another key is refused");
    check(ParseUpgradeResponse(Bytes(BuildRefusal(400)), key).status == ParseStatus::Invalid,
          "a non-101 response is refused");
    std::string withExtension = response;
    withExtension.insert(withExtension.size() - 2, "Sec-WebSocket-Extensions: permessage-deflate\r\n");
    check(ParseUpgradeResponse(Bytes(withExtension), key).status == ParseStatus::Invalid,
          "an extension we did not offer is refused");
}

void TestFrames()
{
    section("frame encoding");
    const std::vector<u8> hello = Frame(Opcode::Text, Bytes("Hello"), true, std::nullopt);
    check(Hex(hello) == "810548656c6c6f", "unmasked \"Hello\" matches RFC 6455 §5.7");
    const std::vector<u8> maskedHello = Frame(Opcode::Text, Bytes("Hello"), true, MaskKey{0x37, 0xfa, 0x21, 0x3d});
    check(Hex(maskedHello) == "818537fa213d7f9f4d5158", "masked \"Hello\" matches RFC 6455 §5.7");
    MessageReader rfcReader(Role::Server, 1024);
    const ReadResult rfcRead = rfcReader.Read(maskedHello);
    check(rfcRead.kind == ReadKind::Message && !rfcRead.binary &&
              std::string(rfcRead.payload.begin(), rfcRead.payload.end()) == "Hello" &&
              rfcRead.consumed == maskedHello.size(),
          "a server unmasks it");

    struct LengthCase
    {
        size_t size;
        u8 marker;
        size_t header;
    };
    for (const LengthCase& c : {LengthCase{0, 0, 2}, LengthCase{125, 125, 2}, LengthCase{126, 126, 4},
                                LengthCase{65535, 126, 4}, LengthCase{65536, 127, 10}, LengthCase{200000, 127, 10}})
    {
        const std::vector<u8> payload = Pattern(c.size);
        const std::vector<u8> fromClient = Frame(Opcode::Binary, payload, true, MaskKey{0xA1, 0xB2, 0xC3, 0xD4});
        const std::vector<u8> fromServer = Frame(Opcode::Binary, payload, true, std::nullopt);
        MessageReader server(Role::Server, 1 << 20);
        MessageReader client(Role::Client, 1 << 20);
        const ReadResult atServer = server.Read(fromClient);
        const ReadResult atClient = client.Read(fromServer);
        const std::string name = std::to_string(c.size) + "-byte payload";
        check((fromClient[1] & 0x7F) == c.marker && fromClient.size() == c.header + 4 + c.size &&
                  fromServer.size() == c.header + c.size,
              name + ": shortest length encoding");
        check(atServer.kind == ReadKind::Message && atServer.binary && atServer.payload == payload &&
                  atServer.consumed == fromClient.size(),
              name + ": masked round trip");
        check(atClient.kind == ReadKind::Message && atClient.payload == payload &&
                  atClient.consumed == fromServer.size(),
              name + ": unmasked round trip");
    }

    const std::vector<u8> big = Frame(Opcode::Binary, Pattern(70000));
    MessageReader partial(Role::Server, 1 << 20);
    bool waits = true;
    for (size_t size : {size_t{0}, size_t{1}, size_t{2}, size_t{9}, size_t{13}, big.size() - 1})
    {
        const ReadResult r = partial.Read(std::span(big).first(size));
        waits = waits && r.kind == ReadKind::NeedMore && r.consumed == 0;
    }
    check(waits, "a frame cut anywhere asks for more and consumes nothing");
    std::vector<u8> two = Frame(Opcode::Text, Bytes("one"));
    const std::vector<u8> second = Frame(Opcode::Text, Bytes("two"));
    two.insert(two.end(), second.begin(), second.end());
    MessageReader pair(Role::Server, 1024);
    const ReadResult first = pair.Read(two);
    const ReadResult next = pair.Read(std::span(two).subspan(first.consumed));
    check(first.kind == ReadKind::Message && next.kind == ReadKind::Message &&
              std::string(next.payload.begin(), next.payload.end()) == "two",
          "two frames in one buffer read one at a time");

    section("fragmentation and control frames");
    {
        // RFC 6455 §5.7: "Hel" + "lo", unmasked, with a ping between the fragments.
        MessageReader reader(Role::Client, 1024);
        const std::vector<u8> start = Frame(Opcode::Text, Bytes("Hel"), false, std::nullopt);
        const std::vector<u8> ping = Frame(Opcode::Ping, Bytes("are you there"), true, std::nullopt);
        const std::vector<u8> end = Frame(Opcode::Continuation, Bytes("lo"), true, std::nullopt);
        check(Hex(start) == "010348656c" && Hex(end) == "80026c6f", "the fragments match the RFC's bytes");
        const ReadResult a = reader.Read(start);
        const ReadResult b = reader.Read(ping);
        const ReadResult c = reader.Read(end);
        check(a.kind == ReadKind::Fragment && a.consumed == start.size(), "the first fragment is held back");
        check(b.kind == ReadKind::Ping && std::string(b.payload.begin(), b.payload.end()) == "are you there",
              "a ping between fragments comes through with its data");
        check(c.kind == ReadKind::Message && !c.binary && std::string(c.payload.begin(), c.payload.end()) == "Hello",
              "the last fragment completes the text message");
    }
    {
        MessageReader reader(Role::Server, 1024);
        const std::vector<u8> payload = Pattern(300);
        const ReadResult a = reader.Read(Frame(Opcode::Binary, std::span(payload).first(100), false));
        const ReadResult b = reader.Read(Frame(Opcode::Continuation, std::span(payload).subspan(100, 100), false));
        const ReadResult c = reader.Read(Frame(Opcode::Continuation, std::span(payload).subspan(200), true));
        check(a.kind == ReadKind::Fragment && b.kind == ReadKind::Fragment && c.kind == ReadKind::Message && c.binary &&
                  c.payload == payload,
              "three binary fragments reassemble into one message");
        const ReadResult after = reader.Read(Frame(Opcode::Text, Bytes("next")));
        check(after.kind == ReadKind::Message && !after.binary, "the reader is ready for a new message after one");
    }
    {
        MessageReader reader(Role::Server, 1024);
        (void)reader.Read(Frame(Opcode::Text, Bytes("\xE2"), false));
        const ReadResult euro = reader.Read(Frame(Opcode::Continuation, Bytes("\x82\xAC"), true));
        check(euro.kind == ReadKind::Message && euro.payload.size() == 3,
              "a character split across fragments is checked as a whole");
    }
    {
        MessageReader reader(Role::Server, 1024);
        const ReadResult pong = reader.Read(Frame(Opcode::Pong, Bytes("p")));
        check(pong.kind == ReadKind::Pong && pong.payload.size() == 1, "a pong is read");

        std::vector<u8> close;
        AppendCloseFrame(close, 1000, "bye", MaskKey{9, 8, 7, 6});
        const ReadResult closed = reader.Read(close);
        check(closed.kind == ReadKind::Close && closed.code == 1000 && closed.reason == "bye",
              "a close frame carries its code and reason");
        MessageReader empty(Role::Server, 1024);
        const ReadResult noStatus = empty.Read(Frame(Opcode::Close, {}));
        check(noStatus.kind == ReadKind::Close && noStatus.code == CloseCode::NoStatus,
              "a close frame with no code reads as 1005");

        std::string longReason;
        for (int i = 0; i < 70; ++i)
            longReason += "\xC3\xA9";
        std::vector<u8> truncated;
        AppendCloseFrame(truncated, 4001, longReason);
        MessageReader client(Role::Client, 1024);
        const ReadResult cut = client.Read(truncated);
        check(truncated[1] == 124 && cut.kind == ReadKind::Close && cut.reason.size() == 122,
              "a long close reason is cut to fit a control frame, between characters");
    }

    section("protocol violations");
    const auto failsWith = [](Role role, const std::vector<u8>& bytes, u16 code, size_t limit = 1024)
    {
        MessageReader reader(role, limit);
        const ReadResult r = reader.Read(bytes);
        return r.kind == ReadKind::Error && r.code == code && r.consumed == 0 && !r.reason.empty();
    };
    check(failsWith(Role::Server, Frame(Opcode::Text, Bytes("hi"), true, std::nullopt), CloseCode::ProtocolError),
          "a server refuses an unmasked client frame");
    check(failsWith(Role::Client, Frame(Opcode::Text, Bytes("hi")), CloseCode::ProtocolError),
          "a client refuses a masked server frame");
    std::vector<u8> reservedBit = Frame(Opcode::Text, Bytes("hi"));
    reservedBit[0] |= 0x40;
    check(failsWith(Role::Server, reservedBit, CloseCode::ProtocolError), "a reserved bit is refused");
    bool opcodes = true;
    for (u8 opcode : {u8{0x3}, u8{0x7}, u8{0xB}, u8{0xF}})
    {
        std::vector<u8> frame = Frame(Opcode::Text, Bytes("hi"));
        frame[0] = static_cast<u8>(0x80 | opcode);
        opcodes = opcodes && failsWith(Role::Server, frame, CloseCode::ProtocolError);
    }
    check(opcodes, "reserved opcodes are refused");
    check(failsWith(Role::Server, Frame(Opcode::Ping, Bytes("x"), false), CloseCode::ProtocolError),
          "a fragmented ping is refused");
    check(failsWith(Role::Server, Frame(Opcode::Ping, Pattern(126)), CloseCode::ProtocolError),
          "a ping over 125 bytes is refused");
    check(failsWith(Role::Server, Frame(Opcode::Continuation, Bytes("x")), CloseCode::ProtocolError),
          "a continuation with no message is refused");
    check(failsWith(Role::Client, {0x81, 0x7E, 0x00, 0x05, 'h', 'e', 'l', 'l', 'o'}, CloseCode::ProtocolError),
          "a 16-bit length under 126 is refused");
    check(failsWith(Role::Client, {0x82, 0x7F, 0x80, 0, 0, 0, 0, 0, 0, 1}, CloseCode::ProtocolError),
          "a 64-bit length with its top bit set is refused");
    check(failsWith(Role::Server, Frame(Opcode::Text, Bytes("\xC0\x80")), CloseCode::InvalidPayload),
          "text that is not UTF-8 is refused with 1007");
    check(failsWith(Role::Server, Frame(Opcode::Close, Bytes("\x03")), CloseCode::ProtocolError),
          "a one-byte close payload is refused");
    check(failsWith(Role::Server, Frame(Opcode::Close, Bytes("\x03\xED")), CloseCode::ProtocolError),
          "close code 1005 on the wire is refused");
    check(failsWith(Role::Server, Frame(Opcode::Close, Bytes("\x03\xE8\xC0\x80")), CloseCode::InvalidPayload),
          "a close reason that is not UTF-8 is refused with 1007");
    {
        MessageReader reader(Role::Server, 1024);
        (void)reader.Read(Frame(Opcode::Text, Bytes("a"), false));
        const ReadResult r = reader.Read(Frame(Opcode::Text, Bytes("b")));
        check(r.kind == ReadKind::Error && r.code == CloseCode::ProtocolError,
              "a new message inside a fragmented one is refused");
    }

    // Only the header: the limit must hold before the payload is buffered.
    const std::vector<u8> oversized = Frame(Opcode::Binary, Pattern(2000));
    check(failsWith(Role::Server, std::vector<u8>(oversized.begin(), oversized.begin() + 8), CloseCode::MessageTooBig,
                    1999),
          "a frame over the message limit is refused from its header alone");
    check(!failsWith(Role::Server, oversized, CloseCode::MessageTooBig, 2000), "a message at the limit is fine");
    {
        MessageReader reader(Role::Server, 1000);
        const ReadResult a = reader.Read(Frame(Opcode::Binary, Pattern(600), false));
        const ReadResult b = reader.Read(Frame(Opcode::Continuation, Pattern(600)));
        check(a.kind == ReadKind::Fragment && b.kind == ReadKind::Error && b.code == CloseCode::MessageTooBig,
              "fragments adding up past the limit are refused");
    }
}

/// @brief Polls a server and its clients, keeping every event, until a condition holds or five seconds pass.
struct Loop
{
    WebSocketServer* server = nullptr;
    std::vector<WebSocketClient*> clients;
    std::vector<WebSocketEvent> serverEvents;
    std::vector<std::vector<WebSocketEvent>> clientEvents;

    bool Until(const std::function<bool()>& done)
    {
        clientEvents.resize(clients.size());
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (server)
                for (WebSocketEvent& event : server->Poll())
                    serverEvents.push_back(std::move(event));
            for (size_t i = 0; i < clients.size(); ++i)
                for (WebSocketEvent& event : clients[i]->Poll())
                    clientEvents[i].push_back(std::move(event));
            if (done())
                return true;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }
};

size_t Count(const std::vector<WebSocketEvent>& events, WebSocketEventType type, ConnectionId id = 0)
{
    return static_cast<size_t>(std::count_if(events.begin(), events.end(), [&](const WebSocketEvent& e)
                                             { return e.type == type && (id == 0 || e.connection == id); }));
}

const WebSocketEvent* Last(const std::vector<WebSocketEvent>& events, WebSocketEventType type)
{
    for (auto it = events.rbegin(); it != events.rend(); ++it)
        if (it->type == type)
            return &*it;
    return nullptr;
}

void TestLoopback()
{
    section("loopback: server and two clients");
    WebSocketServer server;
    std::string error;
    check(server.Listen("127.0.0.1", 0, &error) && server.Port() != 0, "the server listens on a port it picked");

    WebSocketClient a;
    WebSocketClient b;
    Loop loop{&server, {&a, &b}};
    check(a.Connect("127.0.0.1", server.Port(), "/a", &error), "client A starts connecting");
    check(!a.Connect("127.0.0.1", server.Port(), "/a"), "a second Connect while one is in progress is refused");
    check(loop.Until([&] { return a.IsOpen() && Count(loop.serverEvents, WebSocketEventType::Connected) == 1; }),
          "client A and the server both see the connection");
    const ConnectionId idA = loop.serverEvents.back().connection;
    check(b.Connect("127.0.0.1", server.Port(), "/b", &error), "client B starts connecting");
    check(loop.Until([&] { return b.IsOpen() && Count(loop.serverEvents, WebSocketEventType::Connected) == 2; }),
          "client B connects too");
    const ConnectionId idB = loop.serverEvents.back().connection;
    check(idA != idB && server.OpenConnectionCount() == 2, "the server holds two connections with their own ids");

    loop.serverEvents.clear();
    const std::vector<u8> fewBytes = {0, 1, 2, 255};
    check(a.SendText("hello from A") && b.SendBinary(fewBytes), "both clients send");
    check(loop.Until([&] { return Count(loop.serverEvents, WebSocketEventType::Message) == 2; }),
          "the server receives both messages");
    bool fromA = false;
    bool fromB = false;
    for (const WebSocketEvent& e : loop.serverEvents)
    {
        fromA = fromA || (e.connection == idA && !e.binary && e.Text() == "hello from A");
        fromB = fromB || (e.connection == idB && e.binary && e.data == fewBytes);
    }
    check(fromA && fromB, "each arrives with its sender's id, its type and its bytes");

    check(server.SendText(idA, "to A") && server.SendBinary(idB, fewBytes), "the server answers each client");
    check(!server.SendText(9999, "nobody"), "sending to an unknown id fails");
    check(loop.Until(
              [&]
              {
                  return Count(loop.clientEvents[0], WebSocketEventType::Message) == 1 &&
                         Count(loop.clientEvents[1], WebSocketEventType::Message) == 1;
              }),
          "each client gets its answer");
    const WebSocketEvent* toA = Last(loop.clientEvents[0], WebSocketEventType::Message);
    const WebSocketEvent* toB = Last(loop.clientEvents[1], WebSocketEventType::Message);
    check(toA && toA->Text() == "to A" && toB && toB->binary && toB->data == fewBytes, "with the right contents");

    const std::vector<u8> mebibyte = Pattern(1 << 20);
    loop.serverEvents.clear();
    check(a.SendBinary(mebibyte) && server.SendBinary(idB, mebibyte), "a 1 MiB message goes each way");
    check(loop.Until(
              [&]
              {
                  return Count(loop.serverEvents, WebSocketEventType::Message) == 1 &&
                         Count(loop.clientEvents[1], WebSocketEventType::Message) == 2;
              }),
          "both 1 MiB messages arrive");
    const WebSocketEvent* bigAtServer = Last(loop.serverEvents, WebSocketEventType::Message);
    const WebSocketEvent* bigAtB = Last(loop.clientEvents[1], WebSocketEventType::Message);
    check(bigAtServer && bigAtServer->data == mebibyte && bigAtB && bigAtB->data == mebibyte,
          "and arrive intact, reassembled from partial reads");

    check(server.BroadcastText("to everyone") == 2, "a broadcast goes to both open connections");
    check(loop.Until(
              [&]
              {
                  const WebSocketEvent* atA = Last(loop.clientEvents[0], WebSocketEventType::Message);
                  const WebSocketEvent* atB = Last(loop.clientEvents[1], WebSocketEventType::Message);
                  return atA && atA->Text() == "to everyone" && atB && atB->Text() == "to everyone";
              }),
          "both clients receive it");

    section("loopback: closing");
    check(a.Close(CloseCode::Normal, "done"), "client A starts the close handshake");
    check(!a.SendText("too late"), "a closing client sends no more messages");
    check(loop.Until(
              [&]
              {
                  return Count(loop.serverEvents, WebSocketEventType::Disconnected, idA) == 1 &&
                         Count(loop.clientEvents[0], WebSocketEventType::Disconnected) == 1;
              }),
          "both ends of A see it end");
    const WebSocketEvent* serverSawA = Last(loop.serverEvents, WebSocketEventType::Disconnected);
    const WebSocketEvent* aSaw = Last(loop.clientEvents[0], WebSocketEventType::Disconnected);
    check(serverSawA && serverSawA->closeCode == CloseCode::Normal && serverSawA->reason == "done",
          "the server gets A's code and reason");
    check(aSaw && aSaw->closeCode == CloseCode::Normal, "A gets the server's echo of its code");
    check(!a.IsOpen() && server.OpenConnectionCount() == 1, "A is gone and B stays");

    check(server.Close(idB, 4000, "server going down"), "the server starts closing B");
    check(loop.Until(
              [&]
              {
                  return Count(loop.serverEvents, WebSocketEventType::Disconnected, idB) == 1 &&
                         Count(loop.clientEvents[1], WebSocketEventType::Disconnected) == 1;
              }),
          "both ends of B see it end");
    const WebSocketEvent* bSaw = Last(loop.clientEvents[1], WebSocketEventType::Disconnected);
    const WebSocketEvent* serverSawB = Last(loop.serverEvents, WebSocketEventType::Disconnected);
    check(bSaw && bSaw->closeCode == 4000 && bSaw->reason == "server going down",
          "B gets the server's code and reason");
    check(serverSawB && serverSawB->closeCode == 4000, "the server gets B's echo");
    check(server.OpenConnectionCount() == 0 && !b.IsOpen(), "nothing is left open");
    check(Count(loop.serverEvents, WebSocketEventType::Disconnected) == 2 &&
              Count(loop.clientEvents[0], WebSocketEventType::Disconnected) == 1 &&
              Count(loop.clientEvents[1], WebSocketEventType::Disconnected) == 1,
          "every connection reported exactly one Disconnected");

    loop.serverEvents.clear();
    check(b.Connect("127.0.0.1", server.Port(), "/again") &&
              loop.Until([&] { return b.IsOpen() && Count(loop.serverEvents, WebSocketEventType::Connected) == 1; }),
          "a client connects again after a close");
    std::string pathError;
    check(!a.Connect("127.0.0.1", server.Port(), "no slash", &pathError) && !pathError.empty() &&
              !a.Connect("127.0.0.1", server.Port(), "/a b\r\nX: y"),
          "a path that is not a clean request target is refused");
}

/// @brief Reads from a raw socket until \p done says the bytes so far are enough, or five seconds pass.
bool ReadUntil(TcpSocket& socket, std::vector<u8>& into, WebSocketServer& server,
               const std::function<bool(const std::vector<u8>&)>& done, bool* closed = nullptr)
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    std::array<u8, 4096> chunk{};
    while (std::chrono::steady_clock::now() < deadline)
    {
        (void)server.Poll();
        const IoResult result = socket.Receive(chunk);
        if (result.status == IoStatus::Ok)
            into.insert(into.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(result.bytes));
        if (result.status == IoStatus::Closed && closed)
            *closed = true;
        if (done(into))
            return true;
        if (result.status != IoStatus::Ok)
            std::this_thread::sleep_for(1ms);
    }
    return false;
}

bool SendAll(TcpSocket& socket, std::span<const u8> bytes)
{
    while (!bytes.empty())
    {
        const IoResult result = socket.Send(bytes);
        if (result.status == IoStatus::Failed || result.status == IoStatus::Closed)
            return false;
        bytes = bytes.subspan(result.bytes);
    }
    return true;
}

bool HasHeaderEnd(const std::vector<u8>& bytes)
{
    return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()).find("\r\n\r\n") !=
           std::string_view::npos;
}

ConnectState WaitConnected(TcpSocket& socket, WebSocketServer& server)
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    ConnectState state = ConnectState::Pending;
    while (state == ConnectState::Pending && std::chrono::steady_clock::now() < deadline)
    {
        (void)server.Poll();
        state = socket.PollConnect();
    }
    return state;
}

void TestRawPeers()
{
    section("raw peers breaking the protocol");
    WebSocketServer server;
    check(server.Listen("127.0.0.1", 0), "a server listens");

    {
        TcpSocket raw = TcpSocket::Connect("127.0.0.1", server.Port());
        check(raw.IsValid() && WaitConnected(raw, server) == ConnectState::Connected, "a raw socket connects");
        check(SendAll(raw, Bytes("GET / HTTP/1.1\r\nHost: x\r\n\r\n")), "and sends a request with no upgrade");
        std::vector<u8> reply;
        bool closed = false;
        check(ReadUntil(
                  raw, reply, server, [&](const std::vector<u8>&) { return closed; }, &closed),
              "the server answers and then ends the connection");
        check(std::string(reply.begin(), reply.end()).starts_with("HTTP/1.1 400"), "with a 400");
        std::vector<WebSocketEvent> events;
        for (int i = 0; i < 10; ++i)
            for (WebSocketEvent& event : server.Poll())
                events.push_back(std::move(event));
        check(events.empty(), "a refused handshake is no event for the application");
    }

    {
        TcpSocket raw = TcpSocket::Connect("127.0.0.1", server.Port());
        check(raw.IsValid() && WaitConnected(raw, server) == ConnectState::Connected, "a second raw socket connects");
        const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
        check(SendAll(raw, Bytes(BuildUpgradeRequest("127.0.0.1", "/", key))), "and sends a valid upgrade");
        std::vector<u8> reply;
        check(ReadUntil(raw, reply, server, HasHeaderEnd), "the server answers");
        const UpgradeResponse response = ParseUpgradeResponse(reply, key);
        check(response.status == ParseStatus::Done && response.size == reply.size(), "with a valid 101");

        check(SendAll(raw, Frame(Opcode::Ping, Bytes("echo me"))), "a masked ping goes out");
        MessageReader reader(Role::Client, 1024);
        ReadResult pong;
        std::vector<u8> frames;
        check(ReadUntil(raw, frames, server,
                        [&](const std::vector<u8>& bytes)
                        {
                            pong = reader.Read(bytes);
                            return pong.kind != ReadKind::NeedMore;
                        }),
              "a frame comes back");
        check(pong.kind == ReadKind::Pong && std::string(pong.payload.begin(), pong.payload.end()) == "echo me",
              "it is a pong with the ping's data");
        frames.erase(frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(pong.consumed));

        check(SendAll(raw, Frame(Opcode::Text, Bytes("unmasked"), true, std::nullopt)), "an unmasked frame goes out");
        ReadResult close;
        check(ReadUntil(raw, frames, server,
                        [&](const std::vector<u8>& bytes)
                        {
                            close = reader.Read(bytes);
                            return close.kind != ReadKind::NeedMore;
                        }),
              "the server answers it");
        check(close.kind == ReadKind::Close && close.code == CloseCode::ProtocolError,
              "with a close frame carrying 1002");
        std::vector<u8> echo;
        AppendCloseFrame(echo, CloseCode::ProtocolError, {}, MaskKey{1, 2, 3, 4});
        check(SendAll(raw, echo), "the raw peer answers the close");
        raw.Close();

        std::vector<WebSocketEvent> events;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (events.empty() && std::chrono::steady_clock::now() < deadline)
            for (WebSocketEvent& event : server.Poll())
                if (event.type == WebSocketEventType::Disconnected)
                    events.push_back(std::move(event));
        check(events.size() == 1 && events[0].closeCode == CloseCode::ProtocolError && !events[0].reason.empty(),
              "the server reports the connection failed with 1002 and why");
    }

    section("message limit and failed connects");
    {
        WebSocketConfig config;
        config.maxMessageSize = 1024;
        WebSocketServer limited(config);
        check(limited.Listen("127.0.0.1", 0), "a server with a 1 KiB limit listens");
        WebSocketClient client;
        Loop loop{&limited, {&client}};
        check(client.Connect("127.0.0.1", limited.Port()) && loop.Until([&] { return client.IsOpen(); }),
              "a client connects");
        check(client.SendBinary(Pattern(2000)), "and sends 2000 bytes");
        check(loop.Until(
                  [&]
                  {
                      return Count(loop.clientEvents[0], WebSocketEventType::Disconnected) == 1 &&
                             Count(loop.serverEvents, WebSocketEventType::Disconnected) == 1;
                  }),
              "both ends see the connection end");
        const WebSocketEvent* atClient = Last(loop.clientEvents[0], WebSocketEventType::Disconnected);
        const WebSocketEvent* atServer = Last(loop.serverEvents, WebSocketEventType::Disconnected);
        check(atClient && atClient->closeCode == CloseCode::MessageTooBig, "the client is told 1009");
        check(atServer && atServer->closeCode == CloseCode::MessageTooBig &&
                  Count(loop.serverEvents, WebSocketEventType::Message) == 0,
              "the server reports 1009 and never delivered the message");
    }
    {
        u16 freePort = 0;
        {
            TcpSocket probe = TcpSocket::Listen("127.0.0.1", 0);
            freePort = probe.LocalPort();
        }
        WebSocketClient client;
        Loop loop{nullptr, {&client}};
        std::string error;
        const bool started = client.Connect("127.0.0.1", freePort, "/", &error);
        const bool ended =
            !started || loop.Until([&] { return Count(loop.clientEvents[0], WebSocketEventType::Disconnected) == 1; });
        const WebSocketEvent* failed = started ? Last(loop.clientEvents[0], WebSocketEventType::Disconnected) : nullptr;
        check(ended && (started ? failed && failed->closeCode == CloseCode::Abnormal &&
                                      Count(loop.clientEvents[0], WebSocketEventType::Connected) == 0
                                : !error.empty()),
              "connecting to a closed port fails, reported as 1006 with no Connected");
    }
}

/// @brief A raw socket that finished the upgrade with \p server, or an invalid one.
TcpSocket OpenUpgraded(WebSocketServer& server)
{
    TcpSocket raw = TcpSocket::Connect("127.0.0.1", server.Port());
    if (!raw.IsValid() || WaitConnected(raw, server) != ConnectState::Connected)
        return {};
    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    std::vector<u8> reply;
    if (!SendAll(raw, Bytes(BuildUpgradeRequest("127.0.0.1", "/", key))) ||
        !ReadUntil(raw, reply, server, HasHeaderEnd) || ParseUpgradeResponse(reply, key).status != ParseStatus::Done)
        return {};
    return raw;
}

std::vector<WebSocketEvent> PollDisconnects(WebSocketServer& server)
{
    std::vector<WebSocketEvent> events;
    for (WebSocketEvent& event : server.Poll())
        if (event.type == WebSocketEventType::Disconnected)
            events.push_back(std::move(event));
    return events;
}

void TestQueueLimit()
{
    section("send queue limit");
    WebSocketConfig config;
    config.maxQueuedBytes = size_t{256} * 1024;
    WebSocketServer server(config);
    check(server.Listen("127.0.0.1", 0), "a server with a 256 KiB send queue listens");

    {
        TcpSocket raw = OpenUpgraded(server);
        check(raw.IsValid(), "a raw peer upgrades");
        std::vector<u8> pings;
        for (int i = 0; i < 64; ++i)
        {
            const std::vector<u8> ping = Frame(Opcode::Ping, Pattern(125));
            pings.insert(pings.end(), ping.begin(), ping.end());
        }
        // Pings as fast as the socket takes them and never a read: every pong
        // the kernel's buffers cannot hold has to wait in the server's queue.
        std::vector<WebSocketEvent> events;
        size_t at = 0;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (events.empty() && std::chrono::steady_clock::now() < deadline)
        {
            const IoResult result = raw.Send(std::span(pings).subspan(at));
            if (result.status == IoStatus::Ok)
                at = (at + result.bytes) % pings.size();
            events = PollDisconnects(server);
        }
        check(events.size() == 1 && events[0].closeCode == CloseCode::PolicyViolation && !events[0].reason.empty(),
              "a peer flooding pings without reading the pongs is failed with 1008");
        check(server.OpenConnectionCount() == 0, "and dropped");
    }

    {
        TcpSocket raw = OpenUpgraded(server);
        check(raw.IsValid() && server.OpenConnectionCount() == 1, "a raw peer that will never read upgrades");
        const std::vector<u8> chunk = Pattern(size_t{64} * 1024);
        // The kernel's buffers on both ends take some megabytes first; 128 MiB is far past them and the queue.
        size_t reached = 0;
        while (reached < 2048 && server.BroadcastBinary(chunk) == 1)
            ++reached;
        check(reached > 0 && reached < 2048, "broadcasts stop reaching it once its queue is over the limit");
        const std::vector<WebSocketEvent> events = PollDisconnects(server);
        check(events.size() == 1 && events[0].closeCode == CloseCode::PolicyViolation,
              "the next poll reports it failed with 1008");
        check(server.BroadcastBinary(chunk) == 0, "and later broadcasts skip it");
    }
}
} // namespace

int main()
{
    TestEncodings();
    TestHandshake();
    TestFrames();
    TestLoopback();
    TestRawPeers();
    TestQueueLimit();

    std::cout << (g_failures == 0 ? "\nALL CHECKS PASSED\n" : "\nFAILURES PRESENT\n");
    return g_failures == 0 ? 0 : 1;
}

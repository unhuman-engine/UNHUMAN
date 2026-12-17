/**
 * @file fuzz_websocket.cpp
 * @brief libFuzzer target: the WebSocket handshake and frame parsers.
 *
 * Every byte a peer sends reaches ParseUpgradeRequest, ParseUpgradeResponse
 * or MessageReader before anything else looks at it. The first input byte
 * picks the parser and, for frames, the reader's role and message limit; the
 * rest is fed as a stream, the way a connection's buffer is consumed.
 */
#include <cstddef>
#include <cstdint>
#include <span>
#include "UHE/Net/WebSocketProtocol.h"

using namespace UHE::Net;

namespace
{
/// @brief Reads frames until the reader needs more or fails, as a connection does after each receive.
void ReadFrames(Role role, size_t limit, std::span<const uint8_t> bytes)
{
    MessageReader reader(role, limit);
    while (true)
    {
        const ReadResult result = reader.Read(bytes);
        if (result.kind == ReadKind::NeedMore || result.kind == ReadKind::Error || result.kind == ReadKind::Close)
            return;
        if (result.consumed == 0 || result.consumed > bytes.size())
            __builtin_trap(); // a frame that consumes nothing would spin the connection forever
        bytes = bytes.subspan(result.consumed);
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0)
        return 0;
    const uint8_t selector = data[0];
    const std::span<const uint8_t> bytes(data + 1, size - 1);
    switch (selector & 3)
    {
        case 0:
        {
            const UpgradeRequest request = ParseUpgradeRequest(bytes);
            if (request.status == ParseStatus::Done && (request.size == 0 || request.size > bytes.size()))
                __builtin_trap();
            break;
        }
        case 1:
        {
            const UpgradeResponse response = ParseUpgradeResponse(bytes, "dGhlIHNhbXBsZSBub25jZQ==");
            if (response.status == ParseStatus::Done && (response.size == 0 || response.size > bytes.size()))
                __builtin_trap();
            break;
        }
        default:
            // A small limit as well as a large one, so the size checks are reached without megabyte inputs.
            ReadFrames((selector & 1) ? Role::Client : Role::Server, (selector & 4) ? 1 << 20 : 64, bytes);
            break;
    }
    return 0;
}

#pragma once
/**
 * @file WebSocket.h
 * @brief WebSocket server and client (RFC 6455, ws:// only) on non-blocking sockets.
 *
 * Neither owns a thread: the caller's loop calls Poll(), which accepts,
 * reads, answers pings and closes, writes what is queued, and returns what
 * happened since the last call. Send queues a whole message and writes as
 * much of it as the socket takes; the rest goes out on later polls. A
 * connection whose unwritten bytes pass WebSocketConfig::maxQueuedBytes (a
 * peer that stops reading) fails with 1008.
 *
 * Each connection reports one Connected once its handshake succeeded and
 * one Disconnected when it ends, however it ends. A client also reports a
 * Disconnected for a Connect that never got as far as Connected.
 */
#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "UHE/Core/Core.h"
#include "UHE/Net/Socket.h"
#include "UHE/Net/WebSocketProtocol.h"

namespace UHE::Net
{

/// @brief Names one connection for the life of its server or client; ids are never reused.
using ConnectionId = u32;

struct WebSocketConfig
{
    /// A message, whole or reassembled from fragments, larger than this fails the connection with 1009.
    size_t maxMessageSize = 16u << 20;
    /// Bytes waiting to be written to one connection; past this it fails with 1008 (CloseCode::PolicyViolation).
    /// Keep it above a whole frame of maxMessageSize, or sending one such message fails.
    size_t maxQueuedBytes = 64u << 20;
    /// From accept (or Connect) to a finished handshake.
    std::chrono::milliseconds handshakeTimeout{5000};
    /// From sending or receiving a close frame to the connection being gone.
    std::chrono::milliseconds closeTimeout{5000};
};

enum class WebSocketEventType : u8
{
    Connected,
    Message,
    Disconnected,
};

struct WebSocketEvent
{
    WebSocketEventType type = WebSocketEventType::Connected;
    ConnectionId connection = 0;
    bool binary = false;  ///< Message: binary rather than text
    std::vector<u8> data; ///< Message: the payload
    u16 closeCode = 0;    ///< Disconnected: the peer's close code, or CloseCode::Abnormal with no close handshake
    std::string reason;   ///< Disconnected: the peer's close reason, or what went wrong

    [[nodiscard]] std::string_view Text() const { return {reinterpret_cast<const char*>(data.data()), data.size()}; }
};

class WebSocketConnection;

class UHE_API WebSocketServer
{
public:
    explicit WebSocketServer(WebSocketConfig config = {});
    ~WebSocketServer();
    WebSocketServer(const WebSocketServer&) = delete;
    WebSocketServer& operator=(const WebSocketServer&) = delete;

    /**
     * @brief Starts accepting connections on \p host:\p port.
     * @param port 0 picks a free port; Port() reads it back
     */
    bool Listen(const std::string& host, u16 port, std::string* error = nullptr);
    [[nodiscard]] u16 Port() const { return m_Port; }

    /// @brief Does all pending work; the events stay valid (and their data movable) until the next Poll.
    std::span<WebSocketEvent> Poll();

    /// @brief Queues a message to an open connection; false when \p id is not open or the message failed it (1008).
    bool SendText(ConnectionId id, std::string_view text);
    bool SendBinary(ConnectionId id, std::span<const u8> bytes);
    /// @brief Queues one message to every open connection, encoded once; returns how many it went to.
    size_t BroadcastText(std::string_view text);
    size_t BroadcastBinary(std::span<const u8> bytes);

    /// @brief Starts the close handshake; Disconnected follows once the peer answered or the timeout passed.
    bool Close(ConnectionId id, u16 code = CloseCode::Normal, std::string_view reason = {});

    /// @brief Connections that reported Connected and have not reported Disconnected.
    [[nodiscard]] size_t OpenConnectionCount() const;

private:
    WebSocketConnection* FindOpen(ConnectionId id);
    bool Send(ConnectionId id, Opcode opcode, std::span<const u8> payload);
    size_t Broadcast(Opcode opcode, std::span<const u8> payload);

    WebSocketConfig m_Config;
    TcpSocket m_Listener;
    u16 m_Port = 0;
    ConnectionId m_NextId = 1;
    /// In accept order, so ids ascend and events come out in the same order on every run.
    std::vector<std::unique_ptr<WebSocketConnection>> m_Connections;
    std::vector<WebSocketEvent> m_Events;
    std::vector<u8> m_Frame;
};

class UHE_API WebSocketClient
{
public:
    explicit WebSocketClient(WebSocketConfig config = {});
    ~WebSocketClient();
    WebSocketClient(const WebSocketClient&) = delete;
    WebSocketClient& operator=(const WebSocketClient&) = delete;

    /**
     * @brief Starts connecting to ws://\p host:\p port\p path; Poll reports how it went.
     * @return false, with no events to follow, when the connection could not even start
     *         or one is already in progress
     */
    bool Connect(const std::string& host, u16 port, const std::string& path = "/", std::string* error = nullptr);

    /// @brief Does all pending work; the events stay valid (and their data movable) until the next Poll.
    std::span<WebSocketEvent> Poll();

    bool SendText(std::string_view text);
    bool SendBinary(std::span<const u8> bytes);

    /// @brief Starts the close handshake, or abandons a connection still being made.
    bool Close(u16 code = CloseCode::Normal, std::string_view reason = {});

    [[nodiscard]] bool IsOpen() const;

private:
    bool Send(Opcode opcode, std::span<const u8> payload);

    WebSocketConfig m_Config;
    ConnectionId m_NextId = 1;
    std::unique_ptr<WebSocketConnection> m_Connection;
    std::vector<WebSocketEvent> m_Events;
};

} // namespace UHE::Net

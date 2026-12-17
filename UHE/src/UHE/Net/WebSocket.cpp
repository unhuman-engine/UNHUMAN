#include "uhepch.h"
#include "UHE/Net/WebSocket.h"
#include <cstring>
#include <random>
#include "UHE/Net/Encoding.h"

namespace UHE::Net
{
namespace
{
using Clock = std::chrono::steady_clock;

constexpr size_t kReceiveChunk = size_t{64} * 1024;
/// What one connection reads per poll at most, so a fast sender cannot hold up the caller's loop.
constexpr size_t kReceiveBudget = 1 << 20;

/// @brief Masks and handshake keys must be unpredictable (RFC 6455 §10.3), so they come from the system's entropy.
u32 RandomWord()
{
    static thread_local std::random_device device;
    return device();
}

MaskKey RandomMask()
{
    const u32 word = RandomWord();
    return {static_cast<u8>(word), static_cast<u8>(word >> 8), static_cast<u8>(word >> 16),
            static_cast<u8>(word >> 24)};
}

std::string RandomHandshakeKey()
{
    std::array<u8, 16> nonce{};
    for (size_t i = 0; i < nonce.size(); i += 4)
    {
        const MaskKey word = RandomMask();
        std::copy(word.begin(), word.end(), nonce.begin() + static_cast<std::ptrdiff_t>(i));
    }
    return Base64Encode(nonce);
}

std::span<const u8> AsBytes(std::string_view text)
{
    return {reinterpret_cast<const u8*>(text.data()), text.size()};
}

void SetError(std::string* error, std::string text)
{
    if (error)
        *error = std::move(text);
}
} // namespace

/**
 * @brief One WebSocket connection, either end, from the TCP connect to the socket's close.
 *
 * Connecting (client) -> Handshake -> Open -> Closing (we sent a close frame)
 * -> Draining (the close handshake is over or the connection failed: flush,
 * half-close, wait for the peer's FIN) -> Done. A deadline bounds every state
 * but Open, so a peer that stops answering cannot keep a connection alive.
 */
class WebSocketConnection
{
public:
    /// @brief An accepted connection, waiting for the client's upgrade request.
    WebSocketConnection(ConnectionId id, TcpSocket socket, const WebSocketConfig& config, Clock::time_point now)
        : m_Socket(std::move(socket)), m_Reader(Role::Server, config.maxMessageSize),
          m_MaxQueuedBytes(config.maxQueuedBytes), m_Deadline(now + config.handshakeTimeout),
          m_CloseTimeout(config.closeTimeout), m_Id(id), m_Role(Role::Server), m_State(State::Handshake)
    {
    }

    /// @brief A connection Connect started; the request goes out once the socket is connected.
    WebSocketConnection(ConnectionId id, TcpSocket socket, const WebSocketConfig& config, Clock::time_point now,
                        std::string_view host, std::string_view path)
        : m_Socket(std::move(socket)), m_Reader(Role::Client, config.maxMessageSize), m_Key(RandomHandshakeKey()),
          m_MaxQueuedBytes(config.maxQueuedBytes), m_Deadline(now + config.handshakeTimeout),
          m_CloseTimeout(config.closeTimeout), m_Id(id), m_Role(Role::Client), m_State(State::Connecting)
    {
        const std::string request = BuildUpgradeRequest(host, path, m_Key);
        m_Out.assign(request.begin(), request.end());
    }

    [[nodiscard]] ConnectionId Id() const { return m_Id; }
    [[nodiscard]] bool IsOpen() const { return m_State == State::Open; }
    /// @brief Done and reported: its owner drops it.
    [[nodiscard]] bool IsGone() const { return m_Gone; }

    void Update(Clock::time_point now, std::vector<WebSocketEvent>& events)
    {
        if (m_State == State::Connecting)
            FinishConnecting();
        if (m_State != State::Connecting && m_State != State::Done)
        {
            Receive();
            ProcessInput(now, events);
            Flush();
            AdvanceClose();
        }
        if (m_State != State::Done && m_State != State::Open && now >= m_Deadline)
            TimeOut();
        if (m_State == State::Done && !m_Gone)
        {
            m_Gone = true;
            // A server's application never heard of a connection whose handshake failed.
            if (m_Connected || m_Role == Role::Client)
            {
                WebSocketEvent& event = events.emplace_back();
                event.type = WebSocketEventType::Disconnected;
                event.connection = m_Id;
                event.closeCode = m_CloseCode;
                event.reason = std::move(m_CloseReason);
            }
        }
    }

    /// @return false when the connection is not open, or the message failed it by going over the queue limit
    bool QueueMessage(Opcode opcode, std::span<const u8> payload)
    {
        if (m_State != State::Open)
            return false;
        AppendFrame(m_Out, opcode, payload, true, OutgoingMask());
        Flush();
        return WithinQueueLimit();
    }

    /// @brief Queues frames already encoded for a server to send, so a broadcast encodes once.
    bool QueueEncoded(std::span<const u8> frames)
    {
        m_Out.insert(m_Out.end(), frames.begin(), frames.end());
        Flush();
        return WithinQueueLimit();
    }

    bool Close(u16 code, std::string_view reason, Clock::time_point now)
    {
        if (!IsValidCloseCode(code))
            return false;
        if (m_State == State::Connecting || m_State == State::Handshake)
        {
            Finish(CloseCode::Abnormal, "closed before the handshake finished");
            return true;
        }
        if (m_State != State::Open)
            return false;
        SendClose(code, reason);
        m_State = State::Closing;
        m_Deadline = now + m_CloseTimeout;
        Flush();
        return true;
    }

private:
    enum class State : u8
    {
        Connecting,
        Handshake,
        Open,
        Closing,
        Draining,
        Done,
    };

    [[nodiscard]] std::optional<MaskKey> OutgoingMask() const
    {
        return m_Role == Role::Client ? std::optional(RandomMask()) : std::nullopt;
    }

    [[nodiscard]] std::span<const u8> Input() const { return std::span(m_In).subspan(m_InBegin, m_InEnd - m_InBegin); }

    void FinishConnecting()
    {
        std::string error;
        switch (m_Socket.PollConnect(&error))
        {
            case ConnectState::Pending:
                break;
            case ConnectState::Connected:
                m_State = State::Handshake;
                break;
            case ConnectState::Failed:
                Finish(CloseCode::Abnormal, "connect failed: " + error);
                break;
        }
    }

    void Receive()
    {
        size_t budget = kReceiveBudget;
        while (budget > 0 && !m_PeerFinished)
        {
            if (m_In.size() - m_InEnd < kReceiveChunk)
                m_In.resize(m_InEnd + kReceiveChunk);
            const IoResult result = m_Socket.Receive(std::span(m_In).subspan(m_InEnd, kReceiveChunk));
            switch (result.status)
            {
                case IoStatus::Ok:
                    m_InEnd += result.bytes;
                    budget -= std::min(budget, result.bytes);
                    break;
                case IoStatus::WouldBlock:
                    return;
                case IoStatus::Closed:
                case IoStatus::Failed:
                    m_PeerFinished = true;
                    return;
            }
        }
    }

    void ProcessInput(Clock::time_point now, std::vector<WebSocketEvent>& events)
    {
        if (m_State == State::Handshake)
        {
            if (m_Role == Role::Server)
                ReadRequest(now, events);
            else
                ReadResponse(events);
        }
        if (m_State == State::Open || m_State == State::Closing)
            ReadFrames(now, events);
        if (m_State == State::Draining)
            m_InBegin = m_InEnd;

        // Only what is left of an incomplete frame moves, and at most once per poll that consumed something.
        if (m_InBegin == m_InEnd)
            m_InBegin = m_InEnd = 0;
        else if (m_InBegin > 0)
        {
            std::memmove(m_In.data(), m_In.data() + m_InBegin, m_InEnd - m_InBegin);
            m_InEnd -= m_InBegin;
            m_InBegin = 0;
        }
    }

    void ReadRequest(Clock::time_point now, std::vector<WebSocketEvent>& events)
    {
        const UpgradeRequest request = ParseUpgradeRequest(Input());
        if (request.status == ParseStatus::NeedMore)
            return;
        if (request.status == ParseStatus::Invalid)
        {
            const std::string refusal = BuildRefusal(request.httpStatus);
            m_Out.insert(m_Out.end(), refusal.begin(), refusal.end());
            StartDraining(now, CloseCode::Abnormal, "handshake refused: " + request.error);
            return;
        }
        m_InBegin += request.size;
        const std::string response = BuildUpgradeResponse(request.key);
        m_Out.insert(m_Out.end(), response.begin(), response.end());
        Open(events);
    }

    void ReadResponse(std::vector<WebSocketEvent>& events)
    {
        const UpgradeResponse response = ParseUpgradeResponse(Input(), m_Key);
        if (response.status == ParseStatus::NeedMore)
            return;
        if (response.status == ParseStatus::Invalid)
        {
            Finish(CloseCode::Abnormal, "handshake failed: " + response.error);
            return;
        }
        m_InBegin += response.size;
        Open(events);
    }

    void Open(std::vector<WebSocketEvent>& events)
    {
        m_State = State::Open;
        m_Deadline = Clock::time_point::max();
        m_Connected = true;
        WebSocketEvent& event = events.emplace_back();
        event.type = WebSocketEventType::Connected;
        event.connection = m_Id;
    }

    void ReadFrames(Clock::time_point now, std::vector<WebSocketEvent>& events)
    {
        while (true)
        {
            ReadResult result = m_Reader.Read(Input());
            m_InBegin += result.consumed;
            switch (result.kind)
            {
                case ReadKind::NeedMore:
                    return;
                case ReadKind::Fragment:
                case ReadKind::Pong:
                    break;
                case ReadKind::Message:
                    // After our close frame the application has said it is done with the connection.
                    if (m_State == State::Open)
                    {
                        WebSocketEvent& event = events.emplace_back();
                        event.type = WebSocketEventType::Message;
                        event.connection = m_Id;
                        event.binary = result.binary;
                        event.data = std::move(result.payload);
                    }
                    break;
                case ReadKind::Ping:
                    if (m_State == State::Open)
                    {
                        AppendFrame(m_Out, Opcode::Pong, result.payload, true, OutgoingMask());
                        if (!WithinQueueLimit())
                            return;
                    }
                    break;
                case ReadKind::Close:
                    if (m_State == State::Open)
                        SendClose(result.code, {});
                    StartDraining(now, result.code, std::move(result.reason));
                    return;
                case ReadKind::Error:
                    if (m_State == State::Open)
                        SendClose(result.code, result.reason);
                    StartDraining(now, result.code, std::move(result.reason));
                    return;
            }
        }
    }

    /// @brief Echoes NoStatus as a close frame with no code, as the peer sent it.
    void SendClose(u16 code, std::string_view reason)
    {
        if (code == CloseCode::NoStatus)
            AppendFrame(m_Out, Opcode::Close, {}, true, OutgoingMask());
        else
            AppendCloseFrame(m_Out, code, reason, OutgoingMask());
    }

    void StartDraining(Clock::time_point now, u16 code, std::string reason)
    {
        m_State = State::Draining;
        m_Deadline = now + m_CloseTimeout;
        m_CloseCode = code;
        m_CloseReason = std::move(reason);
    }

    void Flush()
    {
        if (m_State == State::Connecting || m_State == State::Done)
            return;
        while (m_OutBegin < m_Out.size())
        {
            const IoResult result = m_Socket.Send(std::span(m_Out).subspan(m_OutBegin));
            if (result.status == IoStatus::WouldBlock)
                break;
            if (result.status != IoStatus::Ok || result.bytes == 0)
            {
                m_SendFailed = true;
                break;
            }
            m_OutBegin += result.bytes;
        }
        if (m_OutBegin == m_Out.size())
        {
            m_Out.clear();
            m_OutBegin = 0;
        }
        else if (m_OutBegin * 2 >= m_Out.size())
        {
            m_Out.erase(m_Out.begin(), m_Out.begin() + static_cast<std::ptrdiff_t>(m_OutBegin));
            m_OutBegin = 0;
        }
    }

    void AdvanceClose()
    {
        const bool flushed = m_Out.empty();
        if (m_State == State::Draining)
        {
            if (flushed && !m_ShutdownSent)
            {
                m_Socket.ShutdownSend();
                m_ShutdownSent = true;
            }
            if ((flushed && m_PeerFinished) || m_SendFailed)
                Finish(m_CloseCode, std::move(m_CloseReason));
            return;
        }
        if (m_State == State::Done)
            return;
        if (m_SendFailed || m_PeerFinished)
            Finish(CloseCode::Abnormal, m_State == State::Handshake ? "connection lost during the handshake"
                                                                    : "connection lost without a close frame");
    }

    void TimeOut()
    {
        switch (m_State)
        {
            case State::Connecting:
            case State::Handshake:
                Finish(CloseCode::Abnormal, "handshake timed out");
                break;
            case State::Closing:
                Finish(CloseCode::Abnormal, "close handshake timed out");
                break;
            case State::Draining:
                Finish(m_CloseCode, std::move(m_CloseReason));
                break;
            case State::Open:
            case State::Done:
                break;
        }
    }

    void Finish(u16 code, std::string reason)
    {
        m_Socket.Close();
        m_State = State::Done;
        m_CloseCode = code;
        m_CloseReason = std::move(reason);
    }

    /**
     * @brief Fails the connection with 1008 once more than the limit waits to be written.
     *
     * Failing rather than pausing reads: pausing stops a ping flood but not
     * an application broadcasting to a reader that cannot keep up, and it
     * would leave the flooding peer holding the connection open forever. No
     * close frame is sent, since it would queue behind what the peer is not reading.
     */
    bool WithinQueueLimit()
    {
        if (m_Out.size() - m_OutBegin <= m_MaxQueuedBytes)
            return true;
        Finish(CloseCode::PolicyViolation, "send queue over " + std::to_string(m_MaxQueuedBytes) + " bytes");
        return false;
    }

    TcpSocket m_Socket;
    MessageReader m_Reader;
    std::string m_Key; ///< Client: the Sec-WebSocket-Key we sent
    std::vector<u8> m_In;
    size_t m_InBegin = 0;
    size_t m_InEnd = 0;
    std::vector<u8> m_Out;
    size_t m_OutBegin = 0;
    size_t m_MaxQueuedBytes;
    std::string m_CloseReason;
    Clock::time_point m_Deadline;
    std::chrono::milliseconds m_CloseTimeout;
    ConnectionId m_Id;
    Role m_Role;
    State m_State;
    u16 m_CloseCode = CloseCode::Abnormal;
    bool m_Connected = false;
    bool m_PeerFinished = false;
    bool m_SendFailed = false;
    bool m_ShutdownSent = false;
    bool m_Gone = false;
};

WebSocketServer::WebSocketServer(WebSocketConfig config) : m_Config(config) {}

WebSocketServer::~WebSocketServer() = default;

bool WebSocketServer::Listen(const std::string& host, u16 port, std::string* error)
{
    if (m_Listener.IsValid())
    {
        SetError(error, "already listening on port " + std::to_string(m_Port));
        return false;
    }
    m_Listener = TcpSocket::Listen(host, port, error);
    if (!m_Listener.IsValid())
        return false;
    m_Port = m_Listener.LocalPort();
    return true;
}

std::span<WebSocketEvent> WebSocketServer::Poll()
{
    m_Events.clear();
    const Clock::time_point now = Clock::now();
    if (m_Listener.IsValid())
        for (TcpSocket socket = m_Listener.Accept(); socket.IsValid(); socket = m_Listener.Accept())
            m_Connections.push_back(
                std::make_unique<WebSocketConnection>(m_NextId++, std::move(socket), m_Config, now));
    for (const auto& connection : m_Connections)
        connection->Update(now, m_Events);
    std::erase_if(m_Connections, [](const auto& connection) { return connection->IsGone(); });
    return m_Events;
}

WebSocketConnection* WebSocketServer::FindOpen(ConnectionId id)
{
    const auto it = std::lower_bound(m_Connections.begin(), m_Connections.end(), id,
                                     [](const auto& connection, ConnectionId key) { return connection->Id() < key; });
    if (it == m_Connections.end() || (*it)->Id() != id || !(*it)->IsOpen())
        return nullptr;
    return it->get();
}

bool WebSocketServer::Send(ConnectionId id, Opcode opcode, std::span<const u8> payload)
{
    WebSocketConnection* connection = FindOpen(id);
    return connection && connection->QueueMessage(opcode, payload);
}

bool WebSocketServer::SendText(ConnectionId id, std::string_view text)
{
    return Send(id, Opcode::Text, AsBytes(text));
}

bool WebSocketServer::SendBinary(ConnectionId id, std::span<const u8> bytes)
{
    return Send(id, Opcode::Binary, bytes);
}

size_t WebSocketServer::Broadcast(Opcode opcode, std::span<const u8> payload)
{
    m_Frame.clear();
    AppendFrame(m_Frame, opcode, payload);
    size_t count = 0;
    for (const auto& connection : m_Connections)
    {
        if (!connection->IsOpen())
            continue;
        if (connection->QueueEncoded(m_Frame))
            ++count;
    }
    return count;
}

size_t WebSocketServer::BroadcastText(std::string_view text)
{
    return Broadcast(Opcode::Text, AsBytes(text));
}

size_t WebSocketServer::BroadcastBinary(std::span<const u8> bytes)
{
    return Broadcast(Opcode::Binary, bytes);
}

bool WebSocketServer::Close(ConnectionId id, u16 code, std::string_view reason)
{
    WebSocketConnection* connection = FindOpen(id);
    return connection && connection->Close(code, reason, Clock::now());
}

size_t WebSocketServer::OpenConnectionCount() const
{
    return static_cast<size_t>(std::count_if(m_Connections.begin(), m_Connections.end(),
                                             [](const auto& connection) { return connection->IsOpen(); }));
}

WebSocketClient::WebSocketClient(WebSocketConfig config) : m_Config(config) {}

WebSocketClient::~WebSocketClient() = default;

bool WebSocketClient::Connect(const std::string& host, u16 port, const std::string& path, std::string* error)
{
    if (m_Connection)
    {
        SetError(error, "a connection is already open or in progress");
        return false;
    }
    // The path goes into the request line verbatim, so nothing in it may end the line or the header.
    if (path.empty() || path.front() != '/' ||
        !std::all_of(path.begin(), path.end(), [](char c) { return c > ' ' && c < 0x7F; }))
    {
        SetError(error, "the path must start with '/' and be printable ASCII without spaces");
        return false;
    }
    TcpSocket socket = TcpSocket::Connect(host, port, error);
    if (!socket.IsValid())
        return false;
    m_Connection = std::make_unique<WebSocketConnection>(m_NextId++, std::move(socket), m_Config, Clock::now(),
                                                         host + ":" + std::to_string(port), path);
    return true;
}

std::span<WebSocketEvent> WebSocketClient::Poll()
{
    m_Events.clear();
    if (m_Connection)
    {
        m_Connection->Update(Clock::now(), m_Events);
        if (m_Connection->IsGone())
            m_Connection.reset();
    }
    return m_Events;
}

bool WebSocketClient::Send(Opcode opcode, std::span<const u8> payload)
{
    return m_Connection && m_Connection->QueueMessage(opcode, payload);
}

bool WebSocketClient::SendText(std::string_view text)
{
    return Send(Opcode::Text, AsBytes(text));
}

bool WebSocketClient::SendBinary(std::span<const u8> bytes)
{
    return Send(Opcode::Binary, bytes);
}

bool WebSocketClient::Close(u16 code, std::string_view reason)
{
    return m_Connection && m_Connection->Close(code, reason, Clock::now());
}

bool WebSocketClient::IsOpen() const
{
    return m_Connection && m_Connection->IsOpen();
}

} // namespace UHE::Net

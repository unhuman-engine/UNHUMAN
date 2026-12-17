#pragma once
/**
 * @file Socket.h
 * @brief A thin non-blocking IPv4 TCP socket over POSIX sockets and Winsock.
 *
 * Every call returns at once: an operation the socket cannot do yet answers
 * WouldBlock and is retried on a later poll, so one thread can drive any
 * number of sockets without blocking the frame. Only name resolution in
 * Listen and Connect waits, and only for a name that is not an address.
 */
#include <cstdint>
#include <span>
#include <string>
#include "UHE/Core/Core.h"

namespace UHE::Net
{

enum class IoStatus : u8
{
    Ok,
    WouldBlock,
    Closed, ///< Receive: the peer finished sending
    Failed, ///< the connection is broken (reset, aborted)
};

struct IoResult
{
    IoStatus status = IoStatus::Ok;
    size_t bytes = 0;
};

enum class ConnectState : u8
{
    Pending,
    Connected,
    Failed,
};

class UHE_API TcpSocket
{
public:
    TcpSocket() = default;
    ~TcpSocket();
    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(TcpSocket&& other) noexcept;
    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    /**
     * @brief Binds \p host:\p port and listens.
     * @param host an IPv4 address or a name; "0.0.0.0" for every interface
     * @param port 0 lets the system pick a free one, which LocalPort() reads back
     * @return an invalid socket, with \p error saying why, when it cannot
     */
    [[nodiscard]] static TcpSocket Listen(const std::string& host, u16 port, std::string* error = nullptr);

    /// @brief Starts connecting to \p host:\p port; PollConnect says when it finished.
    [[nodiscard]] static TcpSocket Connect(const std::string& host, u16 port, std::string* error = nullptr);

    /// @brief A pending connection on a listening socket, or an invalid socket when there is none.
    [[nodiscard]] TcpSocket Accept();

    /// @brief Whether a connection Connect started has been made yet.
    [[nodiscard]] ConnectState PollConnect(std::string* error = nullptr);

    /// @brief Sends what the system accepts now, which may be less than \p bytes.
    [[nodiscard]] IoResult Send(std::span<const u8> bytes);
    /// @brief Receives what has arrived, at most \p into's size.
    [[nodiscard]] IoResult Receive(std::span<u8> into);

    /// @brief Tells the peer nothing more will be sent (a FIN); receiving goes on.
    void ShutdownSend();
    void Close();

    [[nodiscard]] u16 LocalPort() const;
    [[nodiscard]] bool IsValid() const { return m_Handle != kInvalid; }

private:
    static constexpr std::intptr_t kInvalid = -1;

    explicit TcpSocket(std::intptr_t handle) : m_Handle(handle) {}

    /// A file descriptor, or a Winsock SOCKET (INVALID_SOCKET is all ones, -1 here).
    std::intptr_t m_Handle = kInvalid;
};

} // namespace UHE::Net

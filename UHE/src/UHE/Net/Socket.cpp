// No "uhepch.h": UHE/CMakeLists.txt builds this file without the precompiled
// header, whose <Windows.h> pulls in the old winsock.h that <winsock2.h>
// conflicts with when it comes second.
#ifdef UHE_PLATFORM_WINDOWS
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <arpa/inet.h>
    #include <cerrno>
    #include <netdb.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <poll.h>
    #include <sys/socket.h>
    #include <unistd.h>
#endif
#include <algorithm>
#include <climits>
#include <cstring>
#include <system_error>
#include <utility>
#include "UHE/Net/Socket.h"

namespace UHE::Net
{
namespace
{
#ifdef UHE_PLATFORM_WINDOWS
using NativeSocket = SOCKET;
using AddressLength = int;
constexpr NativeSocket kNoSocket = INVALID_SOCKET;
constexpr int kShutdownSend = SD_SEND;

int LastError()
{
    return WSAGetLastError();
}

bool IsWouldBlock(int code)
{
    return code == WSAEWOULDBLOCK;
}

bool IsConnectInProgress(int code)
{
    return code == WSAEWOULDBLOCK;
}

void CloseNative(NativeSocket socket)
{
    closesocket(socket);
}

/// @brief Winsock is started once, on first use, and cleaned up at exit.
void EnsureStarted()
{
    struct Winsock
    {
        Winsock()
        {
            WSADATA data{};
            WSAStartup(MAKEWORD(2, 2), &data);
        }
        ~Winsock() { WSACleanup(); }
    };
    static const Winsock winsock;
}

NativeSocket OpenSocket()
{
    const NativeSocket socket =
        WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    u_long nonBlocking = 1;
    if (socket != INVALID_SOCKET && ioctlsocket(socket, FIONBIO, &nonBlocking) != 0)
    {
        closesocket(socket);
        return INVALID_SOCKET;
    }
    return socket;
}
#else
using NativeSocket = int;
using AddressLength = socklen_t;
constexpr NativeSocket kNoSocket = -1;
constexpr int kShutdownSend = SHUT_WR;

int LastError()
{
    return errno;
}

bool IsWouldBlock(int code)
{
    return code == EAGAIN || code == EWOULDBLOCK;
}

bool IsConnectInProgress(int code)
{
    return code == EINPROGRESS || code == EINTR;
}

void CloseNative(NativeSocket socket)
{
    ::close(socket);
}

void EnsureStarted() {}

NativeSocket OpenSocket()
{
    return ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
}
#endif

NativeSocket Native(std::intptr_t handle)
{
    return static_cast<NativeSocket>(handle);
}

std::string Describe(int code)
{
    return std::system_category().message(code);
}

void SetError(std::string* error, std::string text)
{
    if (error)
        *error = std::move(text);
}

void SetOption(NativeSocket socket, int level, int option)
{
    const int on = 1;
    setsockopt(socket, level, option, reinterpret_cast<const char*>(&on), sizeof(on));
}

/// @brief Messages are written whole and should leave at once, not wait for Nagle to fill a segment.
void DisableNagle(NativeSocket socket)
{
    SetOption(socket, IPPROTO_TCP, TCP_NODELAY);
}

bool Resolve(const std::string& host, u16 port, sockaddr_in& address, std::string* error)
{
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0 || !found)
    {
        SetError(error, "cannot resolve '" + host + "' to an IPv4 address");
        return false;
    }
    std::memcpy(&address, found->ai_addr, sizeof(address));
    freeaddrinfo(found);
    address.sin_port = htons(port);
    return true;
}

std::string Endpoint(const std::string& host, u16 port)
{
    return host + ":" + std::to_string(port);
}
} // namespace

TcpSocket::~TcpSocket()
{
    Close();
}

TcpSocket::TcpSocket(TcpSocket&& other) noexcept : m_Handle(std::exchange(other.m_Handle, kInvalid)) {}

TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept
{
    if (this != &other)
    {
        Close();
        m_Handle = std::exchange(other.m_Handle, kInvalid);
    }
    return *this;
}

TcpSocket TcpSocket::Listen(const std::string& host, u16 port, std::string* error)
{
    EnsureStarted();
    sockaddr_in address{};
    if (!Resolve(host, port, address, error))
        return {};
    const NativeSocket native = OpenSocket();
    if (native == kNoSocket)
    {
        SetError(error, "cannot create a socket: " + Describe(LastError()));
        return {};
    }
    TcpSocket socket(static_cast<std::intptr_t>(native));
#ifdef UHE_PLATFORM_WINDOWS
    // SO_REUSEADDR on Windows lets a second process bind the same port and steal connections.
    SetOption(native, SOL_SOCKET, SO_EXCLUSIVEADDRUSE);
#else
    // A restarted server binds again while its old connections sit in TIME_WAIT.
    SetOption(native, SOL_SOCKET, SO_REUSEADDR);
#endif
    if (bind(native, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
    {
        SetError(error, "cannot bind " + Endpoint(host, port) + ": " + Describe(LastError()));
        return {};
    }
    if (listen(native, SOMAXCONN) != 0)
    {
        SetError(error, "cannot listen on " + Endpoint(host, port) + ": " + Describe(LastError()));
        return {};
    }
    return socket;
}

TcpSocket TcpSocket::Connect(const std::string& host, u16 port, std::string* error)
{
    EnsureStarted();
    sockaddr_in address{};
    if (!Resolve(host, port, address, error))
        return {};
    const NativeSocket native = OpenSocket();
    if (native == kNoSocket)
    {
        SetError(error, "cannot create a socket: " + Describe(LastError()));
        return {};
    }
    TcpSocket socket(static_cast<std::intptr_t>(native));
    DisableNagle(native);
    if (connect(native, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
    {
        const int code = LastError();
        if (!IsConnectInProgress(code))
        {
            SetError(error, "cannot connect to " + Endpoint(host, port) + ": " + Describe(code));
            return {};
        }
    }
    return socket;
}

TcpSocket TcpSocket::Accept()
{
#ifdef UHE_PLATFORM_WINDOWS
    const NativeSocket native = accept(Native(m_Handle), nullptr, nullptr);
    if (native == INVALID_SOCKET)
        return {};
    u_long nonBlocking = 1;
    ioctlsocket(native, FIONBIO, &nonBlocking);
#else
    const NativeSocket native = accept4(Native(m_Handle), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (native < 0)
        return {};
#endif
    DisableNagle(native);
    return TcpSocket(static_cast<std::intptr_t>(native));
}

ConnectState TcpSocket::PollConnect(std::string* error)
{
    const NativeSocket native = Native(m_Handle);
#ifdef UHE_PLATFORM_WINDOWS
    // select, not WSAPoll: WSAPoll did not report a refused connection before Windows 10 2004.
    fd_set writable;
    fd_set failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(native, &writable);
    FD_SET(native, &failed);
    timeval now{};
    const int ready = select(0, nullptr, &writable, &failed, &now);
    if (ready == SOCKET_ERROR)
    {
        SetError(error, Describe(LastError()));
        return ConnectState::Failed;
    }
#else
    pollfd entry{native, POLLOUT, 0};
    const int ready = poll(&entry, 1, 0);
    if (ready < 0 && errno != EINTR)
    {
        SetError(error, Describe(LastError()));
        return ConnectState::Failed;
    }
#endif
    if (ready <= 0)
        return ConnectState::Pending;
    int status = 0;
    AddressLength size = sizeof(status);
    getsockopt(native, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&status), &size);
    if (status != 0)
    {
        SetError(error, Describe(status));
        return ConnectState::Failed;
    }
    return ConnectState::Connected;
}

IoResult TcpSocket::Send(std::span<const u8> bytes)
{
#ifdef UHE_PLATFORM_WINDOWS
    const int sent = send(Native(m_Handle), reinterpret_cast<const char*>(bytes.data()),
                          static_cast<int>(std::min<size_t>(bytes.size(), INT_MAX)), 0);
#else
    ssize_t sent = 0;
    do
        sent = send(Native(m_Handle), bytes.data(), bytes.size(), MSG_NOSIGNAL);
    while (sent < 0 && errno == EINTR);
#endif
    if (sent >= 0)
        return {IoStatus::Ok, static_cast<size_t>(sent)};
    return {IsWouldBlock(LastError()) ? IoStatus::WouldBlock : IoStatus::Failed, 0};
}

IoResult TcpSocket::Receive(std::span<u8> into)
{
#ifdef UHE_PLATFORM_WINDOWS
    const int received = recv(Native(m_Handle), reinterpret_cast<char*>(into.data()),
                              static_cast<int>(std::min<size_t>(into.size(), INT_MAX)), 0);
#else
    ssize_t received = 0;
    do
        received = recv(Native(m_Handle), into.data(), into.size(), 0);
    while (received < 0 && errno == EINTR);
#endif
    if (received > 0)
        return {IoStatus::Ok, static_cast<size_t>(received)};
    if (received == 0)
        return {IoStatus::Closed, 0};
    return {IsWouldBlock(LastError()) ? IoStatus::WouldBlock : IoStatus::Failed, 0};
}

void TcpSocket::ShutdownSend()
{
    shutdown(Native(m_Handle), kShutdownSend);
}

void TcpSocket::Close()
{
    if (IsValid())
        CloseNative(Native(std::exchange(m_Handle, kInvalid)));
}

u16 TcpSocket::LocalPort() const
{
    sockaddr_in address{};
    AddressLength size = sizeof(address);
    if (getsockname(Native(m_Handle), reinterpret_cast<sockaddr*>(&address), &size) != 0)
        return 0;
    return ntohs(address.sin_port);
}

} // namespace UHE::Net

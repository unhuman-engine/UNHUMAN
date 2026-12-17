<!-- UHE docs — index: ../README.md · roadmap: ../ROADMAP.md -->

> **Status:** `IN PROGRESS` — the WebSocket transport (part 1) is `DONE` and covered by `tests/net`;
> state replication, a Lua `Net` API and browser clients are `TODO`. TLS (`wss://`) is `DEFERRED`.
> **Related:** [robotics-and-clients.md](robotics-and-clients.md) (transport open question)
> · **Code:** `UHE/src/UHE/Net/`

# Networking

## Why WebSocket

One transport serves every client the engine wants: a browser (no plugin, no
native code), a Python trainer (`socket` + `hashlib` + `base64` from the
standard library are enough), and another engine process. It is TCP, so the
engine gets ordered, reliable messages with no protocol of its own, and the
framing is small enough to implement and fuzz here instead of taking a
dependency.

## Layers

| Layer | File | What it does |
|---|---|---|
| Encodings | `Encoding.{h,cpp}` | SHA-1 and base64 for the handshake, UTF-8 validation for text frames. Pure functions. |
| Protocol | `WebSocketProtocol.{h,cpp}` | RFC 6455 over byte spans: the upgrade request and response (parse and build), `AppendFrame`, and `MessageReader`, which reads one frame at a time and reassembles fragmented messages. No sockets. |
| Socket | `Socket.{h,cpp}` | `TcpSocket`: non-blocking IPv4 TCP over POSIX sockets or Winsock. |
| Endpoints | `WebSocket.{h,cpp}` | `WebSocketServer` and `WebSocketClient`: per-connection buffers and the close handshake on top of the two layers below. |

The protocol layer is what `tests/net` and `tests/fuzz/fuzz_websocket` drive
directly; the endpoints are tested over loopback.

## Using it

Nothing runs on its own thread. The caller's loop (the main loop, a headless
server's tick) calls `Poll()`, which accepts, reads, answers pings and closes,
writes what is queued and returns the events since the last call:

```cpp
UHE::Net::WebSocketServer server;
server.Listen("0.0.0.0", 9000);            // port 0: the system picks, Port() tells
for (const auto& event : server.Poll())
{
    switch (event.type)
    {
        case WebSocketEventType::Connected:    /* event.connection */ break;
        case WebSocketEventType::Message:      server.SendText(event.connection, event.Text()); break;
        case WebSocketEventType::Disconnected: /* event.closeCode, event.reason */ break;
    }
}
server.BroadcastBinary(snapshot);          // encoded once, queued on every open connection
```

`WebSocketClient` is the same shape: `Connect(host, port, path)`, `Poll()`,
`SendText`/`SendBinary`, `Close(code, reason)`. A `Send` queues a whole
message and writes what the socket takes now; the rest goes out on later
polls, so a 1 MiB message never blocks the frame.

Every connection reports exactly one `Connected` after its handshake and one
`Disconnected` when it ends, however it ends: a close handshake (the peer's
code and reason), a protocol error (the code we failed it with), a timeout or
a dropped TCP connection (`1006`). A client whose connect or handshake fails
reports a `Disconnected` with no `Connected`; a server never reports a
connection whose handshake it refused.

## Untrusted input

- The upgrade request must be `GET` over HTTP/1.1 with `Host`,
  `Upgrade: websocket`, `Connection` listing `Upgrade`,
  `Sec-WebSocket-Version: 13` and one `Sec-WebSocket-Key` that is base64 of
  16 bytes. Anything else gets a 400, 405 or 426 and the socket is closed.
  A header block over 8 KiB is refused.
- A frame is checked from its header before its payload is buffered: reserved
  bits and opcodes, masking (a server refuses unmasked frames, a client masked
  ones), fragmented or oversized control frames, non-minimal lengths, and the
  message size limit (`WebSocketConfig::maxMessageSize`, 16 MiB by default),
  which counts the fragments received so far. A frame that announces a huge
  payload is refused before anything is allocated for it.
- Text messages and close reasons must be UTF-8 (`1007` otherwise).
- A violation fails the connection with its close code (`1002`, `1007`,
  `1009`), then the socket is half-closed and dropped. Handshakes and close
  handshakes have deadlines (`handshakeTimeout`, `closeTimeout`), so a peer
  that stops answering does not hold a connection open.
- What waits to be written to a connection is bounded too
  (`WebSocketConfig::maxQueuedBytes`, 64 MiB by default). A peer that sends
  pings and never reads the pongs, or a client too slow for what the
  application sends or broadcasts, fails with `1008` once its queue passes the
  limit; its socket is closed at once, without a close frame that would wait
  behind the backlog. Keep the limit above one frame of `maxMessageSize`.
- One poll reads at most 1 MiB per connection, so a fast sender cannot hold up
  the loop.

## Not done

- **Replication.** No message format is defined yet; the transport carries
  opaque text and binary messages.
- **Lua `Net` API.** Scripts cannot reach it. A binding is a sandbox
  decision (see `scripting.md`): it will expose connection ids and messages,
  never sockets.
- **Browser clients.** The server answers a browser's handshake; nothing
  serves the page.
- **TLS.** `wss://` needs a TLS library; deferred until a client needs it
  off a trusted network. Until then, listen on `127.0.0.1` or a private network.
- **IPv6, extensions (permessage-deflate) and subprotocols** are not offered;
  a server that imposes one fails our client's handshake.

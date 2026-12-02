# TCP Gateway Skeleton (Week 10, Day 2)

A C++17 TCP proxy that accepts client connections and forwards the byte stream,
unchanged, in both directions to an ISO 8583 authorizer. It is the networking
skeleton of a payment gateway: it does not frame or parse ISO 8583 messages.

## Repository layout

```
.
├── Makefile               build configuration
├── README.md
├── logger.hpp             thread-safe logger 
├── public/
│   └── test_gateway.py    public black-box tests 
└── src/
    └── main.cpp           the gateway
```

## Build

From a clean clone:

```sh
git clone https://github.com/Sebastian-Pulido04/iso8583_switch.git
cd <repository-folder>
make
```

The executable is created at **`./gateway`**, in the repository root.

The compiler flags are
`-std=c++17 -Wall -Wextra -pedantic -O2 -pthread`.

## Usage

```sh
./gateway <listen_ip:port> <authorizer_ip:port>
```

Example: listen on all interfaces, port 8500, and forward to an authorizer on
the local machine, port 8600:

```sh
./gateway 0.0.0.0:8500 127.0.0.1:8600
```

- Argument 1 is the IPv4 address and port the gateway listens on.
- Argument 2 is the IPv4 address and port of the authorizer.
- Both must be `x.x.x.x:port`, with a numeric IPv4 address and a port from 1 to 65535.

Invalid arguments are rejected with an explanation and exit code 2:

```
$ ./gateway 0.0.0.0:99999 127.0.0.1:8600
Error in listen endpoint '0.0.0.0:99999': invalid port '99999' (must be 1-65535)
Usage: ./gateway <listen_ip:port> <authorizer_ip:port>
Example: ./gateway 0.0.0.0:8500 127.0.0.1:8600
```

If the listening address cannot be bound (for example, the port is already in
use), the gateway logs the reason and exits with code 1. Otherwise it runs
until it is stopped (Ctrl+C or `SIGTERM`).

Logs go to standard output, one line per event, with a timestamp, severity and
thread id:

```
[2026-12-02 00:28:48] [INFO] [thread 139838379247424] Client connected from 127.0.0.1:46280 (fd 4)
[2026-12-02 00:28:48] [INFO] [thread 139838372181696] Session started for 127.0.0.1:46280
```
## Testing 
Run the following command from the cloned repository root: 
```
python3 public/test_gateway.py --gateway-cmd './gateway {listen} {authorizer}'
```

## Architecture

The design follows the suggested architecture: one thread per client
connection, and one dedicated authorizer connection per client.


### Connection ownership

- The **main thread** owns the listening socket for the whole life of the
  process. It only runs the `accept()` loop.
- Each **accepted socket** is moved into a new worker thread, which becomes its
  only owner.
- Each **worker** opens its own outgoing connection to the authorizer, so it
  owns exactly two sockets: its client and its authorizer. Nothing is shared
  between workers.
- Every file descriptor is wrapped in a small move-only RAII class (`Socket`)
  that closes it in its destructor. Each descriptor has exactly one owner and
  is closed exactly once, on every exit path: normal end, I/O error, failed
  `connect()` or exception.

### Concurrency

- Workers are `std::thread`s that are detached right after creation. Each one
  releases everything it owns before it exits.
- Inside a worker, `poll()` waits on both of its sockets at once. Whichever is
  readable is read with `recv()`, and exactly the bytes received are written to
  the other socket with `send_all()`. Bytes can flow in either direction at any
  time (TCP is full duplex), and the connection stays open for any number of
  messages.
- Workers share no sockets or buffers, so the forwarding code needs no mutex.
  The only shared object is the logger, which serializes its own output with a
  mutex.

### Transparent forwarding

- The gateway never interprets the bytes. It does not use the 2-byte length
  header, and it does not parse the MTI or the bitmap.
- `recv()` boundaries are not message boundaries, and the gateway does not
  treat them as such. It forwards every byte in order, so a message split
  across several reads, or several messages in one read, reach the other side
  unchanged.
- Received data is handled as raw bytes with an explicit length, never as a C
  string, so zero bytes and values such as `0x80` or `0xFF` are preserved.
- `send_all()` loops until every byte is written, because `send()` may accept
  fewer bytes than requested.

## Public test results

Run from the repository root, after `make`:

```sh
python3 public/test_gateway.py --gateway-cmd './gateway {listen} {authorizer}'
```

Result (all 5 tests pass):

```
test_p1_authorization (__main__.GatewayCase.test_p1_authorization) ... ok
test_p2_reuse_connection (__main__.GatewayCase.test_p2_reuse_connection) ... ok
test_p3_two_clients (__main__.GatewayCase.test_p3_two_clients) ... ok
test_p4_reconnect (__main__.GatewayCase.test_p4_reconnect) ... ok
test_p5_binary_bytes (__main__.GatewayCase.test_p5_binary_bytes) ... ok

----------------------------------------------------------------------
Ran 5 tests in 1.202s

OK
```

| Test | Scenario | Result |
|---|---|---|
| P1 | A request and response through the gateway | Pass |
| P2 | Multiple messages on one connection | Pass |
| P3 | Two concurrent clients | Pass |
| P4 | Disconnect and reconnect | Pass |
| P5 | Binary byte preservation | Pass |


## Questions

**1. Why can one `recv()` return only part of an ISO 8583 message?**

TCP is a byte stream, not a message protocol. It guarantees that bytes arrive
complete and in order, but it does not preserve the boundaries of the sender's
writes. A message can be split across several TCP segments by the network, by
the sender's or receiver's buffers, or by the MSS. `recv()` returns whatever
bytes are available in the kernel's receive buffer at that moment, up to the
size of the buffer you pass. So one message can arrive over several `recv()`
calls (fragmentation), and one `recv()` can return the end of one message plus
the start of the next (coalescing). A successful `recv()` only says how many
bytes were read, never that a whole message arrived. Message boundaries must
come from framing (for example the 2-byte length header). This gateway is a
transparent relay: it forwards exactly the `n` bytes each `recv()` returns, in
order, so it never needs to know where a message ends.

**2. What is the difference between the listening socket and an accepted socket?**

The listening socket is created with `socket()`, `bind()` and `listen()`. It is
passive: it is bound to the gateway's local address and port, it never carries
application data, and it only queues incoming connection requests. It stays
open for the whole life of the gateway. Each call to `accept()` returns a new,
separate socket, connected to one specific client. That accepted socket carries
the bytes of that client's session in both directions, and it is closed when
the session ends, while the listening socket keeps accepting other clients. In
this gateway the main thread owns the listening socket, and each accepted
socket is moved to the worker thread for its session, which is its only owner.

**3. Why does a successful `send()` not always mean that all requested bytes were sent?**

`send()` does not put bytes on the wire. It copies them into the kernel's
socket send buffer and returns how many bytes it accepted. If that buffer is
nearly full (for example because the peer reads slowly, or because of TCP flow
control), a blocking `send()` can return a count smaller than requested. That
is a partial write, and it is not an error. The caller must advance the pointer
and send the rest. Even when `send()` accepts every byte, that only means the
kernel took them, not that the peer received them. This gateway uses
`send_all()`, which loops until every byte is written, retries on `EINTR`, and
passes `MSG_NOSIGNAL` so that writing to a closed peer returns `EPIPE` instead
of raising `SIGPIPE`, which would kill the whole process.

**4. How can the gateway serve several long-lived client connections concurrently?**

A persistent connection spends most of its time blocked waiting for data, so a
single thread serving clients one at a time would stall everyone else. This
gateway uses one thread per connection. The main thread runs only the
`accept()` loop. For each client it starts a detached `std::thread` that owns
that client's socket and opens its own dedicated connection to the authorizer.
Inside each worker, `poll()` waits on both sockets at once, so the worker can
forward bytes in whichever direction they arrive, at any time. A blocked worker
blocks only its own session. Workers share no sockets or buffers, so the
forwarding code needs no mutex; the only shared object is the logger, which has
its own mutex. Alternatives such as a single thread with `poll`/`epoll` over
all sockets, or Boost.Asio, scale better to very large numbers of idle
connections, but one thread per connection is simpler and sufficient here.
Public test P3 checks this behavior.

**5. When one authorizer connection fails, what should happen to the other active clients?**

Nothing: they must keep working. Each session has its own dedicated authorizer
connection, so a failure is isolated to that session. If `connect()` to the
authorizer fails, or the authorizer connection later breaks (`recv()` returns 0
or an error, or `send()` fails with `EPIPE`/`ECONNRESET`), the worker ends only
that session and closes both of its sockets, the client and the authorizer, by
RAII. The gateway process, the listening socket and every other session
continue untouched. Several things guarantee this: `MSG_NOSIGNAL` and ignoring
`SIGPIPE` keep a broken socket from killing the process; each worker catches
all exceptions, so none can reach `std::terminate()`; and `accept()` errors are
logged and the loop continues. New clients get a new authorizer connection
attempt, so service resumes automatically once the authorizer is back.
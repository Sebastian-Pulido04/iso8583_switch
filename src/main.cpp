
#include <arpa/inet.h>    // inet_pton, inet_ntop, htons, ntohs
#include <netinet/in.h>   // sockaddr_in
#include <poll.h>         // poll, pollfd
#include <sys/socket.h>   // socket, setsockopt, bind, listen, accept, connect, recv, send
#include <unistd.h>       // close

#include <cerrno>         // errno
#include <charconv>       // std::from_chars
#include <chrono>
#include <csignal>        // std::signal, SIGPIPE
#include <cstddef>        // std::size_t
#include <cstring>        // std::memset
#include <exception>
#include <iostream>
#include <string>
#include <system_error>   // std::system_category, std::system_error
#include <thread>         // std::thread, std::this_thread::sleep_for
#include <utility>        // std::move, std::exchange

#include "logger.hpp"

// Human-readable text for the current errno, e.g. "Address already in use".
std::string errno_text() {
    return std::system_category().message(errno);
}

// "127.0.0.1:54321" from a sockaddr_in (the inverse of parse_endpoint).
std::string describe(const sockaddr_in& addr) {
    char ip[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof ip);
    return std::string(ip) + ":" + std::to_string(ntohs(addr.sin_port));
}

// Owns one file descriptor and closes it automatically in its destructor (RAII).
// Move-only: exactly one Socket object owns a given fd at any time, so the fd is
// closed exactly once, on every exit path, including early returns and exceptions.
class Socket {
public:
    Socket() = default;
    explicit Socket(int fd) : fd_(fd) {}
    ~Socket() { reset(); }

    Socket(const Socket&) = delete;             // no copies: two owners would close twice
    Socket& operator=(const Socket&) = delete;

    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    int get() const { return fd_; }
    bool valid() const { return fd_ != -1; }

    void reset() {
        if (fd_ != -1) {
            close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_ = -1;
};

// Parses "x.x.x.x:port" into a sockaddr_in ready for bind()/connect().
// Returns false and fills `error` if the text is invalid.
bool parse_endpoint(const std::string& text, sockaddr_in& out, std::string& error) {
    const auto colon = text.rfind(':');
    if (colon == std::string::npos) {
        error = "missing ':' between IP and port";
        return false;
    }

    const std::string ip   = text.substr(0, colon);
    const std::string port = text.substr(colon + 1);

    // Port: digits only, between 1 and 65535.
    unsigned long value = 0;
    const char* first = port.data();
    const char* last  = port.data() + port.size();
    const auto [ptr, ec] = std::from_chars(first, last, value);
    if (port.empty() || ec != std::errc() || ptr != last || value == 0 || value > 65535) {
        error = "invalid port '" + port + "' (must be 1-65535)";
        return false;
    }

    std::memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;
    out.sin_port   = htons(static_cast<uint16_t>(value));

    // IP: inet_pton returns 1 only for a valid IPv4 address.
    if (inet_pton(AF_INET, ip.c_str(), &out.sin_addr) != 1) {
        error = "invalid IPv4 address '" + ip + "'";
        return false;
    }
    return true;
}

// Creates the listening socket: socket -> setsockopt -> bind -> listen.
// Returns an invalid Socket on failure (already logged).
Socket create_listener(const sockaddr_in& addr) {
    Socket sock(socket(AF_INET, SOCK_STREAM, 0));
    if (!sock.valid()) {
        Logger::log("ERROR", "socket() failed: " + errno_text());
        return Socket();
    }

    // Lets the gateway restart on the same port without waiting for TIME_WAIT.
    const int yes = 1;
    if (setsockopt(sock.get(), SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes) == -1) {
        Logger::log("ERROR", "setsockopt(SO_REUSEADDR) failed: " + errno_text());
        return Socket();    // `sock` is closed automatically here
    }

    if (bind(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == -1) {
        Logger::log("ERROR", "bind(" + describe(addr) + ") failed: " + errno_text());
        return Socket();
    }

    if (listen(sock.get(), SOMAXCONN) == -1) {
        Logger::log("ERROR", "listen() failed: " + errno_text());
        return Socket();
    }
    return sock;
}

// Opens a new outgoing TCP connection to the authorizer.
// Returns an invalid Socket on failure (already logged).
Socket connect_to(const sockaddr_in& addr) {
    Socket sock(socket(AF_INET, SOCK_STREAM, 0));
    if (!sock.valid()) {
        Logger::log("ERROR", "socket() failed: " + errno_text());
        return Socket();
    }
    if (connect(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == -1) {
        Logger::log("ERROR", "connect(" + describe(addr) + ") failed: " + errno_text());
        return Socket();
    }
    return sock;
}

// Writes ALL `len` bytes. send() may accept fewer bytes than requested, so loop
// until everything is written. Returns false if the connection is broken.
bool send_all(int fd, const char* data, std::size_t len) {
    while (len > 0) {
        // MSG_NOSIGNAL: if the peer already closed, return -1/EPIPE instead of
        // raising SIGPIPE, which would kill the whole process (every client).
        const ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
        if (n == -1) {
            if (errno == EINTR) continue;   // interrupted by a signal: retry
            return false;                   // EPIPE, ECONNRESET, ...: broken
        }
        data += n;
        len  -= static_cast<std::size_t>(n);
    }
    return true;
}

// Forwards bytes in both directions until either side closes or an I/O error
// occurs. 
void relay(const Socket& client, const Socket& authorizer, const std::string& who) {
    pollfd fds[2] = {
        { client.get(),     POLLIN, 0 },   // [0] bytes from the client
        { authorizer.get(), POLLIN, 0 },   // [1] bytes from the authorizer
    };
    const char* const names[2] = { "client", "authorizer" };
    unsigned long long forwarded[2] = { 0, 0 };   // bytes forwarded from each side
    char buf[16384];

    std::string reason;
    while (reason.empty()) {
        // Sleep until at least one socket is readable, closed or in error.
        if (poll(fds, 2, -1) == -1) {
            if (errno == EINTR) continue;
            reason = "poll() failed: " + errno_text();
            break;
        }

        for (int i = 0; i < 2 && reason.empty(); ++i) {
            if (fds[i].revents == 0) continue;   // nothing happened on this socket

            const int from = fds[i].fd;
            const int to   = fds[1 - i].fd;      // the other socket of this session

            // Readiness only means recv() will not block: it may return any
            // number of bytes
            const ssize_t n = recv(from, buf, sizeof buf, 0);
            if (n == 0) {
                reason = std::string(names[i]) + " closed the connection";
            } else if (n == -1) {
                if (errno == EINTR) continue;
                reason = std::string("read error from ") + names[i] + ": " + errno_text();
            } else if (!send_all(to, buf, static_cast<std::size_t>(n))) {
                reason = std::string("write error to ") + names[1 - i] + ": " + errno_text();
            } else {
                forwarded[i] += static_cast<unsigned long long>(n);
            }
        }
    }

    Logger::log("INFO", "Session " + who + " ended: " + reason +
                        " (client->authorizer " + std::to_string(forwarded[0]) +
                        " bytes, authorizer->client " + std::to_string(forwarded[1]) + " bytes)");
}

// Runs in its own thread, one per accepted client.
// Owns both sockets of the session; both are closed when this function returns.
void handle_session(Socket client, sockaddr_in peer, sockaddr_in auth_addr) {
    const std::string who = describe(peer);
    // Any exception escaping a thread calls std::terminate and kills the WHOLE
    // gateway, so this session catches everything and only ends itself.
    try {
        Logger::log("INFO", "Session started for " + who);

        Socket authorizer = connect_to(auth_addr);
        if (!authorizer.valid()) {
            // Reject only this session; the rest of the gateway keeps running.
            Logger::log("WARN", "No authorizer for " + who + ", closing the session");
        } else {
            Logger::log("INFO", who + " connected to authorizer " + describe(auth_addr) +
                                " (fds " + std::to_string(client.get()) + " and " +
                                std::to_string(authorizer.get()) + ")");

            relay(client, authorizer, who);
        }
    } catch (const std::exception& e) {
        Logger::log("ERROR", "Exception in session " + who + ": " + e.what());
    } catch (...) {
        Logger::log("ERROR", "Unknown exception in session " + who);
    }
    Logger::log("INFO", "Session closed for " + who);
    // `authorizer` was destroyed at the end of the try block, `client` is destroyed here.
}

int main(int argc, char* argv[]) {
    const std::string usage =
        std::string("Usage: ") + argv[0] + " <listen_ip:port> <authorizer_ip:port>\n"
        "Example: " + argv[0] + " 0.0.0.0:8500 127.0.0.1:8600";

    if (argc != 3) {
        std::cerr << "Error: expected 2 arguments, got " << (argc - 1) << "\n"
                  << usage << "\n";
        return 2;
    }

    sockaddr_in listen_addr{};
    sockaddr_in auth_addr{};
    std::string error;

    if (!parse_endpoint(argv[1], listen_addr, error)) {
        std::cerr << "Error in listen endpoint '" << argv[1] << "': " << error << "\n"
                  << usage << "\n";
        return 2;
    }
    if (!parse_endpoint(argv[2], auth_addr, error)) {
        std::cerr << "Error in authorizer endpoint '" << argv[2] << "': " << error << "\n"
                  << usage << "\n";
        return 2;
    }

    // Second line of defense against SIGPIPE: send_all() already uses
    // MSG_NOSIGNAL, and this also covers any other write to a closed socket.
    std::signal(SIGPIPE, SIG_IGN);

    const Socket listener = create_listener(listen_addr);
    if (!listener.valid()) {
        return 1;   // no listening socket, no gateway
    }
    Logger::log("INFO", "Listening on " + describe(listen_addr) +
                        ", authorizer at " + describe(auth_addr));

    // Accept loop: the main thread stays here forever.
    while (true) {
        sockaddr_in peer{};
        socklen_t peer_len = sizeof peer;
        Socket client(accept(listener.get(), reinterpret_cast<sockaddr*>(&peer), &peer_len));

        if (!client.valid()) {
            // A failed accept() affects only that attempt: log it and keep accepting.
            if (errno == EINTR || errno == ECONNABORTED) {
                continue;   // interrupted, or the client left before being accepted
            }
            Logger::log("ERROR", "accept() failed: " + errno_text());
            if (errno == EMFILE || errno == ENFILE) {
                // Out of descriptors: brief pause so the loop does not spin at 100% CPU.
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        Logger::log("INFO", "Client connected from " + describe(peer) +
                            " (fd " + std::to_string(client.get()) + ")");

        // Hand the client socket over to its own thread. After the move, `client`
        // here is empty and the thread is the only owner of the fd.
        try {
            std::thread(handle_session, std::move(client), peer, auth_addr).detach();
        } catch (const std::system_error& e) {
            // Could not create a thread (e.g. resource limit): drop only this client.
            // Whoever owns the fd at this point closes it automatically.
            Logger::log("ERROR", "Could not create a thread for " + describe(peer) +
                                 ": " + e.what());
        }
    }
}
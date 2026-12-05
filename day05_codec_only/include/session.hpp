#pragma once
#include "iso8583_parser.hpp"
#include "transaction_store.hpp"
#include <boost/asio.hpp>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
namespace payment_gateway {
namespace asio = boost::asio;
using tcp = asio::ip::tcp;
using Clock = std::chrono::steady_clock;   // for durations: unaffected when the wall clock is adjusted (NTP, manual)

// One client connection and its own authorizer connection, served by one
// thread. Day 5: traffic is handled as complete frames. A client frame is
// parsed and decided BEFORE any of its bytes go upstream: it is forwarded
// unchanged, answered locally, or (when it cannot be trusted) the session is
// closed. Every write goes through a per-socket queue, so frames are never
// interleaved and memory use is bounded.
class Session : public std::enable_shared_from_this<Session> {
public:
    Session(asio::io_context& io, tcp::endpoint destination);
    tcp::socket& client();
    void start();

private:
    // Frames waiting to be written to one socket, oldest first. `on_sent`
    // runs after the frame was written (true) or the write failed (false).
    struct Outgoing {
        std::string bytes;
        std::function<void(bool)> on_sent;
    };
    // When a forwarded request entered the gateway and when it left upstream.
    struct Timing {
        Clock::time_point received;    // its complete frame was read from the client
        Clock::time_point forwarded;   // it was queued towards the authorizer
    };
    // A request forwarded upstream that still waits for its response.
    struct InFlight {
        std::uint64_t id;                            // tells a stale timer apart from a reused key
        Timing timing;
        std::string mti;
        std::string stan;
        std::unique_ptr<asio::steady_timer> timer;   // unique_ptr: the map may move entries, a timer must not move
    };
    struct Counters {
        std::size_t requests = 0, forwarded = 0, declined_locally = 0;
        std::size_t responses = 0, timeouts = 0, late_responses = 0;
    };
    struct WriteQueue {
        std::deque<Outgoing> frames;   // deque: push_back never moves the front being written
        std::size_t bytes = 0;
        bool writing = false;
    };

    // Connection to the authorizer, bounded by the upstream timeout.
    void on_connected(const boost::system::error_code& error);

    // Reading and backpressure.
    void read_client();
    void read_authorizer();
    bool may_read() const;

    // Frame handling.
    bool handle_client_frame(const std::string& frame);
    void handle_authorizer_frame(const std::string& frame);
    bool decide_policy_request(const std::string& frame, const ParsedMessage& request, Clock::time_point received);
    void forward_request(const std::string& frame, const ParsedMessage& request, Clock::time_point received);

    // Upstream timing: round trip per request, and a timeout that only logs.
    void track_request(const ParsedMessage& request, Clock::time_point received);
    void on_upstream_timeout(const std::string& key, std::uint64_t id);
    std::optional<Timing> match_response(const ParsedMessage& response, Clock::time_point arrived);

    // Writing.
    void send(WriteQueue& queue, tcp::socket& socket, std::string bytes, std::function<void(bool)> on_sent);
    void write_next(WriteQueue& queue, tcp::socket& socket);

    // Persistence, best effort: never throws, never blocks forwarding beyond
    // the configured busy timeout.
    TransactionStore* store();
    MerchantLookup lookup_merchant(const std::string& merchant_id);
    void persist(const ParsedMessage& message, const char* direction);
    void persist_local_decline(const ParsedMessage& request, const std::string& response_code);

    // Shutdown.
    void on_client_eof();
    void on_authorizer_eof();
    void finish_if_done();
    void stop();
    void log_summary() const;

    tcp::socket client_;
    tcp::socket authorizer_;
    tcp::endpoint destination_;
    std::unique_ptr<TransactionStore> store_;   // this worker's own database connection
    asio::steady_timer connect_timer_;
    bool connected_ = false;
    bool connect_timed_out_ = false;

    std::unordered_map<std::string, InFlight> in_flight_;              // key: response MTI + STAN + RRN
    std::unordered_map<std::string, Timing> timed_out_;               // timed out, response may still come
    std::uint64_t next_request_id_ = 0;
    Counters counters_;
    Clock::time_point started_ = Clock::now();

    std::array<char,16384> client_buffer_{};
    std::array<char,16384> authorizer_buffer_{};
    std::string client_inbound_;       // bytes received from the client, not yet a complete frame
    std::string authorizer_inbound_;   // same, from the authorizer
    WriteQueue to_client_;
    WriteQueue to_authorizer_;

    bool client_reading_ = false;
    bool authorizer_reading_ = false;
    bool client_eof_ = false;
    bool authorizer_eof_ = false;
    bool authorizer_shut_ = false;   // our send side towards the authorizer is closed
    bool client_shut_ = false;       // our send side towards the client is closed
    bool stopped_ = false;
};
void serve_client(tcp::socket::native_handle_type fd, tcp::endpoint destination);
}

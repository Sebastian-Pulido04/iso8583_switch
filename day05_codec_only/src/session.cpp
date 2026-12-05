#include "session.hpp"
#include "financial_event.hpp"
#include "framing.hpp"
#include "gateway_config.hpp"
#include "logger.hpp"
#include "policy.hpp"
#include <cctype>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>
#include <unistd.h>
namespace payment_gateway {
namespace {

constexpr std::size_t kDeStan = 11;
constexpr std::size_t kDeRrn = 37;
constexpr std::size_t kDeResponseCode = 39;

const Iso8583Parser& codec() {
    static const Iso8583Parser instance{};
    return instance;
}

// Number of data elements present: a log-safe summary of a message.
std::string field_count(const ParsedMessage& message) {
    std::size_t count = 0;
    for (const bool present : message.present) count += present ? 1 : 0;
    return std::to_string(count);
}

// STAN for log lines when it is a well-formed 6-digit value, never anything
// else from the message (no PAN, no amounts, no raw bytes).
std::string stan_for_log(const ParsedMessage& message) {
    if (!message.present[kDeStan] || message.fields[kDeStan].size() != 6 ||
        message.fields[kDeStan].find_first_not_of("0123456789") != std::string::npos) {
        return "?";
    }
    return message.fields[kDeStan];
}

// DE39 is a 2-character code, not sensitive; anything else logs as "?".
std::string response_code_for_log(const ParsedMessage& message) {
    if (!message.present[kDeResponseCode] || message.fields[kDeResponseCode].size() != 2) return "?";
    for (const char c : message.fields[kDeResponseCode]) {
        if (!std::isalnum(static_cast<unsigned char>(c))) return "?";
    }
    return message.fields[kDeResponseCode];
}

// Milliseconds with microsecond precision, e.g. "12.345".
std::string elapsed_ms(Clock::time_point from, Clock::time_point to) {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(to - from).count();
    char text[32];
    std::snprintf(text, sizeof text, "%lld.%03lld", static_cast<long long>(us / 1000), static_cast<long long>(us % 1000));
    return text;
}

// Correlation key of a message: MTI + STAN + RRN. A request is keyed by the
// MTI of the response it expects (0100 -> 0110, 0420 -> 0430, 0800 -> 0810),
// so a 0200 and its 0420 reversal, which share STAN and RRN, never collide.
std::optional<std::string> correlation_key(std::string mti, const ParsedMessage& message) {
    if (mti.size() != 4) return std::nullopt;
    const std::string stan = stan_for_log(message);
    if (stan == "?") return std::nullopt;
    const std::string rrn = message.present[kDeRrn] ? message.fields[kDeRrn] : "-";
    return mti + ':' + stan + ':' + rrn;
}

std::optional<std::string> expected_response_mti(const std::string& request_mti) {
    // Request function digit 0 or 2 (request, advice) -> response 1 or 3.
    if (request_mti.size() != 4 || (request_mti[2] != '0' && request_mti[2] != '2')) return std::nullopt;
    std::string response = request_mti;
    response[2] = static_cast<char>(response[2] + 1);
    return response;
}

} // namespace

Session::Session(asio::io_context& io, tcp::endpoint destination)
    : client_(io), authorizer_(io), destination_(destination), connect_timer_(io) {}

tcp::socket& Session::client() { return client_; }

// ------------------------------------------------------------- connection --

// The starter connected with a blocking call: an authorizer that never answers
// the SYN could hold this thread for minutes. Now the connect is asynchronous
// and bounded by the upstream timeout.
void Session::start() {
    auto self = shared_from_this();
    connect_timer_.expires_after(gateway_config().upstream_timeout);
    connect_timer_.async_wait([self](const boost::system::error_code& error) {
        if (error || self->stopped_ || self->connected_) return;   // cancelled: connect finished first
        self->connect_timed_out_ = true;
        boost::system::error_code ignored;
        self->authorizer_.close(ignored);                          // aborts the pending connect
    });
    authorizer_.async_connect(destination_, [self](const boost::system::error_code& error) {
        self->on_connected(error);
    });
}

void Session::on_connected(const boost::system::error_code& error) {
    connect_timer_.cancel();
    if (stopped_) return;
    if (connect_timed_out_) {
        log("Authorizer connection failed: no answer within " +
            std::to_string(gateway_config().upstream_timeout.count()) + " ms; closing client");
        stop();
        return;
    }
    if (error) { log("Authorizer connection failed: " + error.message()); stop(); return; }
    connected_ = true;
    log("authorizer connected in " + elapsed_ms(started_, Clock::now()) + " ms");
    // The client is read only once the authorizer is reachable: until then a
    // request that passes the rules would have nowhere to go.
    read_client();
    read_authorizer();
}

// ---------------------------------------------------------------- reading --

// Backpressure: stop reading from BOTH peers while either output queue is
// over its limit. A peer that does not read its responses then slows down
// its own requests, instead of growing this session's memory without bound.
bool Session::may_read() const {
    const std::size_t limit = gateway_config().max_queued_bytes;
    return !stopped_ && to_client_.bytes <= limit && to_authorizer_.bytes <= limit;
}

void Session::read_client() {
    if (!connected_ || client_reading_ || client_eof_ || !may_read()) return;
    client_reading_ = true;
    auto self = shared_from_this();
    client_.async_read_some(asio::buffer(client_buffer_), [self](const boost::system::error_code& error, std::size_t bytes) {
        self->client_reading_ = false;
        if (self->stopped_) return;
        if (error == asio::error::eof) { self->on_client_eof(); return; }
        if (error) { self->stop(); return; }
        self->client_inbound_.append(self->client_buffer_.data(), bytes);
        // Handle every COMPLETE frame now; a partial frame waits for more bytes.
        std::string frame;
        for (;;) {
            const FrameStatus status = take_frame(self->client_inbound_, frame);
            if (status == FrameStatus::need_more) break;
            if (status == FrameStatus::invalid_length) {
                log("client framing error: invalid length header; closing session");
                self->stop();
                return;
            }
            if (!self->handle_client_frame(frame)) return;   // session closed
        }
        self->read_client();
    });
}

void Session::read_authorizer() {
    if (!connected_ || authorizer_reading_ || authorizer_eof_ || !may_read()) return;
    authorizer_reading_ = true;
    auto self = shared_from_this();
    authorizer_.async_read_some(asio::buffer(authorizer_buffer_), [self](const boost::system::error_code& error, std::size_t bytes) {
        self->authorizer_reading_ = false;
        if (self->stopped_) return;
        if (error == asio::error::eof) { self->on_authorizer_eof(); return; }
        if (error) { self->stop(); return; }
        self->authorizer_inbound_.append(self->authorizer_buffer_.data(), bytes);
        std::string frame;
        for (;;) {
            const FrameStatus status = take_frame(self->authorizer_inbound_, frame);
            if (status == FrameStatus::need_more) break;
            if (status == FrameStatus::invalid_length) {
                log("authorizer framing error: invalid length header; closing session");
                self->stop();
                return;
            }
            self->handle_authorizer_frame(frame);
        }
        self->read_authorizer();
    });
}

// ----------------------------------------------------------- client frames --

// Returns false when the session was closed.
bool Session::handle_client_frame(const std::string& frame) {
    const Clock::time_point received = Clock::now();
    ++counters_.requests;
    ParsedMessage request;
    try {
        request = codec().parse(frame_payload(frame));
    } catch (const ParseError& error) {
        // A complete frame whose content is not valid ISO 8583. Its MTI and
        // correlation fields cannot be trusted, so no reliable reply can be
        // built: nothing goes upstream and the session is closed.
        log(std::string("request unparsed ISO8583 frame (") + error.what() + "); not forwarded, closing session");
        stop();
        return false;
    }
    log("request ISO8583 MTI=" + request.mti + " fields=" + field_count(request));

    if (is_policy_request(request.mti)) {
        return decide_policy_request(frame, request, received);
    }
    // Day 4 behavior for everything else (0220, 0420, 0800, ...).
    forward_request(frame, request, received);
    return true;
}

bool Session::decide_policy_request(const std::string& frame, const ParsedMessage& request, Clock::time_point received) {
    const Decision decision = evaluate_request(request, [this](const std::string& merchant_id) {
        return lookup_merchant(merchant_id);
    });
    const std::string stan = stan_for_log(request);

    if (decision.action == Decision::Action::forward) {
        // Passed the local rules. NOT an approval: the authorizer decides.
        log("request MTI=" + request.mti + " STAN=" + stan + " passed local policy (checked in " +
            elapsed_ms(received, Clock::now()) + " ms); forwarding");
        forward_request(frame, request, received);
        return true;
    }

    // Local decline: the authorizer receives nothing for this request.
    const auto reply = build_local_response(request, decision.response_code);
    if (!reply) {
        log("request MTI=" + request.mti + " declined (" + decision.reason +
            ") but has no usable STAN/RRN for a reply; closing session");
        stop();
        return false;
    }
    std::string reply_frame;
    try {
        reply_frame = make_frame(codec().compose(*reply));
    } catch (const std::exception& error) {
        log(std::string("request MTI=") + request.mti + " declined (" + decision.reason +
            ") but the reply cannot be composed (" + error.what() + "); closing session");
        stop();
        return false;
    }
    ++counters_.declined_locally;
    // Local rejection latency: complete request frame received -> reply
    // queued. Measured separately from the forwarded round trip.
    const std::string latency = elapsed_ms(received, Clock::now());
    // The reply goes out first; the DECLINED row is written once it was sent,
    // so a slow database never delays the answer to the client.
    auto self = shared_from_this();
    const std::string code = decision.response_code;
    const std::string reason = decision.reason;
    send(to_client_, client_, std::move(reply_frame), [self, request, code, reason, stan, latency](bool sent) {
        log("request MTI=" + request.mti + " STAN=" + stan + " declined locally: " + reason + " DE39=" + code +
            " local_reject_ms=" + latency + (sent ? "" : " (reply not delivered: client gone)"));
        self->persist_local_decline(request, code);   // the decision stands even if the write failed
    });
    return true;
}

void Session::forward_request(const std::string& frame, const ParsedMessage& request, Clock::time_point received) {
    persist(request, "request");     // PENDING before the bytes leave
    track_request(request, received);
    ++counters_.forwarded;
    send(to_authorizer_, authorizer_, frame, nullptr);   // the ORIGINAL frame, unchanged
}

// ---------------------------------------------------------- upstream timing --

void Session::track_request(const ParsedMessage& request, Clock::time_point received) {
    const auto response_mti = expected_response_mti(request.mti);
    const auto key = response_mti ? correlation_key(*response_mti, request) : std::nullopt;
    if (!key) return;   // no STAN, or an MTI that expects no response: not timed
    if (in_flight_.count(*key) != 0) {
        log("request MTI=" + request.mti + " STAN=" + stan_for_log(request) +
            " duplicates a request still in flight; not timed");
        return;
    }
    InFlight entry;
    entry.id = ++next_request_id_;
    entry.timing = Timing{received, Clock::now()};
    entry.mti = request.mti;
    entry.stan = stan_for_log(request);
    entry.timer = std::make_unique<asio::steady_timer>(client_.get_executor(), gateway_config().upstream_timeout);
    auto self = shared_from_this();
    const std::string k = *key;
    const std::uint64_t id = entry.id;
    entry.timer->async_wait([self, k, id](const boost::system::error_code& error) {
        if (error || self->stopped_) return;   // cancelled: the response arrived in time
        self->on_upstream_timeout(k, id);
    });
    in_flight_.emplace(*key, std::move(entry));
}

// The authorizer did not answer in time. The outcome is UNKNOWN: it may have
// approved and only the response was lost. So the gateway invents nothing:
// no approval, no decline to the client, no row change. The row stays
// PENDING for reconciliation, and the terminal applies its own timeout
// (typically by sending a reversal).
void Session::on_upstream_timeout(const std::string& key, std::uint64_t id) {
    const auto it = in_flight_.find(key);
    if (it == in_flight_.end() || it->second.id != id) return;   // stale timer
    ++counters_.timeouts;
    log("upstream timeout: MTI=" + it->second.mti + " STAN=" + it->second.stan + " no response after " +
        elapsed_ms(it->second.timing.forwarded, Clock::now()) + " ms; outcome unknown, transaction stays PENDING");
    timed_out_[key] = it->second.timing;
    in_flight_.erase(it);
}

// Finds the request this response answers and stops its timeout. Returns its
// timing so the caller can log the total once the response was relayed.
std::optional<Session::Timing> Session::match_response(const ParsedMessage& response, Clock::time_point arrived) {
    const auto key = correlation_key(response.mti, response);
    const std::string summary = "response MTI=" + response.mti + " STAN=" + stan_for_log(response) +
                                " DE39=" + response_code_for_log(response);
    if (key) {
        if (const auto it = in_flight_.find(*key); it != in_flight_.end()) {
            const Timing timing = it->second.timing;
            it->second.timer->cancel();
            in_flight_.erase(it);
            return timing;
        }
        if (const auto late = timed_out_.find(*key); late != timed_out_.end()) {
            // The real decision, just late: forwarded and recorded like any other.
            ++counters_.late_responses;
            log(summary + " arrived late (after the timeout), upstream_ms=" + elapsed_ms(late->second.forwarded, arrived));
            const Timing timing = late->second;
            timed_out_.erase(late);
            return timing;
        }
    }
    log(summary + " has no matching request in this session");
    return std::nullopt;
}

// ------------------------------------------------------- authorizer frames --

void Session::handle_authorizer_frame(const std::string& frame) {
    const Clock::time_point arrived = Clock::now();
    ++counters_.responses;
    // Parsing is pure CPU work (microseconds), so it is done here to stop the
    // clock and the timeout timer. The DATABASE stays off this path: the frame
    // is forwarded first and recorded after the write completes.
    std::optional<ParsedMessage> response;
    std::optional<Timing> timing;
    try {
        response = codec().parse(frame_payload(frame));
        log("response ISO8583 MTI=" + response->mti + " fields=" + field_count(*response));
        timing = match_response(*response, arrived);
    } catch (const ParseError& error) {
        log(std::string("response unparsed ISO8583 frame (") + error.what() + "); forwarded, not recorded");
    }
    auto self = shared_from_this();
    send(to_client_, client_, frame, [self, response, timing, arrived](bool sent) {
        if (response && timing) {
            // Forwarded latency: complete request frame received -> upstream
            // response sent back to the client. upstream_ms is the part spent
            // waiting for the authorizer.
            log("response MTI=" + response->mti + " STAN=" + stan_for_log(*response) +
                " DE39=" + response_code_for_log(*response) +
                (sent ? " relayed forwarded_ms=" + elapsed_ms(timing->received, Clock::now())
                      : std::string(" not delivered: client gone")) +
                " upstream_ms=" + elapsed_ms(timing->forwarded, arrived));
        }
        if (response) self->persist(*response, "response");
    });
}

// ----------------------------------------------------------------- writing --

void Session::send(WriteQueue& queue, tcp::socket& socket, std::string bytes, std::function<void(bool)> on_sent) {
    if (stopped_) {
        if (on_sent) on_sent(false);
        return;
    }
    queue.bytes += bytes.size();
    queue.frames.push_back(Outgoing{std::move(bytes), std::move(on_sent)});
    write_next(queue, socket);
}

// At most one write in flight per socket: Asio forbids overlapping
// async_write calls on one socket, and whole frames must never interleave.
void Session::write_next(WriteQueue& queue, tcp::socket& socket) {
    if (queue.writing || queue.frames.empty() || stopped_) return;
    queue.writing = true;
    auto self = shared_from_this();
    asio::async_write(socket, asio::buffer(queue.frames.front().bytes),
        [self, &queue, &socket](const boost::system::error_code& error, std::size_t) {
            Outgoing done = std::move(queue.frames.front());
            queue.frames.pop_front();
            queue.bytes -= done.bytes.size();
            queue.writing = false;
            if (done.on_sent) done.on_sent(!error);
            if (error) { self->stop(); return; }
            self->write_next(queue, socket);
            // A drained queue may let reading resume (backpressure released)
            // and may complete a pending half-close.
            self->read_client();
            self->read_authorizer();
            if (self->client_eof_ && !self->authorizer_shut_ && self->to_authorizer_.frames.empty()) {
                boost::system::error_code ignored;
                self->authorizer_.shutdown(tcp::socket::shutdown_send, ignored);
                self->authorizer_shut_ = true;
            }
            if (self->authorizer_eof_ && !self->client_shut_ && self->to_client_.frames.empty()) {
                boost::system::error_code ignored;
                self->client_.shutdown(tcp::socket::shutdown_send, ignored);
                self->client_shut_ = true;
            }
            self->finish_if_done();
        });
}

// ------------------------------------------------------------- persistence --

TransactionStore* Session::store() {
    const auto& config = gateway_config();
    if (!config.database_path) return nullptr;
    if (!store_) {
        try {
            store_ = std::make_unique<TransactionStore>(*config.database_path, config.database_busy_timeout);
        } catch (const std::exception& error) {
            log(std::string("database unavailable: ") + error.what());
            return nullptr;   // retried on the next message
        }
    }
    return store_.get();
}

MerchantLookup Session::lookup_merchant(const std::string& merchant_id) {
    TransactionStore* s = store();
    if (s == nullptr) return MerchantLookup::unavailable;   // fail closed: no table to check
    const MerchantLookup result = s->lookup_merchant(merchant_id);
    if (result == MerchantLookup::unavailable) log("merchant lookup failed (database error)");
    return result;
}

void Session::persist(const ParsedMessage& message, const char* direction) {
    try {
        const auto now = std::chrono::system_clock::now();   // wall clock: this is a timestamp
        const auto event = map_financial_event(message, now);
        if (!event) return;   // 0800/0810 and other non-financial traffic: no row
        TransactionStore* s = store();
        if (s == nullptr) return;
        const RecordResult result = s->record(*event, now);
        log(std::string(direction) + " " + event->operation + ": " + to_string(result));
    } catch (const MappingError& error) {
        log(std::string(direction) + " financial message not recorded: " + error.what());
    } catch (const std::exception& error) {
        // Technical failure (locked beyond the busy timeout, I/O, ...). Not a
        // payment decline: no row changes and forwarding continues.
        log(std::string(direction) + " persistence failed: " + error.what());
    }
}

void Session::persist_local_decline(const ParsedMessage& request, const std::string& response_code) {
    try {
        const auto now = std::chrono::system_clock::now();
        const auto event = map_financial_event(request, now);
        if (!event) return;
        TransactionStore* s = store();
        if (s == nullptr) return;
        const RecordResult result = s->record_local_decline(*event, response_code, now);
        log("request " + event->operation + ": " + to_string(result) + " DE39=" + response_code);
    } catch (const MappingError& error) {
        log(std::string("local decline not recorded: ") + error.what());
    } catch (const std::exception& error) {
        log(std::string("local decline persistence failed: ") + error.what());
    }
}

// ---------------------------------------------------------------- shutdown --

void Session::on_client_eof() {
    client_eof_ = true;
    if (!client_inbound_.empty()) {
        // The client ended in the middle of a frame: those bytes never form a
        // message, so they are dropped, never forwarded.
        log("client closed with a truncated frame (" + std::to_string(client_inbound_.size()) +
            " bytes); not forwarded");
        client_inbound_.clear();
    }
    // Half-close towards the authorizer once everything queued for it is sent;
    // keep reading responses that are still on their way.
    if (to_authorizer_.frames.empty() && !authorizer_shut_) {
        boost::system::error_code ignored;
        authorizer_.shutdown(tcp::socket::shutdown_send, ignored);
        authorizer_shut_ = true;
    }
    finish_if_done();
}

void Session::on_authorizer_eof() {
    authorizer_eof_ = true;
    if (!authorizer_inbound_.empty()) {
        log("authorizer closed with a truncated frame (" + std::to_string(authorizer_inbound_.size()) +
            " bytes); not forwarded");
        authorizer_inbound_.clear();
    }
    if (to_client_.frames.empty() && !client_shut_) {
        boost::system::error_code ignored;
        client_.shutdown(tcp::socket::shutdown_send, ignored);
        client_shut_ = true;
    }
    finish_if_done();
}

void Session::finish_if_done() {
    if (client_eof_ && authorizer_eof_ && !to_client_.writing && !to_authorizer_.writing &&
        to_client_.frames.empty() && to_authorizer_.frames.empty()) {
        stop();
    }
}

void Session::stop() {
    if (stopped_) return;
    stopped_ = true;
    // Frames still waiting in a queue will never be written. Tell each one
    // (a local decline still records its DECLINED row). The frame being
    // written right now, if any, stays: its own write handler removes it when
    // the close below aborts the write.
    for (WriteQueue* queue : {&to_client_, &to_authorizer_}) {
        std::deque<Outgoing> unsent;
        while (queue->frames.size() > (queue->writing ? 1U : 0U)) {
            unsent.push_front(std::move(queue->frames.back()));
            queue->frames.pop_back();
        }
        for (Outgoing& item : unsent) {
            queue->bytes -= item.bytes.size();
            if (item.on_sent) item.on_sent(false);
        }
    }
    // Pending timers hold a reference to this session: cancel them so it can
    // be destroyed now instead of when the last timeout would have expired.
    connect_timer_.cancel();
    for (auto& [key, entry] : in_flight_) entry.timer->cancel();
    log_summary();
    boost::system::error_code ignored;
    client_.close(ignored);
    authorizer_.close(ignored);
}

void Session::log_summary() const {
    log("session closed after " + elapsed_ms(started_, Clock::now()) + " ms: requests=" +
        std::to_string(counters_.requests) + " forwarded=" + std::to_string(counters_.forwarded) +
        " declined_locally=" + std::to_string(counters_.declined_locally) +
        " responses=" + std::to_string(counters_.responses) + " timeouts=" + std::to_string(counters_.timeouts) +
        " late_responses=" + std::to_string(counters_.late_responses) +
        " unanswered=" + std::to_string(in_flight_.size()));
}

void serve_client(tcp::socket::native_handle_type fd, tcp::endpoint destination) {
    try {
        asio::io_context io;
        auto session = std::make_shared<Session>(io, destination);
        boost::system::error_code error;
        session->client().assign(tcp::v4(), fd, error);
        if (error) { ::close(fd); throw std::runtime_error("Socket assignment: " + error.message()); }
        session->start();
        io.run();
    } catch (const std::exception& error) {
        log(std::string("Session failure: ") + error.what());
    }
}
}

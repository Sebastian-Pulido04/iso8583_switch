#pragma once

#include "iso8583_parser.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>

namespace payment_gateway {

// A financial message whose business data cannot be extracted reliably
// (missing or malformed STAN, RRN, DE13, amount, ...). The caller logs it
// safely and records nothing: no fabricated rows.
class MappingError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class MessageRole { request, response };

// The business view of one financial ISO 8583 message: what is stored in the
// transactions table, and nothing else. It never holds the PAN, Track 2,
// PIN block, DE55 or the raw wire.
struct FinancialEvent {
    MessageRole role = MessageRole::request;
    std::string operation;          // AUTHORIZATION, FINANCIAL, ADVICE, REVERSAL
    std::string stan;               // DE11
    std::string rrn;                // DE37
    std::string transaction_date;   // from DE13, "YYYY-MM-DD"

    // Requests only. Empty optional = absent from the message = NULL column.
    std::optional<std::int64_t> amount_minor;   // DE4, integer minor units
    std::optional<std::string> currency;        // DE49, numeric code
    std::optional<std::string> merchant_ref;    // DE42, right-trimmed

    // Responses only: DE39 as received.
    std::string outcome_code;
};

// Maps a parsed message to its financial event.
// - Returns std::nullopt for messages outside the financial scope
//   (0800/0810 network management, unknown MTIs): they create no row.
// - Throws MappingError for an in-scope MTI with unusable business data.
// `now` is the current time; DE13 has no year, so the year is resolved
// from the current UTC date.
std::optional<FinancialEvent> map_financial_event(const ParsedMessage& message,
                                                  std::chrono::system_clock::time_point now);

// DE13 ("MMDD") to "YYYY-MM-DD", using the current UTC date: the most recent
// occurrence of that month and day that is not later than tomorrow (one day
// of clock skew). So "1231" received on January 1 belongs to the previous
// year, "0101" received at 23:59 on December 31 to the next one, and "0101"
// received in July to the January 1 that already passed. Throws MappingError
// for a value that is not a valid MMDD (for example "1301" or "0230") or has
// no occurrence in the last year (a "0229" far from a leap year).
std::string resolve_transaction_date(const std::string& mmdd,
                                     std::chrono::system_clock::time_point now);

// UTC ISO-8601 timestamp, e.g. "2026-12-03T19:25:07Z".
std::string utc_timestamp(std::chrono::system_clock::time_point now);

} // namespace payment_gateway

#include "financial_event.hpp"

#include <array>
#include <cstdio>
#include <ctime>
#include <string_view>

namespace payment_gateway {

namespace {

// ISO 8583 DE numbers used by this mapping. Named so the code never reads
// fields[11] or fields[37] as unexplained literals.
constexpr std::size_t kDeAmount = 4;            // Amount, Transaction       n 12
constexpr std::size_t kDeStan = 11;             // System Trace Audit Number n 6
constexpr std::size_t kDeLocalDate = 13;        // Date, Local Transaction   n 4 (MMDD)
constexpr std::size_t kDeRrn = 37;              // Retrieval Reference No.   an 12
constexpr std::size_t kDeResponseCode = 39;     // Response Code             an 2
constexpr std::size_t kDeCardAcceptorId = 42;   // Card Acceptor Id Code     ans 15
constexpr std::size_t kDeCurrency = 49;         // Currency Code             n 3

struct MtiRule {
    std::string_view mti;
    MessageRole role;
    std::string_view operation;
};

// The financial scope of Day 4. Any other MTI (0800/0810 network management,
// repeats, unknown values) is not a financial event.
constexpr std::array<MtiRule, 8> kFinancialMtis{{
    {"0100", MessageRole::request,  "AUTHORIZATION"},
    {"0110", MessageRole::response, "AUTHORIZATION"},
    {"0200", MessageRole::request,  "FINANCIAL"},
    {"0210", MessageRole::response, "FINANCIAL"},
    {"0220", MessageRole::request,  "ADVICE"},
    {"0230", MessageRole::response, "ADVICE"},
    {"0420", MessageRole::request,  "REVERSAL"},
    {"0430", MessageRole::response, "REVERSAL"},
}};

bool all_digits(const std::string& text) {
    if (text.empty()) return false;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

// Present field value, or MappingError naming the missing DE.
const std::string& required(const ParsedMessage& message, std::size_t de, const char* name) {
    if (!message.present[de]) {
        throw MappingError(std::string(name) + " (DE" + std::to_string(de) + ") is missing");
    }
    return message.fields[de];
}

void require_digits(const std::string& value, std::size_t length, std::size_t de, const char* name) {
    if (value.size() != length || !all_digits(value)) {
        throw MappingError(std::string(name) + " (DE" + std::to_string(de) + ") must be " +
                           std::to_string(length) + " decimal digits");
    }
}

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's
// days_from_civil algorithm). Lets dates be compared without time zones.
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned shifted_month = m > 2 ? m - 3 : m + 9;   // March = 0 ... February = 11
    const unsigned doy = (153 * shifted_month + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

bool is_leap(std::int64_t y) {
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

unsigned days_in_month(std::int64_t y, unsigned m) {
    constexpr std::array<unsigned, 12> kDays{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && is_leap(y) ? 29U : kDays[m - 1];
}

// Current UTC calendar date. gmtime_r() is the thread-safe form of gmtime():
// several workers call this at the same time.
std::tm utc_calendar(std::chrono::system_clock::time_point now) {
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    if (gmtime_r(&seconds, &utc) == nullptr) {
        throw MappingError("cannot convert the current time to UTC");
    }
    return utc;
}

} // namespace

std::string resolve_transaction_date(const std::string& mmdd,
                                     std::chrono::system_clock::time_point now) {
    require_digits(mmdd, 4, kDeLocalDate, "local transaction date");
    const auto month = static_cast<unsigned>((mmdd[0] - '0') * 10 + (mmdd[1] - '0'));
    const auto day = static_cast<unsigned>((mmdd[2] - '0') * 10 + (mmdd[3] - '0'));
    if (month < 1 || month > 12 || day < 1) {
        throw MappingError("local transaction date (DE13) is not a valid MMDD");
    }

    const std::tm today = utc_calendar(now);
    const std::int64_t this_year = static_cast<std::int64_t>(today.tm_year) + 1900;
    const std::int64_t today_days = days_from_civil(this_year, static_cast<unsigned>(today.tm_mon + 1),
                                                    static_cast<unsigned>(today.tm_mday));

    // A transaction date is in the past or today: advices (0220) can arrive
    // days later. It can only be "in the future" by clock skew around
    // midnight, so at most tomorrow (e.g. "0101" received at 23:59:50 on
    // December 31 is January 1 of the next year). The answer is therefore the
    // MOST RECENT occurrence of MMDD that is not later than tomorrow: "1231"
    // received on January 1 is the previous year, and "0101" received in July
    // is the January 1 that already passed, never the next one.
    constexpr std::int64_t kMaxFutureDays = 1;
    // Only 0229 can be older than a year (the last leap day); such a stale
    // date is rejected rather than stored.
    constexpr std::int64_t kMaxPastDays = 366;

    bool found = false;
    std::int64_t best_year = 0;
    for (std::int64_t year = this_year + 1; year >= this_year - 1; --year) {   // newest first
        if (day > days_in_month(year, month)) continue;   // e.g. 0229 in a non-leap year
        const std::int64_t offset = days_from_civil(year, month, day) - today_days;
        if (offset > kMaxFutureDays) continue;            // too far in the future
        if (offset < -kMaxPastDays) break;                // older candidates are even older
        best_year = year;
        found = true;
        break;                                            // the newest acceptable one
    }
    if (!found) {
        throw MappingError("local transaction date (DE13) is not a valid recent MMDD");
    }

    char text[48];   // large enough for any long long year: never truncated
    std::snprintf(text, sizeof text, "%04lld-%02u-%02u",
                  static_cast<long long>(best_year), month, day);
    return text;
}

std::string utc_timestamp(std::chrono::system_clock::time_point now) {
    const std::tm utc = utc_calendar(now);
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return text;
}

std::optional<FinancialEvent> map_financial_event(const ParsedMessage& message,
                                                  std::chrono::system_clock::time_point now) {
    const MtiRule* rule = nullptr;
    for (const auto& candidate : kFinancialMtis) {
        if (candidate.mti == message.mti) {
            rule = &candidate;
            break;
        }
    }
    if (rule == nullptr) {
        return std::nullopt;   // not a financial message: no row, not an error
    }

    FinancialEvent event;
    event.role = rule->role;
    event.operation = std::string(rule->operation);

    // Correlation key, required in both directions.
    event.stan = required(message, kDeStan, "STAN");
    require_digits(event.stan, 6, kDeStan, "STAN");
    event.rrn = required(message, kDeRrn, "RRN");
    if (event.rrn.size() != 12) {
        throw MappingError("RRN (DE37) must be 12 characters");
    }
    event.transaction_date =
        resolve_transaction_date(required(message, kDeLocalDate, "local transaction date"), now);

    if (event.role == MessageRole::response) {
        // Without DE39 the outcome is unknown: completing the row would
        // fabricate a result, so the response is rejected instead.
        event.outcome_code = required(message, kDeResponseCode, "response code");
        if (event.outcome_code.size() != 2) {
            throw MappingError("response code (DE39) must be 2 characters");
        }
        return event;
    }

    // Request business data. Each field is optional: absent means NULL, but a
    // present field with a malformed value makes the whole event unreliable.
    if (message.present[kDeAmount]) {
        const std::string& amount = message.fields[kDeAmount];
        require_digits(amount, 12, kDeAmount, "amount");
        // 12 digits are at most 999,999,999,999: always fits in int64.
        std::int64_t value = 0;
        for (const char c : amount) value = value * 10 + (c - '0');
        event.amount_minor = value;
    }
    if (message.present[kDeCurrency]) {
        const std::string& currency = message.fields[kDeCurrency];
        require_digits(currency, 3, kDeCurrency, "currency code");
        event.currency = currency;
    }
    if (message.present[kDeCardAcceptorId]) {
        // DE42 is a fixed-width field padded with spaces on the right.
        std::string merchant = message.fields[kDeCardAcceptorId];
        const auto last = merchant.find_last_not_of(' ');
        merchant.erase(last == std::string::npos ? 0 : last + 1);
        if (!merchant.empty()) {
            event.merchant_ref = merchant;
        }
    }
    // cardholder_ref stays NULL: DE2 (PAN) and DE35 (Track 2) are never read.
    return event;
}

} // namespace payment_gateway

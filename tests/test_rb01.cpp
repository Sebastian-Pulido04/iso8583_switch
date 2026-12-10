// Unit tests for the RB-01 card expiration rule.
// Plain C++, no framework: each case states its expected result, the program prints
// PASS or FAIL per case and returns a non-zero exit code if any case fails (CTest failure).
// Every case passes a fixed receipt year, so results never depend on the execution date.
#include "rb01.hpp"

#include <iostream>
#include <string>
#include <vector>

using payment_gateway::ParsedMessage;
using payment_gateway::Rb01Result;
using payment_gateway::evaluate_rb01;
using payment_gateway::rb01_response_code;

namespace {

constexpr const char* kAbsent = nullptr;   // the field is not present in the message

struct Case {
    std::string name;
    std::string mti;
    const char* de13;   // MMDD, or kAbsent
    const char* de14;   // YYMM, or kAbsent
    int receipt_year;
    Rb01Result expected;
};

// A synthetic, otherwise valid request: only the fields RB-01 reads are varied.
ParsedMessage message(const Case& c) {
    ParsedMessage m{};
    m.mti = c.mti;
    m.present[2] = true;  m.fields[2] = "4111111111111111";   // synthetic test PAN
    m.present[4] = true;  m.fields[4] = "000000001000";
    m.present[11] = true; m.fields[11] = "000123";
    m.present[37] = true; m.fields[37] = "000000000123";
    m.present[42] = true; m.fields[42] = "MERCHANT0000001";
    if (c.de13 != kAbsent) { m.present[13] = true; m.fields[13] = c.de13; }
    if (c.de14 != kAbsent) { m.present[14] = true; m.fields[14] = c.de14; }
    return m;
}

const char* name_of(Rb01Result r) {
    switch (r) {
        case Rb01Result::not_applicable: return "not_applicable";
        case Rb01Result::pass: return "pass";
        case Rb01Result::format_error: return "format_error (30)";
        case Rb01Result::expired: return "expired (54)";
    }
    return "?";
}

using R = Rb01Result;

const std::vector<Case> kCases = {
    // Valid and expired cards.
    {"valid: card expires next year",              "0200", "0315", "2803", 2027, R::pass},
    {"expired: card expired last year",            "0200", "0315", "2603", 2027, R::expired},
    {"expired: card expired in 2000 (YY=00)",      "0200", "0315", "0001", 2027, R::expired},

    // Expiration-month boundaries.
    {"boundary: same month, mid month",            "0200", "0315", "2703", 2027, R::pass},
    {"boundary: same month, last day",             "0200", "0331", "2703", 2027, R::pass},
    {"boundary: first day of the month after",     "0200", "0401", "2703", 2027, R::expired},
    {"boundary: January after a December card",    "0200", "0110", "2612", 2027, R::expired},
    {"boundary: January with a January card",      "0200", "0110", "2701", 2027, R::pass},
    {"boundary: December with a December card",    "0200", "1231", "2712", 2027, R::pass},

    // Invalid dates: DE13.
    {"invalid DE13: month 13",                     "0200", "1301", "2812", 2027, R::format_error},
    {"invalid DE13: month 00",                     "0200", "0015", "2812", 2027, R::format_error},
    {"invalid DE13: day 32",                       "0200", "0132", "2812", 2027, R::format_error},
    {"invalid DE13: day 00",                       "0200", "0100", "2812", 2027, R::format_error},
    {"invalid DE13: 31 April",                     "0200", "0431", "2812", 2027, R::format_error},
    {"invalid DE13: 29 February, non-leap 2027",   "0200", "0229", "2812", 2027, R::format_error},
    {"valid DE13: 29 February, leap 2028",         "0200", "0229", "2812", 2028, R::pass},
    {"leap 2028: 29 February, February 2028 card", "0200", "0229", "2802", 2028, R::pass},
    {"leap 2028: 29 February, February 2027 card", "0200", "0229", "2702", 2028, R::expired},
    {"invalid DE13: not digits",                   "0200", "03A5", "2812", 2027, R::format_error},
    {"invalid DE13: wrong length",                 "0200", "315",  "2812", 2027, R::format_error},

    // Invalid dates: DE14.
    {"invalid DE14: month 13",                     "0200", "0315", "2713", 2027, R::format_error},
    {"invalid DE14: month 00",                     "0200", "0315", "2700", 2027, R::format_error},
    {"invalid DE14: not digits",                   "0200", "0315", "27AB", 2027, R::format_error},
    {"invalid DE14: wrong length",                 "0200", "0315", "273",  2027, R::format_error},
    {"invalid dates win over expiry",              "0200", "0431", "2001", 2027, R::format_error},

    // Missing DE13.
    {"missing DE13 with DE14",                     "0200", kAbsent, "2812", 2027, R::format_error},

    // Requests without DE14: existing behavior, RB-01 does not decide.
    {"no DE14: 0200",                              "0200", "0315", kAbsent, 2027, R::not_applicable},
    {"no DE14: 0100",                              "0100", "0315", kAbsent, 2027, R::not_applicable},
    {"no DE14 and no DE13: 0200",                  "0200", kAbsent, kAbsent, 2027, R::not_applicable},

    // Every applicable request type.
    {"applicable: 0100 expired",                   "0100", "0401", "2703", 2027, R::expired},
    {"applicable: 0101 repeat expired",            "0101", "0401", "2703", 2027, R::expired},
    {"applicable: 0200 expired",                   "0200", "0401", "2703", 2027, R::expired},
    {"applicable: 0201 repeat expired",            "0201", "0401", "2703", 2027, R::expired},
    {"applicable: 0100 valid",                     "0100", "0315", "2703", 2027, R::pass},
    {"applicable: 0201 invalid DE14",              "0201", "0315", "2713", 2027, R::format_error},

    // Exempt and out-of-scope messages, even with an expired card and invalid dates.
    {"exempt: 0110 authorization response",        "0110", "0401", "2703", 2027, R::not_applicable},
    {"exempt: 0210 financial response",            "0210", "0401", "2703", 2027, R::not_applicable},
    {"exempt: 0120 authorization advice",          "0120", "0401", "2703", 2027, R::not_applicable},
    {"exempt: 0220 financial advice",              "0220", "0401", "2703", 2027, R::not_applicable},
    {"exempt: 0400 reversal request",              "0400", "0401", "2703", 2027, R::not_applicable},
    {"exempt: 0420 reversal advice",               "0420", "0401", "2703", 2027, R::not_applicable},
    {"exempt: 0230 advice response",               "0230", "0431", "2713", 2027, R::not_applicable},
    {"out of scope: 0800 network management",      "0800", "0401", "2703", 2027, R::not_applicable},
    {"out of scope: 0102 (origin not acquirer)",   "0102", "0401", "2703", 2027, R::not_applicable},
};

bool check_response_codes() {
    const std::string pass = rb01_response_code(Rb01Result::pass);
    const std::string none = rb01_response_code(Rb01Result::not_applicable);
    const std::string format = rb01_response_code(Rb01Result::format_error);
    const std::string expired = rb01_response_code(Rb01Result::expired);
    return pass.empty() && none.empty() && format == "30" && expired == "54";
}

} // namespace

int main() {
    int failed = 0;
    for (const Case& c : kCases) {
        const Rb01Result actual = evaluate_rb01(message(c), c.receipt_year);
        const bool ok = actual == c.expected;
        if (!ok) ++failed;
        std::cout << (ok ? "PASS " : "FAIL ") << c.name;
        if (!ok) std::cout << ": expected " << name_of(c.expected) << ", got " << name_of(actual);
        std::cout << '\n';
    }
    const bool codes_ok = check_response_codes();
    if (!codes_ok) ++failed;
    std::cout << (codes_ok ? "PASS " : "FAIL ") << "response codes: pass and not_applicable -> \"\", "
              << "format_error -> 30, expired -> 54\n";

    const std::size_t total = kCases.size() + 1;
    std::cout << (total - static_cast<std::size_t>(failed)) << " of " << total << " RB-01 tests passed\n";
    return failed == 0 ? 0 : 1;
}
#pragma once

#include "iso8583_parser.hpp"

#include <functional>
#include <optional>
#include <string>

namespace payment_gateway {

// Result of looking a merchant up. Three outcomes, never two: a failed
// lookup is NOT "not registered".
enum class MerchantLookup {
    registered,       // a row was found
    not_registered,   // the query ran and found no row
    unavailable,      // the query could not run (database missing, locked, SQL error)
};

// The local decision for one request. A "forward" decision is not an
// approval: it only means the request may go on to the authorizer, which
// still makes the final decision.
struct Decision {
    enum class Action { forward, decline };
    Action action = Action::forward;
    std::string reason;          // stable, log-safe reason code, e.g. "amount_limit"
    std::string response_code;   // DE39 for a decline; empty when forwarded
};

// Does this MTI go through the local rules? Only 0100 and 0200 requests do;
// advices, reversals, network messages and all responses are not checked.
bool is_policy_request(const std::string& mti);

// Applies the local rules to a parsed 0100/0200 request, in this order; the
// first failure decides:
//   0. DE2, DE4 and DE42 present, DE4 twelve digits        else 30 format error
//   1. amount (DE4) strictly below 1,000,000 minor units   else 61
//   2. PAN (DE2): 12-19 digits and a valid Luhn checksum   else 14
//   3. merchant (DE42) registered                          else 03
//      merchant lookup unavailable: fail closed with        96 (never 03)
// `lookup_merchant` is only called when rules 0-2 pass. The function itself
// has no side effects: no logging, no database writes.
Decision evaluate_request(const ParsedMessage& request,
                          const std::function<MerchantLookup(const std::string&)>& lookup_merchant);

// Luhn (mod 10) checksum over a string of decimal digits. Returns false for
// any non-digit character. Length is NOT checked here (an empty string has a
// checksum of 0): see pan_well_formed().
bool luhn_valid(const std::string& pan);

// 12 to 19 decimal digits with a valid Luhn checksum.
bool pan_well_formed(const std::string& pan);

// Builds the gateway's own reply to a 0100/0200 request: 0110/0210 with the
// correlation fields copied from the request (STAN DE11, RRN DE37, and the
// usual echoed fields when present) and the given DE39. The PAN and any other
// sensitive field are never copied. Returns std::nullopt when the request has
// no usable STAN or RRN, because a reply the client cannot match would be a
// fabricated response.
std::optional<ParsedMessage> build_local_response(const ParsedMessage& request,
                                                  const std::string& response_code);

} // namespace payment_gateway

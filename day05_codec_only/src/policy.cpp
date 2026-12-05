#include "policy.hpp"

#include <array>
#include <cstdint>

namespace payment_gateway {

namespace {

// Data elements used by the rules.
constexpr std::size_t kDePan = 2;                // Primary Account Number  LLVAR n..19
constexpr std::size_t kDeAmount = 4;             // Amount, Transaction     n 12
constexpr std::size_t kDeStan = 11;              // STAN                    n 6
constexpr std::size_t kDeRrn = 37;               // RRN                     an 12
constexpr std::size_t kDeResponseCode = 39;      // Response Code           an 2
constexpr std::size_t kDeCardAcceptorId = 42;    // Merchant                ans 15

// Rule parameters.
constexpr std::int64_t kAmountLimitMinor = 1'000'000;   // 10,000.00: rejected, limit is exclusive
constexpr std::size_t kAmountDigits = 12;
constexpr std::size_t kMinPanDigits = 12;               // ISO/IEC 7812 card numbers: 12 to 19 digits
constexpr std::size_t kMaxPanDigits = 19;               // also the NIBSS DE2 maximum

// DE39 codes (NIBSS POS v1.16).
constexpr const char* kCodeFormatError = "30";
constexpr const char* kCodeExceedsLimit = "61";
constexpr const char* kCodeInvalidCard = "14";
constexpr const char* kCodeInvalidMerchant = "03";
constexpr const char* kCodeSystemMalfunction = "96";

// Fields copied from a request into a local reply: the ones an authorizer's
// reply normally echoes. DE2 (PAN), DE35 (Track 2), DE52 (PIN block), DE55
// (EMV data) and every other request field are deliberately absent.
constexpr std::array<std::size_t, 10> kEchoedFields{3, 4, 7, 11, 12, 13, 37, 41, 42, 49};

bool all_digits(const std::string& text) {
    if (text.empty()) return false;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

Decision decline(const char* reason, const char* code) {
    return Decision{Decision::Action::decline, reason, code};
}

} // namespace

bool is_policy_request(const std::string& mti) {
    return mti == "0100" || mti == "0200";
}

bool luhn_valid(const std::string& pan) {
    int sum = 0;
    bool double_it = false;   // the rightmost digit (check digit) is not doubled
    for (std::size_t i = pan.size(); i-- > 0;) {
        const char c = pan[i];
        if (c < '0' || c > '9') return false;
        int digit = c - '0';
        if (double_it) {
            digit *= 2;
            if (digit > 9) digit -= 9;   // same as adding the two digits of 10..18
        }
        sum += digit;
        double_it = !double_it;
    }
    return sum % 10 == 0;
}

bool pan_well_formed(const std::string& pan) {
    // Length first: an empty string would pass the checksum with a sum of 0.
    return pan.size() >= kMinPanDigits && pan.size() <= kMaxPanDigits && luhn_valid(pan);
}

Decision evaluate_request(const ParsedMessage& request,
                          const std::function<MerchantLookup(const std::string&)>& lookup_merchant) {
    // 0. The rules need these fields. A missing or malformed one is a format
    //    error (30), never a business decline: we could not apply the rules.
    if (!request.present[kDePan] || !request.present[kDeAmount] || !request.present[kDeCardAcceptorId]) {
        return decline("missing_field", kCodeFormatError);
    }
    const std::string& amount_text = request.fields[kDeAmount];
    if (amount_text.size() != kAmountDigits || !all_digits(amount_text)) {
        return decline("invalid_amount_format", kCodeFormatError);
    }

    // 1. Amount, as whole minor units: never floating point. Twelve digits are
    //    at most 999,999,999,999, which always fits in int64.
    std::int64_t amount = 0;
    for (const char c : amount_text) amount = amount * 10 + (c - '0');
    if (amount >= kAmountLimitMinor) {
        return decline("amount_limit", kCodeExceedsLimit);
    }

    // 2. Card number: digits, length and checksum. A pass only means the
    //    number is well formed, not that the account exists.
    if (!pan_well_formed(request.fields[kDePan])) {
        return decline("invalid_pan", kCodeInvalidCard);
    }

    // 3. Merchant. Only reached when rules 0-2 passed, so a rejected request
    //    never pays for a database lookup.
    switch (lookup_merchant(request.fields[kDeCardAcceptorId])) {
    case MerchantLookup::registered:
        return Decision{Decision::Action::forward, "passed", ""};
    case MerchantLookup::not_registered:
        return decline("merchant_not_registered", kCodeInvalidMerchant);
    case MerchantLookup::unavailable:
        // Fail closed: a merchant we could not verify is not forwarded. The
        // code says "technical failure" (96), never "invalid merchant" (03).
        return decline("merchant_check_unavailable", kCodeSystemMalfunction);
    }
    return decline("merchant_check_unavailable", kCodeSystemMalfunction);   // unreachable
}

std::optional<ParsedMessage> build_local_response(const ParsedMessage& request,
                                                  const std::string& response_code) {
    std::string mti;
    if (request.mti == "0100") mti = "0110";
    else if (request.mti == "0200") mti = "0210";
    else return std::nullopt;

    // Without a well-formed STAN and RRN the client could not match the reply
    // to its request: do not fabricate one.
    if (!request.present[kDeStan] || request.fields[kDeStan].size() != 6 ||
        !all_digits(request.fields[kDeStan]) ||
        !request.present[kDeRrn] || request.fields[kDeRrn].size() != 12) {
        return std::nullopt;
    }

    ParsedMessage response;
    response.mti = mti;
    for (const std::size_t de : kEchoedFields) {
        if (request.present[de]) {
            response.present[de] = true;
            response.fields[de] = request.fields[de];
        }
    }
    response.present[kDeResponseCode] = true;
    response.fields[kDeResponseCode] = response_code;
    return response;
}

} // namespace payment_gateway

#include "rb01.hpp"

#include <string>

namespace payment_gateway {
namespace {

constexpr int kDeLocalDate = 13;   // MMDD
constexpr int kDeExpiration = 14;  // YYMM

bool four_digits(const std::string& value) {
    if (value.size() != 4) return false;
    for (const char c : value) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

// Two decimal digits starting at `pos`; the caller has checked they are digits.
int two_digits(const std::string& value, std::size_t pos) {
    return (value[pos] - '0') * 10 + (value[pos + 1] - '0');
}

bool is_leap_year(int year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

int days_in_month(int month, int year) {
    switch (month) {
        case 2: return is_leap_year(year) ? 29 : 28;
        case 4: case 6: case 9: case 11: return 30;
        default: return 31;
    }
}

} // namespace

bool rb01_applies(const ParsedMessage& request) {
    const std::string& mti = request.mti;
    if (mti.size() != 4) return false;
    const bool version_1987 = mti[0] == '0';
    const bool transaction_class = mti[1] == '1' || mti[1] == '2';  // authorization, financial
    const bool request_function = mti[2] == '0';                    // not response or advice
    const bool client_origin = mti[3] == '0' || mti[3] == '1';      // acquirer or its repeat
    return version_1987 && transaction_class && request_function && client_origin &&
           request.present[kDeExpiration];
}

Rb01Result evaluate_rb01(const ParsedMessage& request, int receipt_year) {
    if (!rb01_applies(request)) return Rb01Result::not_applicable;

    // R1/R2: DE13 must be a real calendar date in the receipt year.
    if (!request.present[kDeLocalDate]) return Rb01Result::format_error;
    const std::string& mmdd = request.fields[kDeLocalDate];
    if (!four_digits(mmdd)) return Rb01Result::format_error;
    const int tx_month = two_digits(mmdd, 0);
    const int tx_day = two_digits(mmdd, 2);
    if (tx_month < 1 || tx_month > 12) return Rb01Result::format_error;
    if (tx_day < 1 || tx_day > days_in_month(tx_month, receipt_year)) return Rb01Result::format_error;

    // R1/R2: DE14 is YYMM, years 2000-2099, months 01-12.
    const std::string& yymm = request.fields[kDeExpiration];
    if (!four_digits(yymm)) return Rb01Result::format_error;
    const int exp_year = 2000 + two_digits(yymm, 0);
    const int exp_month = two_digits(yymm, 2);
    if (exp_month < 1 || exp_month > 12) return Rb01Result::format_error;

    // R3: valid through the last day of the expiration month, so compare months only.
    const int tx_index = receipt_year * 12 + (tx_month - 1);
    const int exp_index = exp_year * 12 + (exp_month - 1);
    return tx_index > exp_index ? Rb01Result::expired : Rb01Result::pass;
}

const char* rb01_response_code(Rb01Result result) {
    switch (result) {
        case Rb01Result::format_error: return "30";
        case Rb01Result::expired: return "54";
        case Rb01Result::not_applicable:
        case Rb01Result::pass: break;
    }
    return "";
}

} // namespace payment_gateway
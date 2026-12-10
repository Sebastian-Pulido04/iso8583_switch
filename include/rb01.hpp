#pragma once
// RB-01 card expiration validation (fictional acquiring bank bulletin for this lab).
// Pure functions: no clock, no I/O. The caller supplies the UTC year at receipt,
// so the result depends only on the arguments and tests can use a fixed year.
#include "iso8583_parser.hpp"

namespace payment_gateway {

enum class Rb01Result {
    not_applicable,  // not an in-scope request, or no DE14: existing behavior applies
    pass,            // valid dates, card not expired: existing processing continues
    format_error,    // DE13 missing or not a real date, or DE14 not a valid YYMM -> DE39 30
    expired          // transaction month after the expiration month -> DE39 54
};

// True for a version-0 request of class 1 (authorization) or 2 (financial),
// function 0 (request), origin 0 or 1 (acquirer, acquirer repeat), that carries DE14:
// 0100, 0101, 0200 and 0201. Responses, advice, reversals and network messages are out.
bool rb01_applies(const ParsedMessage& request);

Rb01Result evaluate_rb01(const ParsedMessage& request, int receipt_year);

// DE39 for a result: "30", "54", or "" when RB-01 makes no decision.
const char* rb01_response_code(Rb01Result result);

} // namespace payment_gateway
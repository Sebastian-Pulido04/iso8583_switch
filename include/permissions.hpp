#pragma once

#include "database.hpp"
#include "iso8583_parser.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace payment_gateway {

// Transaction type identifier used by merchant_permissions:
// MTI (4 characters) + first 2 characters of DE3.
// Returns nullopt when the MTI is not 4 characters or DE3 is absent/too short.
std::optional<std::string> transaction_type_id(const ParsedMessage& request);

// Looks up (merchant_ref, transaction_type) in merchant_permissions on every call.
// Returns true if the row exists, false if it does not.
// Throws (DatabaseError or other std::exception) if the lookup itself fails,
// so the caller can fail closed with a system error instead of a business decline.
bool merchant_permitted(Database& db, std::string_view merchant_ref,
                        std::string_view transaction_type);

} // namespace payment_gateway
#include "permissions.hpp"

namespace payment_gateway {

std::optional<std::string> transaction_type_id(const ParsedMessage& request) {
    if(request.mti.size()!=4 || !request.present[3] || request.fields[3].size()<2)
        return std::nullopt;
    return request.mti+request.fields[3].substr(0,2);
}

bool merchant_permitted(Database& db, std::string_view merchant_ref,
                        std::string_view transaction_type) {
    // Read-only, parameterized, executed per transaction: no cache, no writes.
    auto stmt=db.prepare(
        "SELECT 1 FROM merchant_permissions "
        "WHERE merchant_ref=:merchant AND transaction_type=:type LIMIT 1");
    stmt.bind(":merchant",merchant_ref);
    stmt.bind(":type",transaction_type);
    return stmt.step();
}

} // namespace payment_gateway
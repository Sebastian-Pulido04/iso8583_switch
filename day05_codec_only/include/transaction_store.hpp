#pragma once

#include "database.hpp"
#include "financial_event.hpp"
#include "policy.hpp"

#include <chrono>
#include <optional>
#include <string>

namespace payment_gateway {

// What a store operation did. Used for safe logging.
enum class RecordResult {
    inserted,            // request forwarded: new PENDING row
    declined_locally,    // request rejected by the gateway: row is DECLINED
    duplicate_request,   // same operation already recorded, nothing written
    completed,           // response: the PENDING row now holds its outcome
    already_completed,   // response: row already has an outcome, left unchanged
    no_matching_request, // response: no recorded request to complete, nothing written
    ambiguous_match,     // response: several PENDING rows match, none was changed
};

const char* to_string(RecordResult result);

// Persistence for ONE gateway worker. It owns its own SQLite connection and
// prepared statements, so it must never be shared between threads. Several
// workers use several TransactionStore objects on the same database file.
class TransactionStore {
public:
    TransactionStore(const std::string& database_path, std::chrono::milliseconds busy_timeout);

    TransactionStore(const TransactionStore&) = delete;
    TransactionStore& operator=(const TransactionStore&) = delete;

    // Creates the tables (transactions, authorized_merchants), the index and
    // the supplied merchant list if missing, and switches the file to WAL
    // mode. Run once at gateway startup. Idempotent: existing rows are kept.
    static void initialize(const std::string& database_path, std::chrono::milliseconds busy_timeout);

    // Day 4 workflow. Request: insert a PENDING row unless the same operation
    // (STAN + RRN + transaction_date + operation) is already recorded.
    // Response: complete the matching PENDING row with its outcome, once.
    // Throws DatabaseError on a technical failure.
    RecordResult record(const FinancialEvent& event, std::chrono::system_clock::time_point now);

    // Day 5: the gateway rejected this request itself. Insert it directly as
    // DECLINED with `response_code` and completed_at, or move an existing
    // PENDING row of the same operation to DECLINED. An already completed
    // row is left unchanged. Throws DatabaseError on a technical failure.
    RecordResult record_local_decline(const FinancialEvent& request, const std::string& response_code,
                                      std::chrono::system_clock::time_point now);

    // Day 5: is this exact 15-character DE42 in authorized_merchants? Never
    // throws: any database problem is reported as `unavailable`, never as
    // `not_registered`.
    MerchantLookup lookup_merchant(const std::string& merchant_id) noexcept;

private:
    RecordResult record_request(const FinancialEvent& event, const std::string& now);
    RecordResult record_response(const FinancialEvent& event, const std::string& now);
    void insert_row(const FinancialEvent& event, const char* status, const std::string* outcome,
                    const std::string& now);

    // Declaration order matters: members are constructed top to bottom and
    // destroyed bottom to top, so db_ exists before the statements prepared
    // from it and is closed only after all of them are finalized.
    Database db_;
    Statement find_operation_;
    Statement insert_;
    Statement find_pending_;
    Statement complete_;
    // Prepared on first use: a database without the merchant table must still
    // record the Day 4 workflow; only the merchant check is then unavailable.
    std::optional<Statement> find_merchant_;
};

} // namespace payment_gateway

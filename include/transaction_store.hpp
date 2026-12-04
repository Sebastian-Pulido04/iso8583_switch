#pragma once

#include "database.hpp"
#include "financial_event.hpp"

#include <chrono>
#include <optional>
#include <string>

namespace payment_gateway {

// The shared database file, from the ISO8583_DB_PATH environment variable.
// Read once and cached. Empty optional when the variable is unset or empty:
// the gateway then forwards traffic without persistence.
const std::optional<std::string>& database_path_from_environment();

// What record() did with one financial event. Used for safe logging.
enum class RecordResult {
    inserted,            // request: new PENDING row
    duplicate_request,   // request: same operation already recorded, nothing written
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
    explicit TransactionStore(const std::string& database_path);

    TransactionStore(const TransactionStore&) = delete;
    TransactionStore& operator=(const TransactionStore&) = delete;

    // Creates the transactions table and its index if missing, and switches
    // the file to WAL mode. Run once at gateway startup, not per worker.
    // Idempotent: existing rows are kept.
    static void initialize(const std::string& database_path);

    // Request: insert a PENDING row unless the same operation (STAN + RRN +
    // transaction_date + operation) is already recorded.
    // Response: complete the matching PENDING row with its outcome, once.
    // Throws DatabaseError on a technical failure (locked beyond the busy
    // timeout, I/O error, ...). The caller logs it and keeps forwarding.
    RecordResult record(const FinancialEvent& event, std::chrono::system_clock::time_point now);

private:
    RecordResult record_request(const FinancialEvent& event, const std::string& now);
    RecordResult record_response(const FinancialEvent& event, const std::string& now);

    // Declaration order matters: members are destroyed in REVERSE order, so
    // the statements below are finalized before db_ closes the connection.
    Database db_;
    Statement find_operation_;
    Statement insert_pending_;
    Statement find_pending_;
    Statement complete_;
};

} // namespace payment_gateway

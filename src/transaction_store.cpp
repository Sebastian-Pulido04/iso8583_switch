#include "transaction_store.hpp"

#include <cstdlib>

namespace payment_gateway {

const std::optional<std::string>& database_path_from_environment() {
    // A function-local static is initialized exactly once, even when several
    // worker threads call this at the same time (guaranteed since C++11).
    static const std::optional<std::string> path = []() -> std::optional<std::string> {
        const char* value = std::getenv("ISO8583_DB_PATH");
        if (value == nullptr || *value == '\0') return std::nullopt;
        return std::string(value);
    }();
    return path;
}

namespace {

// Same content as schema.sql. The gateway may run from any directory, so it
// does not read that file at runtime. Keep both in sync.
constexpr const char* kSchema = R"SQL(
CREATE TABLE IF NOT EXISTS transactions (
    id INTEGER PRIMARY KEY,
    stan TEXT NOT NULL,
    rrn TEXT NOT NULL,
    transaction_date TEXT NOT NULL,
    cardholder_ref TEXT,
    merchant_ref TEXT,
    operation TEXT NOT NULL,
    amount_minor INTEGER,
    currency TEXT,
    status TEXT NOT NULL DEFAULT 'PENDING',
    outcome_code TEXT,
    created_at TEXT NOT NULL,
    completed_at TEXT
);
CREATE INDEX IF NOT EXISTS idx_transactions_correlation
    ON transactions(stan, rrn, transaction_date);
)SQL";

// One business operation = STAN + RRN + transaction_date + operation. The
// operation keeps a reversal (0420) apart from the purchase it reverses,
// even if both carry the same STAN and RRN.
constexpr const char* kFindOperation =
    "SELECT id FROM transactions "
    "WHERE stan = :stan AND rrn = :rrn AND transaction_date = :day AND operation = :operation "
    "LIMIT 1";

constexpr const char* kInsertPending =
    "INSERT INTO transactions "
    "(stan, rrn, transaction_date, cardholder_ref, merchant_ref, operation, "
    " amount_minor, currency, status, outcome_code, created_at, completed_at) "
    "VALUES (:stan, :rrn, :day, NULL, :merchant, :operation, "
    "        :amount, :currency, 'PENDING', NULL, :created_at, NULL)";

// LIMIT 2: enough to tell "exactly one" from "more than one".
constexpr const char* kFindPending =
    "SELECT id FROM transactions "
    "WHERE stan = :stan AND rrn = :rrn AND transaction_date = :day AND operation = :operation "
    "AND status = 'PENDING' "
    "ORDER BY id LIMIT 2";

// `AND status = 'PENDING'` makes completion happen at most once: if the row
// was already completed, nothing changes and changes() reports 0.
constexpr const char* kComplete =
    "UPDATE transactions "
    "SET status = :status, outcome_code = :outcome, completed_at = :completed_at "
    "WHERE id = :id AND status = 'PENDING'";

// DE39 "00" is the only approval code; any other received code is a decline.
constexpr const char* kApprovedCode = "00";

// Resets a reused statement when leaving a scope, even after an exception, so
// it never keeps old values or an open read on the database.
class ResetOnExit {
public:
    explicit ResetOnExit(Statement& statement) : statement_(statement) {}
    ~ResetOnExit() noexcept {
        try { statement_.reset(); } catch (...) {}   // a destructor must not throw
    }
    ResetOnExit(const ResetOnExit&) = delete;
    ResetOnExit& operator=(const ResetOnExit&) = delete;
private:
    Statement& statement_;
};

void bind_key(Statement& statement, const FinancialEvent& event) {
    statement.bind(":stan", event.stan);
    statement.bind(":rrn", event.rrn);
    statement.bind(":day", event.transaction_date);
    statement.bind(":operation", event.operation);
}

} // namespace

const char* to_string(RecordResult result) {
    switch (result) {
    case RecordResult::inserted:            return "inserted PENDING";
    case RecordResult::duplicate_request:   return "duplicate request ignored";
    case RecordResult::completed:           return "completed";
    case RecordResult::already_completed:   return "duplicate response ignored (already completed)";
    case RecordResult::no_matching_request: return "response without a recorded request";
    case RecordResult::ambiguous_match:     return "ambiguous match, nothing updated";
    }
    return "unknown";
}

TransactionStore::TransactionStore(const std::string& database_path)
    : db_(database_path),
      find_operation_(db_.prepare(kFindOperation)),
      insert_pending_(db_.prepare(kInsertPending)),
      find_pending_(db_.prepare(kFindPending)),
      complete_(db_.prepare(kComplete)) {}

void TransactionStore::initialize(const std::string& database_path) {
    Database db(database_path);
    // WAL is a property of the database FILE, so it is set once here rather
    // than by every worker connection.
    db.execute_trusted("PRAGMA journal_mode = WAL");
    db.execute_trusted(kSchema);
}

RecordResult TransactionStore::record(const FinancialEvent& event,
                                      std::chrono::system_clock::time_point now) {
    const std::string timestamp = utc_timestamp(now);
    return event.role == MessageRole::request ? record_request(event, timestamp)
                                              : record_response(event, timestamp);
}

RecordResult TransactionStore::record_request(const FinancialEvent& event, const std::string& now) {
    // BEGIN IMMEDIATE: "is it recorded already?" and "insert it" run as one
    // unit. Without it, two workers receiving the same duplicate at the same
    // time could both see "not recorded" and insert two rows.
    auto transaction = db_.begin_transaction();
    {
        ResetOnExit reset(find_operation_);
        bind_key(find_operation_, event);
        if (find_operation_.step()) {
            return RecordResult::duplicate_request;   // destructor rolls back: nothing changed
        }
    }
    {
        ResetOnExit reset(insert_pending_);
        insert_pending_.bind(":stan", event.stan);
        insert_pending_.bind(":rrn", event.rrn);
        insert_pending_.bind(":day", event.transaction_date);
        insert_pending_.bind(":operation", event.operation);
        insert_pending_.bind(":created_at", now);
        // Optional business data: an unbound parameter is NULL (reset()
        // clears every binding), so only present values are bound.
        if (event.merchant_ref) insert_pending_.bind(":merchant", *event.merchant_ref);
        if (event.amount_minor) insert_pending_.bind(":amount", *event.amount_minor);
        if (event.currency) insert_pending_.bind(":currency", *event.currency);
        insert_pending_.step();
    }
    transaction.commit();
    return RecordResult::inserted;
}

RecordResult TransactionStore::record_response(const FinancialEvent& event, const std::string& now) {
    auto transaction = db_.begin_transaction();

    std::int64_t id = 0;
    int pending = 0;
    {
        ResetOnExit reset(find_pending_);
        bind_key(find_pending_, event);
        while (find_pending_.step()) {
            if (pending == 0) id = find_pending_.column_int64(0);
            ++pending;
        }
    }

    if (pending > 1) {
        // Should not happen, since requests are de-duplicated, but a database
        // filled by other tools might contain it. Guessing could complete the
        // wrong transaction, so nothing is changed.
        return RecordResult::ambiguous_match;
    }
    if (pending == 0) {
        // Either the response is a duplicate (row already completed) or its
        // request was never recorded. Never insert a row for a response.
        ResetOnExit reset(find_operation_);
        bind_key(find_operation_, event);
        return find_operation_.step() ? RecordResult::already_completed
                                      : RecordResult::no_matching_request;
    }

    {
        ResetOnExit reset(complete_);
        const bool approved = event.outcome_code == kApprovedCode;
        complete_.bind(":status", approved ? "APPROVED" : "DECLINED");
        complete_.bind(":outcome", event.outcome_code);
        complete_.bind(":completed_at", now);
        complete_.bind(":id", id);
        complete_.step();
    }
    // Verify that exactly the one intended row was updated.
    if (db_.changes() != 1) {
        return RecordResult::already_completed;   // rolled back by the destructor
    }
    transaction.commit();
    return RecordResult::completed;
}

} // namespace payment_gateway

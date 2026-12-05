#include "transaction_store.hpp"

namespace payment_gateway {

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

CREATE TABLE IF NOT EXISTS authorized_merchants (
    merchant_ref TEXT PRIMARY KEY
);

INSERT OR IGNORE INTO authorized_merchants(merchant_ref) VALUES
    ('MERCHANT0000001'),
    ('MERCHANT0000002'),
    ('MERCHANT0000003'),
    ('MERCHANT0000004'),
    ('MERCHANT0000005'),
    ('MERCHANT0000006'),
    ('MERCHANT0000007'),
    ('MERCHANT0000008'),
    ('MERCHANT0000009'),
    ('MERCHANT0000010');
)SQL";

// One business operation = STAN + RRN + transaction_date + operation. The
// operation keeps a reversal (0420) apart from the purchase it reverses,
// even if both carry the same STAN and RRN.
constexpr const char* kFindOperation =
    "SELECT id, status FROM transactions "
    "WHERE stan = :stan AND rrn = :rrn AND transaction_date = :day AND operation = :operation "
    "ORDER BY id LIMIT 1";

// One INSERT for both cases: a forwarded request (PENDING, no outcome yet)
// and a local decline (DECLINED, outcome and completion time known now).
// Unbound parameters are NULL.
constexpr const char* kInsert =
    "INSERT INTO transactions "
    "(stan, rrn, transaction_date, cardholder_ref, merchant_ref, operation, "
    " amount_minor, currency, status, outcome_code, created_at, completed_at) "
    "VALUES (:stan, :rrn, :day, NULL, :merchant, :operation, "
    "        :amount, :currency, :status, :outcome, :created_at, :completed_at)";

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

// Exact match on the fixed-width, 15-character DE42.
constexpr const char* kFindMerchant =
    "SELECT 1 FROM authorized_merchants WHERE merchant_ref = :merchant LIMIT 1";

constexpr const char* kApprovedCode = "00";   // the only approval code; any other is a decline

// Resets a reused statement when leaving a scope, even after an exception, so
// it never keeps old values or an open read on the database. The supplied
// wrapper's reset() rethrows the previous step()'s error, hence the catch.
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

// Opens a connection with the configured busy timeout. The supplied wrapper
// sets a fixed 400 ms; PRAGMA busy_timeout replaces it for this connection.
// The value is a validated integer from the configuration, never message data.
void apply_busy_timeout(Database& db, std::chrono::milliseconds busy_timeout) {
    db.execute_trusted("PRAGMA busy_timeout = " + std::to_string(busy_timeout.count()));
}

} // namespace

const char* to_string(RecordResult result) {
    switch (result) {
    case RecordResult::inserted:            return "inserted PENDING";
    case RecordResult::declined_locally:    return "recorded DECLINED";
    case RecordResult::duplicate_request:   return "duplicate request ignored";
    case RecordResult::completed:           return "completed";
    case RecordResult::already_completed:   return "duplicate response ignored (already completed)";
    case RecordResult::no_matching_request: return "response without a recorded request";
    case RecordResult::ambiguous_match:     return "ambiguous match, nothing updated";
    }
    return "unknown";
}

TransactionStore::TransactionStore(const std::string& database_path, std::chrono::milliseconds busy_timeout)
    : db_(database_path),
      find_operation_(db_.prepare(kFindOperation)),
      insert_(db_.prepare(kInsert)),
      find_pending_(db_.prepare(kFindPending)),
      complete_(db_.prepare(kComplete)) {
    apply_busy_timeout(db_, busy_timeout);
}

void TransactionStore::initialize(const std::string& database_path, std::chrono::milliseconds busy_timeout) {
    Database db(database_path);
    apply_busy_timeout(db, busy_timeout);
    // WAL is a property of the database FILE: set once here, not per worker.
    db.execute_trusted("PRAGMA journal_mode = WAL");
    db.execute_trusted(kSchema);
}

MerchantLookup TransactionStore::lookup_merchant(const std::string& merchant_id) noexcept {
    try {
        if (!find_merchant_) {
            find_merchant_.emplace(db_.prepare(kFindMerchant));   // fails if the table is missing
        }
        ResetOnExit reset(*find_merchant_);
        find_merchant_->bind(":merchant", merchant_id);
        // step(): true = a row (registered), false = SQLITE_DONE with no row
        // (not registered). Any error throws and is caught below.
        return find_merchant_->step() ? MerchantLookup::registered : MerchantLookup::not_registered;
    } catch (...) {
        // Locked beyond the busy timeout, table missing, I/O error...: we
        // could not check. This is NOT evidence that the merchant is unknown.
        return MerchantLookup::unavailable;
    }
}

RecordResult TransactionStore::record(const FinancialEvent& event, std::chrono::system_clock::time_point now) {
    const std::string timestamp = utc_timestamp(now);
    return event.role == MessageRole::request ? record_request(event, timestamp)
                                              : record_response(event, timestamp);
}

void TransactionStore::insert_row(const FinancialEvent& event, const char* status, const std::string* outcome,
                                  const std::string& now) {
    ResetOnExit reset(insert_);
    insert_.bind(":stan", event.stan);
    insert_.bind(":rrn", event.rrn);
    insert_.bind(":day", event.transaction_date);
    insert_.bind(":operation", event.operation);
    insert_.bind(":status", status);
    insert_.bind(":created_at", now);
    // Optional values: an unbound parameter is NULL (reset() clears every
    // binding), so only the values we have are bound.
    if (event.merchant_ref) insert_.bind(":merchant", *event.merchant_ref);
    if (event.amount_minor) insert_.bind(":amount", *event.amount_minor);
    if (event.currency) insert_.bind(":currency", *event.currency);
    if (outcome != nullptr) {
        insert_.bind(":outcome", *outcome);
        insert_.bind(":completed_at", now);
    }
    insert_.step();
}

RecordResult TransactionStore::record_request(const FinancialEvent& event, const std::string& now) {
    // BEGIN IMMEDIATE: "is it recorded already?" and "insert it" run as one
    // unit, so two workers receiving the same duplicate cannot both insert.
    auto transaction = db_.begin_transaction();
    {
        ResetOnExit reset(find_operation_);
        bind_key(find_operation_, event);
        if (find_operation_.step()) {
            return RecordResult::duplicate_request;   // destructor rolls back: nothing changed
        }
    }
    insert_row(event, "PENDING", nullptr, now);
    transaction.commit();
    return RecordResult::inserted;
}

RecordResult TransactionStore::record_local_decline(const FinancialEvent& request, const std::string& response_code,
                                                    std::chrono::system_clock::time_point now) {
    const std::string timestamp = utc_timestamp(now);
    auto transaction = db_.begin_transaction();

    std::optional<std::int64_t> existing_id;
    std::string existing_status;
    {
        ResetOnExit reset(find_operation_);
        bind_key(find_operation_, request);
        if (find_operation_.step()) {
            existing_id = find_operation_.column_int64(0);
            existing_status = find_operation_.column_text(1);
        }
    }

    if (!existing_id) {
        // Normal case: first time this operation is seen. One row, already final.
        insert_row(request, "DECLINED", &response_code, timestamp);
        transaction.commit();
        return RecordResult::declined_locally;
    }
    if (existing_status != "PENDING") {
        // A duplicate of an operation that already has an outcome: keep it.
        return RecordResult::duplicate_request;
    }

    // "Create OR UPDATE the corresponding record": an earlier attempt of this
    // operation was left PENDING (e.g. forwarded and never answered); the
    // gateway's own decision now completes it.
    {
        ResetOnExit reset(complete_);
        complete_.bind(":status", "DECLINED");
        complete_.bind(":outcome", response_code);
        complete_.bind(":completed_at", timestamp);
        complete_.bind(":id", *existing_id);
        complete_.step();
    }
    if (db_.changes() != 1) {
        return RecordResult::already_completed;   // rolled back by the destructor
    }
    transaction.commit();
    return RecordResult::declined_locally;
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
        // Should not happen, since requests are de-duplicated, but guessing
        // could complete the wrong transaction, so nothing is changed.
        return RecordResult::ambiguous_match;
    }
    if (pending == 0) {
        // Either a duplicate response (row already completed) or a response
        // whose request was never recorded. Never insert a row for a response.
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
    if (db_.changes() != 1) {
        return RecordResult::already_completed;   // rolled back by the destructor
    }
    transaction.commit();
    return RecordResult::completed;
}

} // namespace payment_gateway

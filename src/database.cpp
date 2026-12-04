#include "database.hpp"

#include <cctype>
#include <climits>
#include <utility>

namespace payment_gateway {

namespace {

// How long a connection waits for another writer to release the database
// before failing with SQLITE_BUSY. Bounded so that a locked database can
// never stall the network indefinitely.
constexpr int kBusyTimeoutMs = 5000;

// Error text for the connection's most recent failure. sqlite3_errmsg() never
// contains bound parameter values, so it is safe to log.
std::string error_text(sqlite3* db, const char* context) {
    const char* detail = db != nullptr ? sqlite3_errmsg(db) : "out of memory";
    return std::string(context) + ": " + detail;
}

// Same, for errors reported through a statement: the error message lives in
// the statement's connection.
std::string error_text(sqlite3_stmt* statement, const char* context) {
    return error_text(sqlite3_db_handle(statement), context);
}

// Rolls back the open transaction of `db`, if there is one, ignoring errors.
// Used where an exception is not allowed (destructors, move assignment).
// sqlite3_get_autocommit() is non-zero when NO transaction is open: SQLite
// itself may already have rolled back after some errors (I/O, disk full), and
// a second ROLLBACK would only fail with "no transaction is active".
void rollback_quietly(sqlite3* db) noexcept {
    if (db != nullptr && sqlite3_get_autocommit(db) == 0) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
}

// A moved-from Statement owns nothing. Using it is a programming error that
// is reported clearly instead of passing a null pointer to SQLite.
void require_statement(sqlite3_stmt* statement) {
    if (statement == nullptr) {
        throw DatabaseError("statement is empty (moved-from or never prepared)");
    }
}

} // namespace

Database::Database(const std::string& filename) {
    // An empty name would silently open a private temporary database instead
    // of the shared file, so it is rejected.
    if (filename.empty()) {
        throw DatabaseError("database path is empty");
    }

    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(filename.c_str(), &db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK) {
        // Even a failed open usually allocates a handle (to report the error),
        // and that handle must still be closed.
        const std::string message = error_text(db, "cannot open database");
        sqlite3_close(db);   // sqlite3_close(nullptr) is a harmless no-op
        throw DatabaseError(message);
    }
    db_ = db;

    // A constructor that throws never runs the destructor, so from here on any
    // failure must close the connection itself before rethrowing.
    try {
        if (sqlite3_busy_timeout(db_, kBusyTimeoutMs) != SQLITE_OK) {
            throw DatabaseError(error_text(db_, "cannot set busy timeout"));
        }
        // Foreign key enforcement is per connection and off by default.
        execute_trusted("PRAGMA foreign_keys = ON");
    } catch (...) {
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}

Database::~Database() noexcept {
    // sqlite3_close() refuses to close (SQLITE_BUSY) while any statement of
    // this connection is still unfinalized, and a destructor cannot report
    // that. sqlite3_close_v2() instead closes as soon as the last statement is
    // finalized, so the connection is never leaked even after a misuse.
    // Statements must still be destroyed before their Database.
    if (db_ != nullptr) {
        sqlite3_close_v2(db_);
        db_ = nullptr;
    }
}

Statement Database::prepare(const std::string& sql) {
    if (sql.size() >= static_cast<std::size_t>(INT_MAX)) {
        throw DatabaseError("SQL text is too long");
    }

    sqlite3_stmt* statement = nullptr;
    const char* tail = nullptr;
    const int rc = sqlite3_prepare_v2(db_, sql.c_str(), static_cast<int>(sql.size()),
                                      &statement, &tail);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(statement);   // no-op for nullptr
        throw DatabaseError(error_text(db_, "cannot prepare statement"));
    }
    if (statement == nullptr) {
        // Only whitespace or comments: SQLite compiles nothing.
        throw DatabaseError("cannot prepare statement: no SQL statement");
    }

    // sqlite3_prepare_v2() compiles only the FIRST statement and points `tail`
    // at the rest. Anything after it, other than whitespace, is rejected so a
    // single prepare() can never hide a second statement.
    for (const char* p = tail; p != nullptr && *p != '\0'; ++p) {
        if (!std::isspace(static_cast<unsigned char>(*p))) {
            sqlite3_finalize(statement);
            throw DatabaseError("cannot prepare statement: more than one SQL statement");
        }
    }
    return Statement(statement);
}

void Database::execute_trusted(const std::string& sql) {
    // For fixed, application-controlled SQL only (schema, PRAGMA, BEGIN,
    // COMMIT, ROLLBACK). Never pass text that contains received data.
    char* error = nullptr;
    const int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error);
    if (rc != SQLITE_OK) {
        std::string message = "cannot execute SQL: ";
        message += error != nullptr ? error : sqlite3_errmsg(db_);
        sqlite3_free(error);   // sqlite3_exec() allocated it; no-op for nullptr
        throw DatabaseError(message);
    }
}
Transaction Database::begin_transaction() {
    // IMMEDIATE takes the write lock now, at BEGIN, instead of at the first
    // write. If another connection is writing, this waits up to the busy
    // timeout and then fails here, before anything has been read or changed.
    // Only one connection at a time can be past this point, so a
    // read-then-write inside the transaction cannot be interleaved with
    // another writer (no lost update).
    execute_trusted("BEGIN IMMEDIATE");
    // The guard is created only after BEGIN succeeded: it owns an open
    // transaction and rolls it back unless commit() succeeds.
    return Transaction(*this);
}
std::int64_t Database::last_insert_id() const {
    // Rowid of the most recent successful INSERT on THIS connection. Other
    // workers' inserts do not affect it, because each has its own connection.
    return static_cast<std::int64_t>(sqlite3_last_insert_rowid(db_));
}
int Database::changes() const {
    // Rows changed by the most recent INSERT, UPDATE or DELETE on this connection.
    return sqlite3_changes(db_);
}

namespace {

// Bind positions are 1-based and must exist in the prepared SQL.
void check_bind_index(sqlite3_stmt* statement, int index) {
    require_statement(statement);
    const int count = sqlite3_bind_parameter_count(statement);
    if (index < 1 || index > count) {
        throw DatabaseError("bind position " + std::to_string(index) +
                            " is out of range (statement has " + std::to_string(count) +
                            " parameters; positions start at 1)");
    }
}

// Result columns are 0-based, and only exist while a row is available
// (after step() returned true).
void check_column(sqlite3_stmt* statement, int column) {
    require_statement(statement);
    const int available = sqlite3_data_count(statement);
    if (available == 0) {
        throw DatabaseError("no result row is available (call step() first)");
    }
    if (column < 0 || column >= available) {
        throw DatabaseError("result column " + std::to_string(column) +
                            " is out of range (row has " + std::to_string(available) +
                            " columns; columns start at 0)");
    }
}

// Position of a named placeholder such as ":stan". Unknown names are an error
// instead of a silent no-op, so a typo can never leave a value unbound.
int named_index(sqlite3_stmt* statement, std::string_view name) {
    require_statement(statement);
    const std::string key(name);   // the SQLite API needs a NUL-terminated name
    const int index = sqlite3_bind_parameter_index(statement, key.c_str());
    if (index == 0) {
        throw DatabaseError("unknown SQL parameter name '" + key + "'");
    }
    return index;
}

} // namespace

Statement::Statement(sqlite3_stmt* statement) noexcept : statement_(statement) {}

Statement::~Statement() noexcept {
    // Releases the compiled statement and any read lock it still holds.
    // sqlite3_finalize(nullptr) is a harmless no-op (moved-from object).
    sqlite3_finalize(statement_);
}

Statement::Statement(Statement&& other) noexcept : statement_(other.statement_) {
    other.statement_ = nullptr;
}

Statement& Statement::operator=(Statement&& other) noexcept {
    if (this != &other) {
        // Release the statement we own now, or it would leak when overwritten.
        sqlite3_finalize(statement_);
        statement_ = other.statement_;
        other.statement_ = nullptr;   // exactly one owner: no double finalize
    }
    return *this;
}

void Statement::bind(int index, std::int64_t value) {
    check_bind_index(statement_, index);
    if (sqlite3_bind_int64(statement_, index, static_cast<sqlite3_int64>(value)) != SQLITE_OK) {
        throw DatabaseError(error_text(statement_, "cannot bind integer"));
    }
}

void Statement::bind(int index, std::string_view value) {
    check_bind_index(statement_, index);
    if (value.size() > static_cast<std::size_t>(INT_MAX)) {
        throw DatabaseError("cannot bind text: value is too long");
    }
    // A string_view is not NUL-terminated, so the exact byte length is passed
    // (never -1). A default-constructed or empty view may have data() ==
    // nullptr, which SQLite would store as NULL; "" keeps it an empty string.
    // SQLITE_TRANSIENT makes SQLite copy the bytes now, so the caller's
    // buffer may be destroyed before step() runs.
    const char* data = value.data() != nullptr ? value.data() : "";
    if (sqlite3_bind_text(statement_, index, data, static_cast<int>(value.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK) {
        throw DatabaseError(error_text(statement_, "cannot bind text"));
    }
}

void Statement::bind_null(int index) {
    check_bind_index(statement_, index);
    if (sqlite3_bind_null(statement_, index) != SQLITE_OK) {
        throw DatabaseError(error_text(statement_, "cannot bind NULL"));
    }
}

void Statement::bind(std::string_view name, std::int64_t value) {
    bind(named_index(statement_, name), value);
}

void Statement::bind(std::string_view name, std::string_view value) {
    bind(named_index(statement_, name), value);
}

bool Statement::step() {
    require_statement(statement_);
    const int rc = sqlite3_step(statement_);
    if (rc == SQLITE_ROW) return true;    // a result row is ready to read
    if (rc == SQLITE_DONE) return false;  // finished (also success for INSERT/UPDATE)
    // SQLITE_BUSY after the busy timeout, SQLITE_CONSTRAINT, I/O errors, ...
    throw DatabaseError(error_text(statement_, "cannot execute statement"));
}

std::int64_t Statement::column_int64(int column) const {
    check_column(statement_, column);
    return static_cast<std::int64_t>(sqlite3_column_int64(statement_, column));
}

std::string Statement::column_text(int column) const {
    check_column(statement_, column);
    // The pointer is owned by SQLite and is only valid until the next step(),
    // reset() or finalize, so the bytes are copied into a std::string now.
    // column_bytes() gives the exact length, even if the text contains NUL.
    // A NULL column returns nullptr; check column_is_null() to tell NULL
    // apart from an empty string.
    const unsigned char* text = sqlite3_column_text(statement_, column);
    const int length = sqlite3_column_bytes(statement_, column);
    if (text == nullptr || length <= 0) {
        return std::string();
    }
    return std::string(reinterpret_cast<const char*>(text), static_cast<std::size_t>(length));
}

bool Statement::column_is_null(int column) const {
    check_column(statement_, column);
    return sqlite3_column_type(statement_, column) == SQLITE_NULL;
}

void Statement::reset() {
    require_statement(statement_);
    // sqlite3_reset() always rewinds the statement. Its return code only
    // repeats the error of the previous step(), which step() already reported
    // as an exception, so it is not reported a second time here.
    sqlite3_reset(statement_);
    // reset() keeps the old values; clear them so a reused statement can
    // never run with a value left over from the previous message.
    if (sqlite3_clear_bindings(statement_) != SQLITE_OK) {
        throw DatabaseError(error_text(statement_, "cannot clear bindings"));
    }
}

Transaction::Transaction(Database& database) : database_(&database), active_(true) {}

Transaction::~Transaction() noexcept {
    // Reached without a successful commit(): an early return, an exception or
    // a failed COMMIT. Undo everything since BEGIN, so the database never
    // keeps half of an operation. A destructor must not throw, so errors are
    // ignored; the database library has no logger, and the caller already
    // reports the exception that brought us here.
    if (active_ && database_ != nullptr) {
        rollback_quietly(database_->db_);
    }
}

Transaction::Transaction(Transaction&& other) noexcept
    : database_(other.database_), active_(other.active_) {
    other.database_ = nullptr; other.active_ = false;
}

Transaction& Transaction::operator=(Transaction&& other) noexcept {
    if (this != &other) {
        // Our own open transaction would otherwise be forgotten while still
        // holding the write lock: roll it back before taking the other one.
        if (active_ && database_ != nullptr) {
            rollback_quietly(database_->db_);
        }
        database_ = other.database_; active_ = other.active_;
        other.database_ = nullptr; other.active_ = false;
    }
    return *this;
}

void Transaction::commit() {
    if (!active_ || database_ == nullptr) {
        throw DatabaseError("cannot commit: no active transaction");
    }
    // If COMMIT fails, the exception leaves active_ == true, so the destructor
    // still rolls the transaction back.
    database_->execute_trusted("COMMIT");
    active_ = false;
}

void Transaction::rollback() {
    if (!active_ || database_ == nullptr) {
        throw DatabaseError("cannot roll back: no active transaction");
    }
    if (sqlite3_get_autocommit(database_->db_) == 0) {
        database_->execute_trusted("ROLLBACK");
    }
    // Otherwise SQLite already rolled back on its own after an error: the
    // goal (nothing from this transaction is kept) is reached either way.
    active_ = false;
}

} // namespace payment_gateway

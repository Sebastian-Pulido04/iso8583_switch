# ISO 8583 Transaction Persistence (Week 10, Day 4)

The Day 3 TCP gateway and NIBSS parser, extended to record financial
transaction attempts and their outcomes in a SQLite database.

Each financial request creates one business record with status `PENDING`; the
matching response updates that same record with the authorizer's outcome.
Requests and responses are correlated by STAN (DE11), RRN (DE37) and
transaction date (from DE13), never by TCP connection.

The gateway is still a transparent, bidirectional proxy: it never modifies,
rejects or generates ISO 8583 messages. Persistence is best effort: if the
database fails, the original bytes are forwarded anyway.

## Repository layout

```
.
├── CMakeLists.txt                build (adds the persistence library)
├── README.md
├── TEST_STATUS.txt               current test status
├── schema.sql                    transactions table + correlation index (starter)
├── include/
│   ├── database.hpp              RAII SQLite wrapper interface (starter, unchanged)
│   ├── financial_event.hpp       NEW: ISO message -> business event mapping
│   ├── transaction_store.hpp     NEW: per-worker persistence (SQL)
│   ├── session.hpp               worker session (adds its database store)
│   └── gateway.hpp, iso8583_parser.hpp, logger.hpp   (starter, unchanged)
├── src/
│   ├── database.cpp              the SQLite wrapper (Tasks 1 and 2)
│   ├── financial_event.cpp       NEW (Task 3)
│   ├── transaction_store.cpp     NEW (Tasks 2 and 4)
│   ├── session.cpp               gateway integration (Task 5)
│   ├── main.cpp                  database initialization at startup
│   └── gateway.cpp, iso8583_parser.cpp, logger.cpp   (starter, unchanged)
├── tools/
│   ├── init_database.py          creates an empty database (starter)
│   └── run_public_tests.sh       builds and runs every public suite (starter)
└── tests/
    ├── test_parser.cpp                   Day 3 parser regression (starter)
    ├── test_gateway_integration.py       Day 3 TCP regression (starter)
    └── public/test_persistence.py        Day 4 public acceptance tests (starter)
```

## Dependencies

- Linux
- CMake 3.16 or newer
- A C++17 compiler (`g++` 7 or newer, or `clang++` 5 or newer)
- SQLite 3 development files (Ubuntu/Debian: `libsqlite3-dev`)
- Boost headers, for Boost.Asio (Ubuntu/Debian: `libboost-dev`)
- Python 3.9 or newer, for the database tool and the tests (standard library only)

```sh
sudo apt install build-essential cmake libsqlite3-dev libboost-dev python3
```

Tested with CMake 3.28.3, g++ 13.3.0, SQLite 3.45.1, Boost 1.83 and
Python 3.13 on Ubuntu 24.04 (x86_64).

## Build

From a clean clone, in the repository root:

```sh
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build -j2
```

The build produces no warnings with `-Wall -Wextra -Wpedantic -Wconversion`.
The gateway executable is created at **`build/gateway`**.

## Initialize an empty database

```sh
python3 tools/init_database.py --db /tmp/day04.sqlite --reset
```

`--reset` deletes that file first (test databases only). Without `--reset` the
command is idempotent and keeps existing rows.

The gateway also creates the table, the index and WAL mode itself at startup
if they are missing (`CREATE TABLE IF NOT EXISTS`), so pointing it at a new,
empty path works too.

## Run

```sh
ISO8583_DB_PATH=/tmp/day04.sqlite ./build/gateway 127.0.0.1:8500 127.0.0.1:8501
```

- Argument 1: address and port the gateway listens on.
- Argument 2: address and port of the authorizer.
- `ISO8583_DB_PATH`: the SQLite file shared by every worker. If it is not
  set, the gateway runs as a plain proxy without persistence and says so in
  its log.

Logs go to standard error. They never contain field values such as the PAN;
for example:

```
[gateway] Persistence enabled: database /tmp/day04.sqlite
[gateway] Listening on 127.0.0.1:8500
[gateway] request ISO8583 MTI=0100 fields=11
[gateway] request AUTHORIZATION: inserted PENDING
[gateway] response ISO8583 MTI=0110 fields=11
[gateway] response AUTHORIZATION: completed
```

## Tests

```sh
ctest --test-dir build --output-on-failure
python3 tests/test_gateway_integration.py --gateway ./build/gateway
python3 tests/public/test_persistence.py --gateway ./build/gateway
```

or all at once: `bash tools/run_public_tests.sh`.

Results:

```
100% tests passed, 0 tests failed out of 1

PASS persistent framed messages + fragmented TCP + malformed sign-on forwarded
PASS five simultaneous sessions, 15 complete request/response exchanges
PASS real gateway parsed valid traffic and diagnosed malformed heartbeat

PASS authorized
PASS declined
PASS pending
PASS network
PASS reversal
PASS parallel
PUBLIC: 6/6 scenarios passed
```

## Inspect the database

With the `sqlite3` command-line tool:

```sh
sqlite3 /tmp/day04.sqlite \
  "SELECT id, stan, rrn, transaction_date, operation, status, outcome_code
   FROM transactions ORDER BY id DESC LIMIT 20;"
```

or with Python only:

```sh
python3 -c "import sqlite3; [print(r) for r in sqlite3.connect('/tmp/day04.sqlite').execute(
  'SELECT id, stan, rrn, transaction_date, operation, status, outcome_code FROM transactions ORDER BY id')]"
```

## Design

```
bytes TCP ─► framing (session) ─► parser ─► mapping (financial_event) ─► store (transaction_store) ─► SQLite
             where a message ends  where each   what it means for the       how it is written
                                   field ends   business
```

### Task 1 and 2: the SQLite wrapper (`database.cpp`)

Three RAII classes own the three SQLite resources:

| Class | Owns | Released by |
|---|---|---|
| `Database` | a connection (`sqlite3*`) | `sqlite3_close_v2()` in the destructor |
| `Statement` | a prepared statement (`sqlite3_stmt*`) | `sqlite3_finalize()` in the destructor |
| `Transaction` | an open transaction | `ROLLBACK` in the destructor unless committed |

- **Opening:** `sqlite3_open_v2(READWRITE | CREATE)`; a failed open still
  closes the handle SQLite allocated. Every connection sets a bounded busy
  timeout of 5000 ms and `PRAGMA foreign_keys = ON`. Because a throwing
  constructor never runs its destructor, a failure after the open closes the
  connection before rethrowing. An empty path is rejected, because SQLite
  would otherwise silently open a private temporary database.
- **Closing:** `sqlite3_close_v2()` cannot be refused by statements that are
  still alive (plain `sqlite3_close()` would return `SQLITE_BUSY` and leak the
  connection, which a destructor cannot report).
- **Preparing:** `sqlite3_prepare_v2()` compiles only the first statement;
  any non-whitespace text left in its tail is rejected, so one `prepare()` can
  never hide a second statement. Empty SQL is rejected too.
- **Binding:** by position (1-based, range-checked) or by name
  (`sqlite3_bind_parameter_index()`; unknown names are an error instead of a
  silently unbound NULL). Text is bound with its exact length and
  `SQLITE_TRANSIENT`, so SQLite copies it immediately; an empty
  `std::string_view` is stored as `''`, not NULL.
- **Stepping:** `step()` returns `true` for `SQLITE_ROW`, `false` for
  `SQLITE_DONE`, and throws `DatabaseError` for anything else, including
  `database is locked` after the busy timeout.
- **Reading:** column indices are 0-based and range-checked; reading is only
  allowed while a row is available. Text is copied out with its exact byte
  length; `column_is_null()` tells NULL from an empty string.
- **Reset:** `sqlite3_reset()` plus `sqlite3_clear_bindings()`, so a reused
  statement never runs with a value left over from the previous message.
- **Moves:** each class has exactly one owner. Move assignment first releases
  what it owns (finalize, or roll back), so nothing leaks or is freed twice.
- **Transactions:** `begin_transaction()` runs `BEGIN IMMEDIATE`, which takes
  the write lock at the start. `commit()` marks the guard inactive only after
  `COMMIT` succeeds, so a failed commit is still rolled back. The destructor
  rolls back only if a transaction is really open
  (`sqlite3_get_autocommit()`), since SQLite rolls back by itself after some
  errors.
- `execute_trusted()` (`sqlite3_exec()`) is only used for fixed,
  application-controlled SQL: schema, `PRAGMA`, `BEGIN`, `COMMIT`, `ROLLBACK`.
  Every value from a message is bound through a prepared statement; no ISO
  field is ever concatenated into SQL.

### Task 3: financial event mapping (`financial_event.cpp`)

`map_financial_event()` turns a parsed message into the business data of one
row, and nothing else:

| MTI | Role | `operation` |
|---|---|---|
| 0100 / 0110 | request / response | `AUTHORIZATION` |
| 0200 / 0210 | request / response | `FINANCIAL` |
| 0220 / 0230 | request / response | `ADVICE` |
| 0420 / 0430 | request / response | `REVERSAL` |

Any other MTI (0800/0810 network management, repeats, unknown values) is not
a financial event and creates no row.

| Column | Source |
|---|---|
| `stan` | DE11, 6 digits (required) |
| `rrn` | DE37, 12 characters (required) |
| `transaction_date` | DE13 `MMDD` + year from the current UTC date, `YYYY-MM-DD` (required) |
| `amount_minor` | DE4, 12 digits, as an integer in minor units (NULL if absent) |
| `currency` | DE49, 3 digits (NULL if absent) |
| `merchant_ref` | DE42, right-trimmed (NULL if absent or blank) |
| `cardholder_ref` | always NULL |
| `outcome_code` | DE39 of the response, as received (required in responses) |
| `created_at`, `completed_at` | UTC ISO-8601, e.g. `2026-12-03T19:25:07Z` |

- **Year resolution:** DE13 has no year. The date used is the most recent
  occurrence of that MMDD that is not later than tomorrow (one day of clock
  skew). So `1231` received on January 1 belongs to the previous year, `0101`
  received at 23:59 on December 31 to the next one, and `0101` received in
  July to the January 1 that already passed. Invalid dates (`1301`, `0431`)
  and a `0229` with no leap day in the last year are rejected.
- **Unreliable data:** a financial message with a missing or malformed STAN,
  RRN or DE13, a malformed amount or currency, or a response without DE39,
  is logged and not recorded, so no row is fabricated. A response without
  DE39 does not mark the row DECLINED: its outcome is unknown, so it stays
  PENDING.
- **Sensitive data:** the event structure has no field for the PAN, Track 2,
  PIN block, DE55 or the raw wire, so they cannot be stored by mistake.

### Task 4: correlation (`transaction_store.cpp`)

One business operation is identified by **STAN + RRN + transaction_date +
operation**. The operation keeps a reversal apart from the purchase it
reverses, even when both carry the same STAN and RRN. There is no global
UNIQUE constraint on STAN/RRN, and the same values on another date are a
different operation.

- **Request:** in one `BEGIN IMMEDIATE` transaction, look for the operation;
  if it already exists, it is a duplicate and nothing is written; otherwise
  insert a `PENDING` row. Running both steps in one write transaction means
  two workers receiving the same duplicate at the same time cannot both
  insert it.
- **Response:** in one `BEGIN IMMEDIATE` transaction, look for the matching
  `PENDING` rows (`LIMIT 2`):
  - exactly one: `UPDATE ... WHERE id = :id AND status = 'PENDING'` with
    `APPROVED` (DE39 `00`) or `DECLINED` (any other DE39), the outcome code
    and `completed_at`, then verify that `changes() == 1` before `COMMIT`;
  - none, but the operation exists: a duplicate response, ignored, so a
    completed outcome is never overwritten;
  - none at all: a response without a recorded request; no row is created;
  - more than one: ambiguous; nothing is changed rather than guessing.
- **No response:** the row simply stays `PENDING`. A timeout is never
  recorded as a decline.
- Every value is bound by name (`:stan`, `:rrn`, `:day`, `:operation`, ...).
  Statements are prepared once per worker and reused with `reset()`.

### Task 5: gateway integration and concurrency (`session.cpp`, `main.cpp`)

- `main()` reads `ISO8583_DB_PATH` and, once, creates the schema and enables
  WAL mode. A failure is logged and the gateway keeps running.
- Each client session runs in its own thread with its own `io_context`. Its
  `Session` owns a `TransactionStore`, opened on the first financial message:
  one SQLite connection per worker, all on the same file. Both directions of
  a session are handled by that one thread, so the store is never shared
  between threads and needs no mutex.
- **Ordering:** a request is recorded **before** it is forwarded, so its
  `PENDING` row exists before the authorizer can answer, even when the
  answer comes back through another connection. A response is forwarded
  **first** and recorded after the write completes, so a slow or locked
  database never delays the reply to the client. A response is recorded even
  if the client has already disconnected.
- **Failures:** mapping errors and database errors (including a lock held
  beyond the 5-second busy timeout) are caught, logged without field values,
  and never stop forwarding or change a row's outcome. In the worst case, a
  locked database delays a request by the bounded busy timeout.
- Messages that cannot be parsed, and network traffic such as the malformed
  0800 heartbeat, are forwarded unchanged and create no row.

## SQL and relational database questions

**1. What is SQL injection? Explain the difference between the SQL statement and its bound parameter values, and why parameterized queries protect against this vulnerability.**

SQL injection happens when a program builds a query by concatenating
untrusted input into the SQL text, so the input can change the query's
structure instead of being treated as a value. For example,
`"SELECT * FROM transactions WHERE rrn = '" + rrn + "'"` with the input
`' OR '1'='1` becomes
`SELECT * FROM transactions WHERE rrn = '' OR '1'='1'`, which returns every
row; other inputs could change or delete data. The root problem is that code
and data travel in the same string, and the database cannot tell which part
the developer wrote. A parameterized query separates them: the SQL statement
is fixed text written by the developer, with placeholders such as `:rrn` or
`?`, and it is compiled (prepared) before any value is supplied. The values
are then bound to the placeholders through a separate API call. Because the
statement's structure is already decided, a bound value is only ever data:
quotes, `OR`, `--` or `;` inside it are ordinary characters compared or
stored literally, never parsed as SQL. Parameterized queries are therefore a
structural defense, unlike escaping, which tries to clean every input
correctly and can be forgotten or done incompletely.

**2. Explain the purpose of a primary key and a foreign key in a relational database. Give an example of how each could be used in a transaction-processing system.**

A primary key uniquely identifies each row of a table. It cannot be NULL and
no two rows can share it, so every row can be referenced unambiguously and
the database can find it quickly. In a transaction-processing system,
`transactions.id` is a primary key: every recorded transaction attempt has
its own id, so a later operation such as completing it with its response, or
an audit, refers to exactly one row, even if business values like STAN and
RRN are reused on different days. A foreign key is a column whose values must
match a primary (or unique) key in another table, or in the same table. It
expresses a relationship and lets the database enforce referential
integrity: it rejects a value that points to a row that does not exist, and
it can prevent deleting a row that others still reference. For example, a
`transactions.terminal_id` column could be a foreign key to
`terminals.terminal_id`, so the database refuses to record a transaction from
an unregistered terminal. Likewise, a reversal row could carry an
`original_transaction_id` that is a foreign key to `transactions.id`, so
every reversal must point to an existing original purchase.

**3. A transaction requires two related database updates, but the second one fails. Explain atomicity and how COMMIT and ROLLBACK preserve a consistent result.**

Atomicity means that all the operations of a database transaction are
treated as one indivisible unit: either all of them take effect, or none of
them do. There is never a permanent state in which only some of them were
applied. For example, recording a payment might require inserting the
transaction row and also updating the merchant's daily total. If the insert
succeeds and the update fails, keeping only the insert would leave the data
inconsistent: the transaction exists, but the total does not include it.
With a transaction, the application starts with `BEGIN`, performs both
updates, and only if both succeed issues `COMMIT`, which makes all the
changes permanent and visible to other users at once. If any step fails, the
application issues `ROLLBACK`, which discards every change made since
`BEGIN`, returning the database to its state before the transaction. Other
users never see the intermediate state. In this project the C++ `Transaction`
guard rolls back automatically in its destructor unless `commit()` succeeded,
so an exception between the two updates can never leave half of the work
saved.

**4. Two database clients read the same record and both attempt to update it. What is a lost update? Explain one database-level method of preventing it.**

A lost update happens when two clients perform a read-modify-write on the
same record at the same time. Both read the same old value, each computes a
new value from it, and each writes its result; the second write silently
replaces the first, so the first client's change is lost even though no
operation reported an error. For example, if a balance is 100 and two clients
each read 100 and add 10, both write 110, while the correct result is 120.
One database-level prevention is a conditional, atomic update that makes the
database check the expected state and apply the change in a single statement,
then verifying how many rows changed. For example,
`UPDATE accounts SET balance = balance + 10 WHERE id = :id` computes the new
value inside the database, so there is no gap between the read and the write.
For state changes, `UPDATE transactions SET status = 'APPROVED' WHERE id = :id
AND status = 'PENDING'` only succeeds for the first client: a second client
finds that the row is no longer PENDING, its update changes 0 rows, and it
knows that it must not overwrite the result. Other database-level methods are
locking (for example `SELECT ... FOR UPDATE`, or `BEGIN IMMEDIATE` in SQLite,
so only one writer at a time can run the read-modify-write) and optimistic
concurrency with a version column that each update checks and increments.

**5. A database contains millions of transaction records. Explain how an index can speed up searches by a transaction reference and date, and identify one cost of maintaining indexes.**

Without an index, a query such as
`SELECT ... WHERE rrn = :rrn AND transaction_date = :day` forces the database
to read every row and test the condition (a full table scan), so the cost
grows with the size of the table: millions of rows are read to find one. An
index is a separate, ordered data structure, usually a B-tree, that stores
the values of the indexed columns together with a pointer to each row. Like
the index of a book, it lets the database jump directly to the matching
entries: searching a balanced B-tree takes a logarithmic number of steps, so
a few page reads are enough even with millions of rows, and the database then
fetches only the matching rows. A composite index on
`(rrn, transaction_date)` keeps the entries sorted by reference and then by
date, so it serves searches by reference and date together, and also by
reference alone (its leading column), but not efficiently by date alone. One
cost is that every index must be kept up to date: each `INSERT`, `UPDATE` of
an indexed column and `DELETE` also modifies every index on the table, which
makes writes slower. Indexes also take additional disk space and memory, so
only the columns that real queries search on should be indexed.

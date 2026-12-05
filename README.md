# Local Policy Enforcement (Week 10, Day 5)

The supplied Boost.Asio gateway, extended with local pre-authorization checks.

Every complete 0100/0200 request is checked **before any of its bytes go
upstream**:

- an eligible request is forwarded **unchanged** and the authorizer still makes
  the final decision;
- a request that fails a rule gets a gateway-generated 0110/0210 with the
  matching DE39, and the authorizer receives **zero bytes** for it.

Both outcomes are recorded in the SQLite `transactions` table. Advice (0220),
reversals (0420) and network messages keep the Day 4 forwarding behavior.

## Decision contract

Rules run in this order, and the first rule that fails decides the response:

| Order | Check | Pass condition | DE39 on failure |
|---|---|---|---|
| 0 | Required fields | DE2, DE4 and DE42 present; DE4 is 12 digits | `30` format error |
| 1 | Amount (DE4) | integer minor units strictly below 1,000,000 | `61` |
| 2 | PAN (DE2) | 12 to 19 digits and a valid Luhn checksum | `14` |
| 3 | Merchant (DE42) | the 15-character identifier is in `authorized_merchants` | `03` |
| — | Merchant lookup fails (no database, SQL error) | technical failure, **not** "unregistered" | `96` |
| — | All checks pass | forward; the authorizer decides | upstream code |

The local reply echoes DE3, DE4, DE7, DE11, DE12, DE13, DE37, DE41, DE42 and
DE49 from the request and adds DE39. It never echoes the PAN.

## Repository layout

```
.
├── README.md
├── .gitignore
├── public_tests/
│   ├── README.md
│   └── test_day05_gateway.py          Day 5 public acceptance tests (starter)
└── day05_codec_only/
    ├── CMakeLists.txt                 adds the gateway_core library
    ├── schema.sql                     transactions + authorized_merchants (starter)
    ├── include/ and src/
    │   ├── policy.*                   NEW: the decision contract, pure functions
    │   ├── framing.*                  NEW: 2-byte length-prefixed framing
    │   ├── gateway_config.*           NEW: timeouts, limits and database path from the environment
    │   ├── financial_event.*          Day 4: ISO message -> business event mapping
    │   ├── transaction_store.*        Day 4 store + merchant lookup + local declines
    │   ├── session.*                  REWRITTEN: frame-based session with policy, timing and backpressure
    │   ├── main.cpp                   configuration report and database preparation at startup
    │   ├── logger.cpp                 replaced by the logger supplied for Day 5
    │   └── gateway.*, iso8583_parser.*, database.*   (starter, unchanged)
    ├── tools/init_database.py         creates an empty database (starter)
    └── tests/                         starter regression suites (ctest)
```

## Dependencies

- Linux
- CMake 3.16 or newer
- A C++17 compiler
- SQLite 3 development files (`libsqlite3-dev`)
- Boost headers, for Boost.Asio (`libboost-dev`)
- Python 3.9 or newer, standard library only, for the tests

```sh
sudo apt install build-essential cmake libsqlite3-dev libboost-dev python3
```

Tested with CMake 3.28.3, g++ 13.3.0, Boost 1.83, SQLite 3.53 and Python 3.13
on Ubuntu 24.04 (x86_64).

## Build

From the repository root:

```sh
cd day05_codec_only
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build -j2
```

The new code builds with no warnings under
`-Wall -Wextra -Wpedantic -Wconversion`. The executable is
`day05_codec_only/build/gateway`.

## Run

```sh
python3 day05_codec_only/tools/init_database.py --db /tmp/day05.sqlite --reset   # optional
ISO8583_DB_PATH=/tmp/day05.sqlite ./day05_codec_only/build/gateway 127.0.0.1:8500 127.0.0.1:8501
```

The command line is unchanged: the gateway takes the listen address and the
authorizer address. The rest is configured through environment variables:

| Variable | Default | Meaning |
|---|---|---|
| `ISO8583_DB_PATH` | none | SQLite file shared by all workers |
| `ISO8583_UPSTREAM_TIMEOUT_MS` | 10000 | wait for an authorizer response, and for the connect to it (1–600000) |
| `ISO8583_DB_BUSY_TIMEOUT_MS` | 1000 | maximum wait for a locked database (1–600000) |
| `ISO8583_MAX_QUEUED_BYTES` | 1048576 | per-socket output queue limit before reads pause (64 KiB–64 MiB) |

An invalid value falls back to its default, and the gateway logs a warning.

At startup the gateway creates the tables and the ten authorized merchants if
they are missing, and turns on WAL mode. Existing rows are kept, so a new,
empty path works. Without `ISO8583_DB_PATH`, merchants cannot be verified, so
every 0100/0200 is declined with `96`.

Logs go to standard error and never contain the PAN, amounts or raw message
bytes. A real session with one allowed request and one Luhn failure:

```
[...] [gateway] config: database=/tmp/day05.sqlite upstream_timeout_ms=10000 db_busy_timeout_ms=1000 max_queued_bytes=1048576
[...] [gateway] database ready
[...] [gateway] Listening on 127.0.0.1:8500
[...] [gateway] authorizer connected in 0.095 ms
[...] [gateway] request ISO8583 MTI=0100 fields=11
[...] [gateway] request MTI=0100 STAN=100001 passed local policy (checked in 0.355 ms); forwarding
[...] [gateway] request AUTHORIZATION: inserted PENDING
[...] [gateway] response ISO8583 MTI=0110 fields=11
[...] [gateway] response MTI=0110 STAN=100001 DE39=00 relayed forwarded_ms=1.750 upstream_ms=0.128
[...] [gateway] response AUTHORIZATION: completed
[...] [gateway] request ISO8583 MTI=0100 fields=11
[...] [gateway] request MTI=0100 STAN=100002 declined locally: invalid_pan DE39=14 local_reject_ms=0.024
[...] [gateway] request AUTHORIZATION: recorded DECLINED DE39=14
[...] [gateway] session closed after 3.035 ms: requests=2 forwarded=1 declined_locally=1 responses=1 timeouts=0 late_responses=0 unanswered=0
```

## Tests

### Day 5 public acceptance tests

From the repository root, after building:

```sh
for c in allowed amount luhn merchant fragments precedence missing bad_bitmap; do
  python3 public_tests/test_day05_gateway.py --gateway ./day05_codec_only/build/gateway --case $c
done
```

Running the script without `--case` runs every scenario.

**Result: 8/8 pass.** They also pass with the gateway built under
AddressSanitizer + UndefinedBehaviorSanitizer and under ThreadSanitizer,
with no reports.

### Starter regression suites (ctest)

```sh
cd day05_codec_only
ctest --test-dir build --output-on-failure
```

**Result: 13/15 pass.** The two failures are expected; they follow from the
Day 5 contract, not from a bug:

| Test | What it sends | Why it now fails |
|---|---|---|
| `persistence_network` | the course "heartbeat" `0800000000000000000`, a bitmap one character short, and expects it echoed through | Day 5 forbids forwarding unparseable ISO 8583 (public case `bad_bitmap`), so the frame is dropped and the session closed |
| `proxy_tcp_integration` | a `0200` with only DE3 and the same malformed heartbeat, and expects both forwarded | the `0200` is now a policy request missing DE2/DE4/DE42 and has no STAN/RRN, so no reliable reply can be built and the session is closed; the heartbeat is unparseable as above |

The Day 4 tests that send valid messages (authorized, declined, pending,
reversal, parallel), the parser and composer tests, and the SQLite wrapper
tests all pass.

## Design

**Framing.** Bytes from either peer are buffered until `take_frame` finds a
complete frame. A frame split across reads waits for the rest, and several
frames in one read are handled one by one. Three cases close the session
without forwarding anything:

- a zero length header;
- a valid frame whose content is not parseable ISO 8583;
- a policy failure with no STAN/RRN to correlate a reply.

A partial frame left at end of connection is dropped. Each of these cases
writes one sanitized log line.

**Routing.** Forwarded requests are sent as the **original bytes**, never
re-encoded. Re-encoding could alter what the terminal sent, which would break
anything computed over the original bytes, such as a MAC.

**Write order.** The order is chosen by what each write protects:

- *Request forwarded upstream:* the PENDING row is written first, then the
  frame is sent. Money can move once the bytes leave, so evidence must exist
  first.
- *Local decline:* the reply is sent first, then the DECLINED row is written.
  Nothing moved upstream, and the decision is already made.
- *Authorizer response:* the response is relayed to the client first, then the
  row is updated. If the update fails, the row honestly stays PENDING.

**Writes.** Each socket has an output queue with a single `async_write` in
flight, so frames never interleave.

**Backpressure.** While either queue holds more than `ISO8583_MAX_QUEUED_BYTES`,
the session stops reading from both peers. TCP flow control then slows the
sender down instead of growing gateway memory. Reading resumes as the queue
drains. Nothing is rejected: requests are delayed, not refused.

**Timing.** All durations use `std::chrono::steady_clock`; database
timestamps use the wall clock. Two latencies are logged:

- `local_reject_ms`: from the complete request frame to the local reply being
  queued;
- `forwarded_ms`: from the complete request frame to the upstream response
  being sent back to the client. `upstream_ms` shows the part spent waiting
  for the authorizer.

**Timeouts.**
- *Connect:* asynchronous and bounded by the upstream timeout. The starter's
  version was blocking.
- *Upstream response:* each forwarded request has its own timer. When it
  expires, the gateway only logs "outcome unknown". It sends nothing to the
  client and does not change the row. The terminal's own timeout and reversal
  resolve the uncertainty. A late response is still relayed and recorded,
  because it is the real decision.
- *Database waits:* bounded by `PRAGMA busy_timeout`.

**Isolation.** Each client has its own worker thread, `io_context`, authorizer
connection and SQLite connection. A failure closes only that session.

## Decisions beyond the worksheet

- A PAN must have 12 to 19 digits before the Luhn check.
- A DE4 that is not 12 digits is answered with `30`, as a format error, and is
  not treated as an amount over the limit.
- A missing or failing database is a technical failure in both directions: it
  never becomes `03`, and it never lets a request through (fail-closed, `96`).
- Requests are correlated with their responses by expected response MTI +
  STAN + RRN, so a `0200` and its `0420` reversal never match each other's
  responses.

## Known limitations

- **Logging is synchronous.** If standard error stops accepting data (an
  undrained pipe, a full disk), logging blocks the session thread. A
  production gateway would log through a bounded asynchronous queue.
- **Late-response bookkeeping is per session.** Requests that time out are
  remembered until their response arrives or the session ends. A very long
  session with an authorizer that never answers would grow that map.
- **Network messages are not policy-checked.** An unparseable network
  message, like the course heartbeat, is not forwarded.

## Questions

**1. Why can a gateway reject a request locally while an upstream authorization remains necessary for allowed requests?**

The local checks are necessary conditions, not sufficient ones. Each one uses
only the message itself and data the gateway owns:

- the amount ceiling;
- the PAN's Luhn checksum;
- the merchant registry.

If any of them fails, the transaction cannot be valid whatever the issuer
would say. So the gateway can answer immediately and save the round trip, the
upstream load and the cost of sending a request that is certain to fail.
Passing those checks proves much less: the message is well formed and comes
from an eligible merchant. Only the issuer, through the authorizer, knows
whether the account exists and is open, whether funds or credit are
available, and what its fraud, PIN and limit controls say. A "no" can
sometimes be proven locally, but a "yes" always needs the party that holds
the account. That is why an allowed request is forwarded unchanged and the
authorizer's DE39 is final.

**2. Explain how backpressure differs from a transaction policy check.**

A policy check is a business decision about one transaction. It reads the
message content (amount, PAN, merchant) and gives a final answer: a DE39 sent
to the client and a DECLINED row in the database.

Backpressure is flow control on a connection. It never looks at message
content, only at resource usage: here, the bytes waiting in a session's
output queues. When a queue exceeds its limit, the gateway simply stops
reading from that connection, and TCP's own flow control pushes the pause
back to the sender. Nothing is declined, no response is generated and
nothing is recorded. The requests wait and are processed normally once the
queue drains.

So policy decides *whether* a transaction may proceed, and backpressure
decides *when* the gateway can accept more work. Mixing them would be wrong
in both directions. Turning a full queue into declines would report a
capacity problem as a business decision. Without backpressure, one client
that does not read its responses could make the gateway buffer without limit
until the process runs out of memory, taking every other session with it.

**3. Why should policy evaluation return an explicit result and reason instead of mixing database writes into every rule?**

`evaluate_request` returns a `Decision`: forward or decline, a reason such
as `amount_limit`, and the DE39. It writes nothing. This separation helps in
several ways.

- **Testing:** the rules can be unit-tested with plain inputs, with no
  sockets or database, including the order of precedence.
- **Precedence:** rule order lives in one place and the first failure clearly
  wins. If every rule wrote its own row, a request failing several rules
  could produce several writes, or a write followed by an exception, leaving
  partial or inconsistent records.
- **Side effects:** the caller performs exactly one, at the right moment. For
  a local decline, that means after the reply is sent, so a slow database
  never delays the client. The write path also handles retries, duplicates
  and an existing PENDING row in one place.
- **Logging and auditing:** the explicit reason can be logged and audited
  safely, with no message content attached.
- **Data access:** the merchant lookup is injected as a function with three
  results, so a database failure stays a distinct outcome instead of being
  hidden inside a rule.

**4. What is the risk of treating an SQL lookup failure as "merchant not registered"?**

It turns a technical fault into a false business fact. During a database
outage, a locked file or a schema error, every legitimate merchant would be
declined with `03`, "invalid merchant". The consequences:

- the records would claim those merchants are not authorized;
- terminals and acquirers might treat the merchant as misconfigured;
- the outage would be hidden behind what looks like normal business
  declines, so no one would be alerted to fix it;
- the wrong reason would be stored permanently in the transaction history.

The opposite shortcut, letting the request through when the lookup fails, is
worse: an unregistered merchant would reach the authorizer. The gateway
therefore distinguishes three outcomes: registered, not registered, and
unavailable. An unavailable lookup fails closed with `96` (system
malfunction), which tells the terminal the problem is technical and
retryable. It is logged as a database error.

**5. Why is a monotonic clock preferable to wall-clock time when measuring gateway latency?**

A latency is the difference between two instants, so the clock must advance
steadily. The wall clock (`system_clock`) can be stepped by NTP, changed by
an administrator, or corrected after a virtual machine resumes. A request
measured across a backward step of two seconds would show a negative
latency, and a forward step would inflate it.

Timeouts are affected the same way. A deadline set on wall-clock time would
fire late after a backward step and early after a forward step, possibly
abandoning a transaction that was about to be answered. A monotonic clock
(`steady_clock`) only counts elapsed time and never goes backwards, so
durations and timeouts stay correct whatever happens to the time of day. The
wall clock is still the right tool for timestamps a person reads, such as
`created_at` and `completed_at`. The gateway uses each clock only for its
own job.

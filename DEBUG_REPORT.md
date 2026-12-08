# Debug Report: Local Declines Left as PENDING

## 1. Initial observable symptom and reproducible test command

From the folder that contains `gateway/` and `week11/`, I compiled the project
with debug symbols and ran the unit tests:

```bash
cmake -S gateway -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

CTest passes (1/1, `parser_complete`).

Then I ran the supplied acceptance checks from the same directory:

```bash
python3 week11/day01/test_acceptance.py \
  build/gateway gateway/schema.sql --scenario normal
python3 week11/day01/test_acceptance.py \
  build/gateway gateway/schema.sql --scenario local
```

Result before the fix:

```
PASS normal: ISO responses, routing and persistence
Traceback (most recent call last):
  File "/workspace/week11/day01/test_acceptance.py", line 174, in <module>
    main()
  File "/workspace/week11/day01/test_acceptance.py", line 156, in main
    assert actual_rows == expected_rows, (
AssertionError: SQLite mismatch:
expected=[('005001', 'DECLINED', '61'), ('005002', 'DECLINED', '14'), ('005003', 'DECLINED', '03')]
actual=[('005001', 'PENDING', None), ('005002', 'PENDING', None), ('005003', 'PENDING', None)]
```

The normal scenario passes, but the local rejection scenario does not. The
local rejection scenario sends these test cases:

- `(5001, request(5001, amount="000001000000"), "61")`
- `(5002, request(5002, pan="4111111111111112"), "14")`
- `(5003, request(5003, merchant="MERCHANT9999999"), "03")`

The business rules are in `decision(const ParsedMessage& request, Database* db)`
in `session.cpp`. According to those rules, the `transactions` table should
contain these rows:

- `('005001', 'DECLINED', '61')`
- `('005002', 'DECLINED', '14')`
- `('005003', 'DECLINED', '03')`

Instead it contains:

- `('005001', 'PENDING', None)`
- `('005002', 'PENDING', None)`
- `('005003', 'PENDING', None)`

### Manual reproduction

I reproduced the bug by hand. I started the gateway against a fresh database
created from `schema.sql`, then sent one request with an invalid PAN, built the
same way as in `test_acceptance.py`:

```
root@9293abb6295a:/workspace# ISO8583_DB_PATH=/tmp/gateway.sqlite ./build/gateway 127.0.0.1:8500 127.0.0.1:8501
[gateway] Listening on 127.0.0.1:8500
[gateway] local decline MTI=0100 code=14 elapsed_ms=0
```

The client receives a correct 0110 with DE39=14, and the gateway logs no
persistence error. However, the database shows:

```
root@9293abb6295a:/workspace# python3 -c "import sqlite3; print(sqlite3.connect('/tmp/gateway.sqlite').execute('SELECT stan, status, outcome_code FROM transactions').fetchall())"
[('005002', 'PENDING', None)]
```

**Observable defect:** after a local decline, the client gets the correct
response, but the transaction row stays `PENDING` with a `NULL` `outcome_code`
instead of `DECLINED` with the response code. No error is logged.

## 2. Investigation: GDB commands and evidence

The gateway responds correctly to the faulty request, so I concluded that the
bug was not in the code that generates the response. It had to be in the code
that records it in the database.

While reading the code, I found that line 303 of `gateway/src/session.cpp`
calls `record_transaction` with these arguments:

```cpp
record_transaction(response,"request");
```

`response` is a `payment_gateway::ParsedMessage`: the decline that the gateway
itself generates. The second argument is a string that `record_transaction`
uses as a flag to choose which branch runs. For this call it should be
`"response"`. This was the first clue to investigate with GDB.

**Hypothesis:** in the local rejection path, the second call to
`record_transaction` receives a message with MTI = 0110 but
`direction = "request"`. With that combination, the loop on line 65 finds no
operation whose request MTI matches, so the function returns at line 68
without updating the database.

### GDB transcript

The full backtraces also include frames #3 to #10, which are `std::thread` and
`libc` internals; they are omitted here.

```
root@9293abb6295a:/workspace# rm -f /tmp/gateway.sqlite*
root@9293abb6295a:/workspace# python3 -c "import sqlite3,pathlib;c=sqlite3.connect('/tmp/gateway.sqlite');c.executescript(pathlib.Path('gateway/schema.sql').read_text())"
root@9293abb6295a:/workspace# ISO8583_DB_PATH=/tmp/gateway.sqlite gdb -q --args ./build/gateway 127.0.0.1:8500 127.0.0.1:8501
Reading symbols from ./build/gateway...
(gdb) set pagination off
(gdb) break payment_gateway::Session::record_transaction
Breakpoint 1 at 0x1efeb: file /workspace/gateway/src/session.cpp, line 56.
(gdb) run
Starting program: /workspace/build/gateway 127.0.0.1:8500 127.0.0.1:8501
[gateway] Listening on 127.0.0.1:8500
[New Thread 0x7cd4b64c46c0 (LWP 44701)]

Thread 2 "gateway" hit Breakpoint 1, payment_gateway::Session::record_transaction
  (this=0x7cd4b0000cd0, msg=..., direction=0x5ecf7c309ac8 "request")
  at /workspace/gateway/src/session.cpp:56
56        if(!database_)return;
(gdb) print direction
$1 = 0x5ecf7c309ac8 "request"
(gdb) print msg.mti
$2 = "0100"
(gdb) backtrace
#0  payment_gateway::Session::record_transaction (this=0x7cd4b0000cd0, msg=...,
    direction=0x5ecf7c309ac8 "request") at /workspace/gateway/src/session.cpp:56
#1  0x00005ecf7c2f82f2 in payment_gateway::Session::start (this=0x7cd4b0000cd0)
    at /workspace/gateway/src/session.cpp:302
#2  0x00005ecf7c2f9e9e in payment_gateway::serve_client (fd=7, destination=...)
    at /workspace/gateway/src/session.cpp:405
(gdb) continue
Continuing.

Thread 2 "gateway" hit Breakpoint 1, payment_gateway::Session::record_transaction
  (this=0x7cd4b0000cd0, msg=..., direction=0x5ecf7c309ac8 "request")
  at /workspace/gateway/src/session.cpp:56
56        if(!database_)return;
(gdb) print direction
$3 = 0x5ecf7c309ac8 "request"
(gdb) print msg.mti
$4 = "0110"
(gdb) print msg.fields[39]
$5 = "14"
(gdb) backtrace
#0  payment_gateway::Session::record_transaction (this=0x7cd4b0000cd0, msg=...,
    direction=0x5ecf7c309ac8 "request") at /workspace/gateway/src/session.cpp:56
#1  0x00005ecf7c2f8312 in payment_gateway::Session::start (this=0x7cd4b0000cd0)
    at /workspace/gateway/src/session.cpp:303
#2  0x00005ecf7c2f9e9e in payment_gateway::serve_client (fd=7, destination=...)
    at /workspace/gateway/src/session.cpp:405
(gdb) frame 1
#1  0x00005ecf7c2f8312 in payment_gateway::Session::start (this=0x7cd4b0000cd0)
    at /workspace/gateway/src/session.cpp:303
303                   record_transaction(response,"request");
(gdb) list
298           if(!reason.empty()) {
299               const auto response=make_decline(request,reason);
300               std::string output=framed(parser.compose(response));
301               try {
302                   record_transaction(request,"request");
303                   record_transaction(response,"request");
304               } catch(const std::exception& e) {
305                   log(std::string("Decline persistence error: ")+e.what());
306               }
307               if(!write_exact(client_.native_handle(),output,client_timeout))break;
(gdb) frame 0
#0  payment_gateway::Session::record_transaction (this=0x7cd4b0000cd0, msg=...,
    direction=0x5ecf7c309ac8 "request") at /workspace/gateway/src/session.cpp:56
56        if(!database_)return;
(gdb) next
63        const bool is_request=std::string(direction)=="request";
(gdb) next
64        const char* operation=nullptr;
(gdb) next
65        for(const auto& type:types){
(gdb) next
66            if(msg.mti==(is_request?type.req:type.response)) {operation=type.op;break;}
(gdb) next
65        for(const auto& type:types){
(gdb) next
66            if(msg.mti==(is_request?type.req:type.response)) {operation=type.op;break;}
(gdb) next
65        for(const auto& type:types){
(gdb) next
66            if(msg.mti==(is_request?type.req:type.response)) {operation=type.op;break;}
(gdb) next
65        for(const auto& type:types){
(gdb) next
66            if(msg.mti==(is_request?type.req:type.response)) {operation=type.op;break;}
(gdb) next
65        for(const auto& type:types){
(gdb) next
68        if(!operation)return;
(gdb) print is_request
$6 = true
(gdb) print operation
$7 = 0x0
(gdb) next
118   }
(gdb) continue
Continuing.
[gateway] local decline MTI=0100 code=14 elapsed_ms=2399247
[Thread 0x7cd4b64c46c0 (LWP 44701) exited]
```

The `elapsed_ms` value on the last log line is large because it includes the
time the thread was stopped in the debugger.

### Most useful GDB commands

| Command | What it established |
|---|---|
| `break payment_gateway::Session::record_transaction` | Stopped at the function that writes the row, once per call |
| `backtrace`, `frame 1`, `list` | The first call comes from line 302 (the request) and the second from line 303 (the local decline) |
| `print direction`, `print msg.mti`, `print msg.fields[39]` | The second call receives MTI 0110 with DE39=14, but `direction = "request"` |
| `next` | The loop on lines 65–66 runs through all four entries of `types` without a match, then execution reaches line 68 |
| `print is_request`, `print operation` | `is_request = true` and `operation = 0x0` (still `nullptr`) |
| `next` at line 68 | Execution jumps to line 118, the closing brace: the function returns early |
| `continue` | Lets the session finish and send the reply |

I printed only the fields I needed, not the whole message, so the transcript
does not contain the PAN.

## 3. Root cause and reasoning behind the correction

I ran the gateway under GDB and, from another terminal, sent the same faulty
request with an invalid PAN.

The client received the correct local rejection, but the database record was
wrong, so I reasoned that the problem was in the function that records local
rejections. I read the code and placed a breakpoint in that function with
`break payment_gateway::Session::record_transaction`.

The thread first stops at the breakpoint when the function is called from
line 302 of `gateway/src/session.cpp`, as the first backtrace shows. That call
records the incoming request (MTI 0100) and inserts the `PENDING` row.

After `continue`, the program stops in the same function again, this time
called from line 303, as the second backtrace shows. There I printed the
direction and the MTI of the message to confirm it was the local rejection.
MTI = 0110 and DE39 = 14 confirmed it, but the direction was `"request"`.

Inside `record_transaction`, `direction = "request"` sets `is_request = true`.
The `for` loop then tries to match the message's MTI against the entries of the
`static constexpr` array `types`. Because `is_request` is `true`, the MTI is
compared with the request MTIs (0100, 0200, 0220 and 0420), so the 0110 never
matches.

After the loop I checked `operation`. Its value was `0x0`: it was initialized
as `nullptr` and stayed that way. The check on line 68 returns when
`operation` is `nullptr`, which is the case here. Execution then jumped to
line 118, the closing brace of `record_transaction`. This shows that the
function exited before creating any statement or modifying the database. No
exception is raised and nothing is logged, which is why the gateway showed no
persistence error.

**Root cause:** the call to `record_transaction` on line 303 of `session.cpp`
passes `"request"` as the direction for the locally generated response.

**Correction:** pass `"response"` instead. Then `is_request` is `false` for the
local decline, and the loop compares the message's MTI with the configured
response MTIs. The 0110 matches the `AUTHORIZATION` entry, and the function
takes the response branch, which updates the `PENDING` row inserted by line 302
to `DECLINED` with the DE39 code and `completed_at`. This is the same path that
an upstream response already uses, so the fix changes one argument and nothing
else.

## 4. Final test results

I changed line 303 of `gateway/src/session.cpp` from

```cpp
record_transaction(response,"request");
```

to

```cpp
record_transaction(response,"response");
```

and rebuilt and reran everything:

```
root@9293abb6295a:/workspace# cmake -S gateway -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
ctest --test-dir build --output-on-failure
-- Configuring done
-- Generating done
-- Build files have been written to: /workspace/build
[ 18%] Built target iso8583_parser
[ 36%] Built target database
[ 54%] Built target test_parser
[ 63%] Building CXX object CMakeFiles/gateway.dir/src/session.cpp.o
[ 72%] Linking CXX executable gateway
[100%] Built target gateway
Internal ctest changing into directory: /workspace/build
Test project /workspace/build
    Start 1: parser_complete
1/1 Test #1: parser_complete ..................   Passed    0.01 sec

100% tests passed, 0 tests failed out of 1

Total Test time (real) =   0.01 sec
root@9293abb6295a:/workspace# python3 week11/day01/test_acceptance.py \
  build/gateway gateway/schema.sql --scenario normal
python3 week11/day01/test_acceptance.py \
  build/gateway gateway/schema.sql --scenario local
PASS normal: ISO responses, routing and persistence
PASS local: ISO responses, routing and persistence
```

| Check | Before the fix | After the fix |
|---|---|---|
| CTest (`parser_complete`) | Pass (1/1) | Pass (1/1) |
| Acceptance: `normal` | Pass | Pass |
| Acceptance: `local` | **Fail** (rows stay `PENDING`) | Pass |

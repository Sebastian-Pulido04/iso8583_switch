# ISO 8583 Parser in C++17 (Week 10, Day 3)

A C++17 parser for ISO 8583 payloads, configured for the NIBSS POS Interface
Specification v1.16. It decodes the MTI, the primary and optional secondary
ASCII-hex bitmaps and the data elements, and rejects malformed input with
`ParseError`.

The repository also contains the working Day 2 TCP gateway provided with the
starter project. The gateway is unchanged: it still forwards bytes
transparently, and the parser is a separate component.

## Repository layout

```
.
├── CMakeLists.txt             build configuration (starter, unchanged)
├── README.md
├── include/
│   ├── iso8583_parser.hpp     parser interface and contracts (starter, unchanged)
│   ├── gateway.hpp            ┐
│   ├── session.hpp            │ Day 2 gateway (starter, unchanged)
│   └── logger.hpp             ┘
├── src/
│   ├── iso8583_parser.cpp     the parser: Tasks 1 to 5
│   ├── main.cpp, gateway.cpp, session.cpp, logger.cpp   Day 2 gateway (unchanged)
└── tests/
    └── parser_tests.cpp       public parser tests (starter, unchanged)
```

All the work for this assignment is in `src/iso8583_parser.cpp`. The class and
function signatures in `include/iso8583_parser.hpp` were kept as given.

## Dependencies

- Linux
- CMake 3.16 or newer
- A C++17 compiler (`g++` 7 or newer, or `clang++` 5 or newer)
- Boost.System and the Boost headers, for the gateway only
  (Ubuntu/Debian: `sudo apt install libboost-system-dev`)

The parser library and its tests use only the C++ standard library.


## Build and test

From a clean clone:

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```


## Public test results

```
    Start 1: parser_fixed
1/5 Test #1: parser_fixed .....................   Passed    0.00 sec
    Start 2: parser_llvar
2/5 Test #2: parser_llvar .....................   Passed    0.00 sec
    Start 3: parser_lllvar
3/5 Test #3: parser_lllvar ....................   Passed    0.00 sec
    Start 4: parser_bitmap
4/5 Test #4: parser_bitmap ....................   Passed    0.00 sec
    Start 5: parser_message
5/5 Test #5: parser_message ...................   Passed    0.00 sec

100% tests passed, 0 tests failed out of 5
```

## Parser design

A payload is `MTI (4) + bitmap(s) (16 or 32 hex characters) + data elements`,
with no separators. The parser keeps a cursor (the offset of the next unread
byte) and advances it by exactly the number of bytes each item uses.

```
payload ─► MTI ─► bitmap(s) ─► for each present DE, in ascending order:
                                  look up its spec in the table
                                  read it as FIXED, LLVAR or LLLVAR
           ─► cursor must be exactly at the end ─► complete ParsedMessage
any failure ─► ParseError (nothing partial is returned)
```

### One bounds check for every read

Every read in the parser, whether MTI, bitmap, length prefix or field value,
goes through one internal helper, `take(wire, offset, count, what)`:

```cpp
if (offset > wire.size()) throw ParseError(...);
const std::size_t remaining = wire.size() - offset;   // cannot wrap: offset <= size
if (count > remaining)    throw ParseError(...);
value = wire.substr(offset, count);                   // exactly count bytes
offset += count;
```

- It never computes `offset + count`, which could wrap around for large
  `std::size_t` values and make the check pass by mistake.
- It checks the exact byte count before calling `substr()`, which would
  otherwise silently return a shorter string.
- It only moves the cursor after a successful read.

### Task 1: FIXED

`parse_fixed()` reads exactly `length` bytes through `take()`. Reading exactly
the remaining bytes is valid; reading zero bytes at the end is valid.

### Task 2: LLVAR and LLLVAR

Both call one shared helper that treats the length prefix as untrusted:

1. Read exactly 2 (LLVAR) or 3 (LLLVAR) prefix bytes, bounds-checked.
2. Reject the field if any prefix character is not an ASCII decimal digit.
3. Convert the checked digits to a number.
4. Reject a length above the specification's maximum.
5. Reject a length above the bytes remaining.
6. Read exactly that many bytes.

A bad length is rejected, never shortened to fit. The digit check is a plain
`c >= '0' && c <= '9'` instead of `std::isdigit`, which depends on the locale
and is undefined for negative `char` values (bytes 0x80 to 0xFF). Digits are
converted by hand instead of with `std::stoul`, which would accept leading
spaces and signs. The helper works on a copy of the cursor, so a failure leaves
the caller's offset unchanged.

### Task 3: bitmaps

`parse_bitmaps()` reads 16 hex characters (bounds-checked), validates all of
them before setting any flag, and decodes 4 bits per character, most
significant bit first: bit `n` of the primary bitmap marks DE`n`. If bit 1 is
set, it reads and decodes 16 more characters as the secondary bitmap, for DE65
to DE128. Bit 1 is the secondary bitmap indicator, so `present[1]` is always
`false` in the result. Upper and lower case hex digits are both accepted.

### Task 4: NIBSS table

The 20 required Data Elements, taken from section 4 (Data Element Definition)
of the NIBSS POS Interface Specifications, ISO 8583 (1987 version), Version
1.16:

| DE | Name | Spec attribute | Table entry |
|---|---|---|---|
| 2 | Primary Account Number | LLVAR n..19 | LLVAR, max 19 |
| 3 | Processing Code | an 6 | FIXED 6 |
| 4 | Amount, Transaction | n 12 | FIXED 12 |
| 7 | Transmission Date and Time | n 10 | FIXED 10 |
| 11 | System Trace Audit Number | n 6 | FIXED 6 |
| 12 | Time, Local Transaction | n 6 | FIXED 6 |
| 13 | Date, Local Transaction | n 4 | FIXED 4 |
| 14 | Date, Expiration | n 4 | FIXED 4 |
| 18 | Merchant Type | n 4 | FIXED 4 |
| 22 | POS Entry Mode | N3 | FIXED 3 |
| 25 | POS Condition Code | n2 | FIXED 2 |
| 32 | Acquiring Institution Id Code | LLVAR an..11 | LLVAR, max 11 |
| 35 | Track 2 Data | LLVAR z..37 | LLVAR, max 37 |
| 37 | Retrieval Reference Number | an 12 | FIXED 12 |
| 39 | Response Code | an 2 | FIXED 2 |
| 41 | Card Acceptor Terminal Id | ans 8 | FIXED 8 |
| 42 | Card Acceptor Id Code | ans 15 | FIXED 15 |
| 49 | Currency Code, Transaction | n 3 | FIXED 3 |
| 55 | ICC System Related Data | LLLVAR ANS..510 | LLLVAR, max 510 |
| 123 | POS Data Code | LLLVAR an15 | LLLVAR, max 15 |


### Task 5: complete message

`parse()`:

1. Reads the 4-byte MTI and checks that it is four decimal digits.
2. Decodes the bitmap(s).
3. For each present DE from 2 to 128, in ascending order, looks up its
   specification and calls the FIXED, LLVAR or LLLVAR reader. A DE marked
   `unused` is rejected: its length is unknown, so no later field could be
   located.
4. Rejects the message if any bytes remain after the last field.

Errors from a field are rethrown with the DE number added, for example
`DE2: LLVAR length 20 exceeds the maximum 19 at offset 20`.

The result is built in a local `ParsedMessage` that is returned only after
every check has passed. Any error throws before that point, so a caller never
receives a partially parsed message. The parser keeps no state between
messages; it reads the field table given to its constructor (the NIBSS table
by default), so a different host only needs a different table.

The parser only observes a message. It does not change any bytes, and the
gateway keeps forwarding the original bytes unchanged.

## Secure coding questions

**1. A FIXED field contains only five bytes, but its specification requires six. Why is it unsafe to call `substr(offset, 6)` without first checking the remaining length? Describe a safe bounds check.**

`std::string::substr(pos, n)` does not fail when fewer than `n` bytes remain:
it silently returns whatever is left, here 5 bytes. It only throws
`std::out_of_range` when `pos` itself is past the end. If the parser accepts
those 5 bytes as the 6-byte field, it then advances the cursor as if the field
were complete, so every later field is read from the wrong position and the
message is misinterpreted instead of rejected. A short read must be treated as
a failed parse. The safe check confirms that the exact number of bytes exists
before reading:

```cpp
if (offset > wire.size() || 6 > wire.size() - offset)
    throw ParseError("truncated field");
auto value = wire.substr(offset, 6);   // now guaranteed to be 6 bytes
offset += 6;
```

In this parser every read goes through one helper that performs this check, so
a 5-byte field always ends in `ParseError`.

**2. Why can `if (offset + length > wire.size())` be an unsafe bounds check when `offset` and `length` use `std::size_t`? Write an equivalent check that avoids integer overflow.**

`std::size_t` is unsigned, and unsigned arithmetic wraps around modulo 2^64
instead of growing past the maximum. If `length` comes from the sender and is
huge, `offset + length` can wrap to a small number. For example, with a 6-byte
payload, `offset = 2` and `length = 2^64 - 2`, the sum is 2^64, which wraps to
0, and `0 > 6` is false, so the check passes and the parser tries to read far
past the payload. The safe version never adds:

```cpp
if (offset > wire.size() || length > wire.size() - offset)
    throw ParseError("truncated field");
```

The first condition confirms that `offset` is inside the payload. Only then is
`wire.size() - offset` computed; it cannot wrap because `offset <= wire.size()`,
and it is the true number of bytes remaining. The order matters: if the
subtraction ran first with `offset > wire.size()`, it would wrap to a huge
value and almost any `length` would pass.

**3. A function copies 24 incoming bytes into `char buffer[16]`. Explain the memory-safety violation and how memory corruption might, under some conditions, lead to arbitrary code execution. Name one coding-level defense.**

The copy writes 8 bytes past the end of the array. That is a buffer overflow:
the extra bytes overwrite whatever is stored next to `buffer`. If `buffer` is a
local variable, it lives on the stack next to other local variables and to the
function's saved return address, the address the processor jumps to when the
function returns. Because the sender controls the copied bytes, an attacker who
sends a long enough value can choose what those neighbouring values become.
If the overwrite reaches the return address, the function "returns" to an
address chosen by the attacker. That address can point to injected machine
code or, more often today because data memory is marked non-executable, to a
chain of code fragments that already exist in the program (code reuse). Whether
this works depends on what is overwritten and on the protections in place,
such as stack canaries, ASLR and NX, but the overflow can never be assumed to
be harmless. Coding-level defense: check the length before copying and reject
any input longer than the destination, or avoid fixed C arrays entirely and use
`std::string` or `std::vector` with an explicit, validated length. 

**4. A parser allocates `std::vector<char> buffer(32)` and then calls `std::memcpy(buffer.data(), input, declared_length)`, where `declared_length` comes from the incoming message. Identify the buffer overflow risk and explain which checks must happen before the copy.**

`memcpy` copies exactly `declared_length` bytes and does not know the size of
either buffer. The length is chosen by the sender, so a value above 32 writes
past the end of the heap allocation. That can corrupt other objects and the
memory allocator's own book keeping, causing crashes or wrong data later, or
opening a path to code execution. A value larger than the real input also makes
`memcpy` read past the end of the source. Before the copy, the parser must
check that:

1. `declared_length` was read from a valid, digits-only prefix;
2. it is not above the specification's maximum for the field;
3. it is not above the bytes actually remaining in the received input (using
   the overflow-safe check from question 2);
4. it is not above the destination size (`declared_length <= buffer.size()`).

If any check fails, the message is rejected. The length is never cut down to
fit, because that silently accepts a corrupted message. A safer design sizes
the destination from the validated length, for example by building a
`std::string` with exactly that many bytes, so the destination cannot be too
small.

**5. A developer writes `std::printf(received_text)` to log an ISO 8583 field. Explain how an attacker could abuse this format-string injection mistake. Why is `std::printf("%s", received_text)` safer, and what additional precautions are needed when logging untrusted strings?**

The first argument of `printf` is a format string: `printf` treats every `%`
sequence in it as an instruction and fetches a matching argument. Here the
sender controls the format. A field containing `%x %x %x %x` makes `printf`
read and print values from the stack that were never passed, exposing internal
data and memory addresses that help an attacker defeat ASLR. `%s` dereferences
whatever it finds as a pointer, which can leak memory or crash the gateway, and
`%n` writes to memory, which in some cases allows an attacker to modify the
program. With `std::printf("%s", received_text)` the format is a fixed
constant owned by the program, and the received text is only data: any `%` in
it is printed as an ordinary character. When logging untrusted strings:

- escape non-printable bytes, such as `\n`, `\r` and other control
  characters, for example as `\xNN`, so an attacker cannot inject fake log
  lines or terminal control sequences;
- never log raw payment messages, and mask sensitive data such as the card
  number (for example `539983******7890`); track 2 data, PIN blocks and keys
  must not be logged at all;
- limit the logged length, and prefer a type-safe logging API that never
  interprets its data.
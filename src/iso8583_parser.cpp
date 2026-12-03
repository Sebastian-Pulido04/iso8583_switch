#include "iso8583_parser.hpp"

#include <string>
#include <utility>

namespace payment_gateway {

namespace {

// Reads exactly `count` bytes starting at `offset`, then advances `offset`.
// `what` names the item being read, for the error message.
//
// Bounds check without addition: `offset + count` could wrap around when both
// are large std::size_t values, making the check pass by mistake. Instead,
// first confirm that `offset` is inside the payload, then compare `count`
// with the bytes remaining. `wire.size() - offset` cannot wrap because
// `offset <= wire.size()` has already been checked.
//
// On failure, ParseError is thrown and `offset` is left unchanged.
std::string take(const std::string& wire, std::size_t& offset,
                 std::size_t count, const char* what) {
    if (offset > wire.size()) {
        throw ParseError(std::string(what) + ": offset " + std::to_string(offset) +
                         " is beyond the payload size " + std::to_string(wire.size()));
    }
    const std::size_t remaining = wire.size() - offset;
    if (count > remaining) {
        throw ParseError(std::string(what) + " truncated: needs " + std::to_string(count) +
                         " bytes at offset " + std::to_string(offset) + ", only " +
                         std::to_string(remaining) + " available");
    }
    // Safe now: substr() returns exactly `count` bytes, never a short read.
    std::string value = wire.substr(offset, count);
    offset += count;
    return value;
}

// ASCII decimal digit check. Deliberately not std::isdigit(): it depends on
// the current locale, and passing it a negative char (any byte >= 0x80 on
// platforms where char is signed) is undefined behavior.
bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

// Shared implementation of LLVAR (2 prefix digits) and LLLVAR (3 prefix digits).
// The length prefix comes from the sender, so it is treated as untrusted:
//   1. read exactly `digits` prefix bytes (bounds-checked by take())
//   2. reject the field if any prefix character is not a decimal digit
//   3. convert the checked digits to a number
//   4. reject a length above the specification's maximum
//   5. reject a length above the bytes remaining (take() again)
//   6. extract exactly that many bytes and advance the cursor
// A bad length is rejected, never "fixed" by reading fewer bytes.
//
// Works on a local copy of the cursor and commits it only on success, so on
// any ParseError `offset` is left unchanged.
std::string take_variable(const std::string& wire, std::size_t& offset,
                          std::size_t digits, std::size_t maximum, const char* format) {
    std::size_t pos = offset;
    const std::string prefix = take(wire, pos, digits, (std::string(format) + " length prefix").c_str());

    std::size_t length = 0;
    for (const char c : prefix) {
        if (!is_ascii_digit(c)) {
            throw ParseError(std::string(format) + " length prefix is not decimal digits at offset " +
                             std::to_string(offset));
        }
        // At most 3 digits, so this can never overflow std::size_t.
        length = length * 10 + static_cast<std::size_t>(c - '0');
    }

    if (length > maximum) {
        throw ParseError(std::string(format) + " length " + std::to_string(length) +
                         " exceeds the maximum " + std::to_string(maximum) +
                         " at offset " + std::to_string(offset));
    }

    std::string value = take(wire, pos, length, (std::string(format) + " value").c_str());
    offset = pos;   // commit the cursor only after the whole field was read
    return value;
}

constexpr std::size_t kBitmapHexChars = 16;   // 16 hex characters = 64 bits

// Value 0-15 of one ASCII hex character, or -1 if it is not a hex digit.
// Upper and lower case are both valid hexadecimal and are accepted.
int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// Decodes one 64-bit bitmap written as 16 ASCII hex characters.
// Bits are numbered from 1, most significant bit first: the leftmost bit of
// the first character is bit `first_de`, the rightmost bit of the last
// character is bit `first_de + 63`. Sets present[de] for every bit that is 1.
// Every character is validated before any flag is set, so a bad character
// rejects the whole bitmap.
void decode_bitmap(const std::string& hex, std::size_t first_de,
                   Iso8583Parser::PresenceMap& present, const char* what) {
    std::size_t nibbles[kBitmapHexChars] = {};
    for (std::size_t i = 0; i < kBitmapHexChars; ++i) {
        const int value = hex_value(hex[i]);
        if (value < 0) {
            throw ParseError(std::string(what) + " has a non-hex character at position " +
                             std::to_string(i));
        }
        nibbles[i] = static_cast<std::size_t>(value);
    }

    for (std::size_t i = 0; i < kBitmapHexChars; ++i) {
        // Each hex character holds 4 bits. Test them from the most significant
        // (mask 8 = 1000) to the least significant (mask 1 = 0001).
        for (std::size_t bit = 0; bit < 4; ++bit) {
            const std::size_t mask = std::size_t{8} >> bit;
            if ((nibbles[i] & mask) != 0) {
                present[first_de + i * 4 + bit] = true;
            }
        }
    }
}

} // namespace

Iso8583Parser::Iso8583Parser(FieldTable fields)
    : fields_(std::move(fields)) {}

Iso8583Parser::FieldTable Iso8583Parser::nibss_fields() {
    FieldTable table{};

    // Task 4: the 20 Data Elements required by the assignment, taken from
    // section 4 (Data Element Definition) of the NIBSS POS Interface
    // Specifications, ISO 8583 (1987 version), Version 1.16, August 07, 2018.
    // For FIXED, 'maximum' is the exact field width.
    // For LLVAR/LLLVAR, 'maximum' is the largest allowed data length.
    // The comment on each line is the attribute as written in the spec.
    // Character classes (n, an, ans, z) are not validated here: the parser
    // only needs each field's length to find where it ends.
    using F = FieldFormat;
    table[2]   = {F::llvar,  19};   // Primary Account Number           n..19   LLVAR
    table[3]   = {F::fixed,   6};   // Processing Code                  an 6
    table[4]   = {F::fixed,  12};   // Amount, Transaction              n 12
    table[7]   = {F::fixed,  10};   // Transmission Date and Time       n 10    MMDDhhmmss
    table[11]  = {F::fixed,   6};   // System Trace Audit Number        n 6
    table[12]  = {F::fixed,   6};   // Time, Local Transaction          n 6     hhmmss
    table[13]  = {F::fixed,   4};   // Date, Local Transaction          n 4     MMDD
    table[14]  = {F::fixed,   4};   // Date, Expiration                 n 4     YYMM
    table[18]  = {F::fixed,   4};   // Merchant Type                    n 4
    table[22]  = {F::fixed,   3};   // POS Entry Mode                   N3
    table[25]  = {F::fixed,   2};   // POS Condition Code               n2
    table[32]  = {F::llvar,  11};   // Acquiring Institution Id Code    an..11  LLVAR
    table[35]  = {F::llvar,  37};   // Track 2 Data                     z..37   LLVAR
    table[37]  = {F::fixed,  12};   // Retrieval Reference Number       an 12
    table[39]  = {F::fixed,   2};   // Response Code                    an 2
    table[41]  = {F::fixed,   8};   // Card Acceptor Terminal Id        ans 8
    table[42]  = {F::fixed,  15};   // Card Acceptor Id Code            ans 15
    table[49]  = {F::fixed,   3};   // Currency Code, Transaction       n 3
    table[55]  = {F::lllvar, 510};  // ICC System Related Data (EMV)    ANS..510 LLLVAR, opaque
    // DE123: the spec writes "LLLVAR an15". A length-prefixed field is
    // variable by definition, so 15 is taken as the maximum data length
    // (the field has 15 defined positions, 1 to 15).
    table[123] = {F::lllvar,  15};  // POS Data Code                    an15    LLLVAR

    return table;
}

std::string Iso8583Parser::parse_fixed(const std::string& wire,
                                       std::size_t& offset,
                                       std::size_t length) {
    // Task 1: a FIXED field is exactly `length` bytes, with no prefix.
    return take(wire, offset, length, "FIXED field");
}

std::string Iso8583Parser::parse_llvar(const std::string& wire,
                                       std::size_t& offset,
                                       std::size_t maximum) {
    // Task 2: two decimal digits give the length, then that many bytes.
    return take_variable(wire, offset, 2, maximum, "LLVAR");
}

std::string Iso8583Parser::parse_lllvar(const std::string& wire,
                                        std::size_t& offset,
                                        std::size_t maximum) {
    // Task 2: three decimal digits give the length, then that many bytes.
    return take_variable(wire, offset, 3, maximum, "LLLVAR");
}

Iso8583Parser::PresenceMap Iso8583Parser::parse_bitmaps(
    const std::string& wire, std::size_t& offset) {
    // Task 3: the primary bitmap covers DE1-DE64. Bit 1 does not mean "DE1 is
    // present": it means a secondary bitmap follows, covering DE65-DE128.
    PresenceMap present{};
    std::size_t pos = offset;   // local cursor, committed only on success

    const std::string primary = take(wire, pos, kBitmapHexChars, "primary bitmap");
    decode_bitmap(primary, 1, present, "primary bitmap");

    if (present[1]) {
        const std::string secondary = take(wire, pos, kBitmapHexChars, "secondary bitmap");
        decode_bitmap(secondary, 65, present, "secondary bitmap");
        present[1] = false;   // bit 1 is the indicator, not a field
    }

    offset = pos;
    return present;
}

ParsedMessage Iso8583Parser::parse(const std::string& payload) const {
    // Task 5: payload = MTI + bitmap(s) + data elements, with no separators.
    // Everything is built in a local ParsedMessage that is returned only at
    // the very end. Any error throws ParseError before that, so a caller can
    // never receive a partially parsed message.
    ParsedMessage message;
    std::size_t pos = 0;

    // 1. MTI: exactly four bytes, all decimal digits (e.g. "0100").
    message.mti = take(payload, pos, 4, "MTI");
    for (const char c : message.mti) {
        if (!is_ascii_digit(c)) {
            throw ParseError("MTI is not four decimal digits");
        }
    }

    // 2. Bitmap(s): which data elements are present.
    const PresenceMap present = parse_bitmaps(payload, pos);

    // 3. Data elements, in ascending DE order. DE1 is never a field: it is
    //    the secondary bitmap indicator, already handled by parse_bitmaps().
    for (std::size_t de = 2; de < present.size(); ++de) {
        if (!present[de]) continue;

        const FieldSpec& spec = fields_[de];
        try {
            std::string value;
            switch (spec.format) {
            case FieldFormat::fixed:
                value = parse_fixed(payload, pos, spec.maximum);
                break;
            case FieldFormat::llvar:
                value = parse_llvar(payload, pos, spec.maximum);
                break;
            case FieldFormat::lllvar:
                value = parse_lllvar(payload, pos, spec.maximum);
                break;
            case FieldFormat::unused:
                // The bitmap lists a field this specification does not define.
                // Its length is unknown, so no later field can be located.
                throw ParseError("not defined in the field specification");
            }
            message.fields[de] = std::move(value);
            message.present[de] = true;
        } catch (const ParseError& error) {
            // Add the DE number so the error says which field failed.
            throw ParseError("DE" + std::to_string(de) + ": " + error.what());
        }
    }

    // 4. The cursor must be exactly at the end: leftover bytes are rejected.
    if (pos != payload.size()) {
        throw ParseError(std::to_string(payload.size() - pos) +
                         " unexpected trailing bytes after the last field");
    }

    return message;
}

} // namespace payment_gateway
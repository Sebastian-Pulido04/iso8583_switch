#include "framing.hpp"

#include <stdexcept>

namespace payment_gateway {

namespace {
// Largest payload a 2-byte header can describe.
constexpr std::size_t kMaxPayloadSize = 0xFFFF;
} // namespace

FrameStatus take_frame(std::string& buffer, std::string& frame) {
    if (buffer.size() < kFrameHeaderSize) {
        return FrameStatus::need_more;   // not even the header yet (or half of it)
    }
    // Big-endian: the first byte is the high part. The casts avoid sign
    // extension, because char may be signed (0xFF must stay 255, not -1).
    const std::size_t length = (static_cast<std::size_t>(static_cast<unsigned char>(buffer[0])) << 8U) |
                               static_cast<std::size_t>(static_cast<unsigned char>(buffer[1]));
    if (length == 0) {
        // A message cannot be empty. There is no way to resynchronize a byte
        // stream after a bad header, so the caller closes the session.
        return FrameStatus::invalid_length;
    }
    // Checked as "remaining < length", never "header + length > size": no addition.
    if (buffer.size() - kFrameHeaderSize < length) {
        return FrameStatus::need_more;   // header complete, payload still arriving
    }
    frame.assign(buffer, 0, kFrameHeaderSize + length);
    buffer.erase(0, kFrameHeaderSize + length);   // the rest is the next frame(s)
    return FrameStatus::complete;
}

std::string frame_payload(const std::string& frame) {
    return frame.substr(kFrameHeaderSize);
}

std::string make_frame(const std::string& payload) {
    if (payload.empty() || payload.size() > kMaxPayloadSize) {
        throw std::length_error("ISO 8583 payload size does not fit a 2-byte frame header");
    }
    std::string frame;
    frame.reserve(kFrameHeaderSize + payload.size());
    frame.push_back(static_cast<char>((payload.size() >> 8U) & 0xFFU));
    frame.push_back(static_cast<char>(payload.size() & 0xFFU));
    frame += payload;
    return frame;
}

} // namespace payment_gateway

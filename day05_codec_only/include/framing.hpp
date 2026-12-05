#pragma once

#include <cstddef>
#include <string>

namespace payment_gateway {

// Wire framing: every ISO 8583 message travels as a 2-byte big-endian length
// header followed by exactly that many payload bytes. TCP preserves byte
// order but not message boundaries, so a read may hold part of a frame,
// exactly one frame, or several frames.
constexpr std::size_t kFrameHeaderSize = 2;

enum class FrameStatus {
    complete,        // `frame` holds one whole frame (header + payload); it was removed from `buffer`
    need_more,       // `buffer` holds less than one frame: wait for more bytes
    invalid_length,  // the header declares a 0-byte payload: the stream cannot be trusted
};

// Takes the first complete frame out of `buffer`, if there is one. Bytes that
// belong to the next frame stay in `buffer`. The returned frame is the
// original bytes, header included, ready to be forwarded unchanged.
FrameStatus take_frame(std::string& buffer, std::string& frame);

// The payload of a complete frame (the frame without its 2-byte header).
std::string frame_payload(const std::string& frame);

// Adds the 2-byte big-endian length header to an ISO 8583 payload.
// Throws std::length_error if the payload is empty or longer than 65,535 bytes.
std::string make_frame(const std::string& payload);

} // namespace payment_gateway

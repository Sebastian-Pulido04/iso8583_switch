#include "gateway_config.hpp"

#include <cstdint>
#include <cstdlib>
#include <string>

namespace payment_gateway {

namespace {

// Accepted range for any configured duration, in milliseconds.
constexpr std::uint64_t kMinMilliseconds = 1;
constexpr std::uint64_t kMaxMilliseconds = 10 * 60 * 1000;   // 10 minutes

// Accepted range for the per-socket output queue limit.
constexpr std::uint64_t kMinQueuedBytes = 64 * 1024;          // above one max frame
constexpr std::uint64_t kMaxQueuedBytes = 64 * 1024 * 1024;

// Strict unsigned decimal parse: digits only, no sign, no spaces, no
// overflow. Returns false for anything else.
bool parse_unsigned(const std::string& text, std::uint64_t& value) {
    if (text.empty() || text.size() > 18) return false;   // 18 digits cannot overflow
    value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return true;
}

// Reads an optional numeric variable. Absent: keep the default. Present but
// invalid or out of range: keep the default and record a warning.
template <typename Apply>
void read_number(const char* (*lookup)(const char*), const char* name, std::uint64_t minimum,
                 std::uint64_t maximum, GatewayConfig& config, Apply apply) {
    const char* raw = lookup(name);
    if (raw == nullptr || *raw == '\0') return;
    std::uint64_t value = 0;
    if (!parse_unsigned(raw, value) || value < minimum || value > maximum) {
        config.warnings.push_back(std::string(name) + " must be a whole number from " +
                                  std::to_string(minimum) + " to " + std::to_string(maximum) +
                                  "; using the default");
        return;
    }
    apply(value);
}

const char* real_environment(const char* name) {
    return std::getenv(name);
}

} // namespace

GatewayConfig load_gateway_config(const char* (*lookup)(const char* name)) {
    GatewayConfig config;

    if (const char* path = lookup("ISO8583_DB_PATH"); path != nullptr && *path != '\0') {
        config.database_path = std::string(path);
    }
    read_number(lookup, "ISO8583_UPSTREAM_TIMEOUT_MS", kMinMilliseconds, kMaxMilliseconds, config,
                [&](std::uint64_t ms) {
                    config.upstream_timeout = std::chrono::milliseconds(static_cast<long long>(ms));
                });
    read_number(lookup, "ISO8583_DB_BUSY_TIMEOUT_MS", kMinMilliseconds, kMaxMilliseconds, config,
                [&](std::uint64_t ms) {
                    config.database_busy_timeout = std::chrono::milliseconds(static_cast<long long>(ms));
                });
    read_number(lookup, "ISO8583_MAX_QUEUED_BYTES", kMinQueuedBytes, kMaxQueuedBytes, config,
                [&](std::uint64_t bytes) { config.max_queued_bytes = static_cast<std::size_t>(bytes); });
    return config;
}

const GatewayConfig& gateway_config() {
    // A function-local static is initialized exactly once, even when several
    // worker threads call this at the same time (guaranteed since C++11).
    static const GatewayConfig config = load_gateway_config(real_environment);
    return config;
}

} // namespace payment_gateway

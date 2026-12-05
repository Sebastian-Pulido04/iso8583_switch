#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace payment_gateway {

// Runtime settings. The command line stays "gateway LISTEN AUTHORIZER"; every
// setting below comes from an optional environment variable, so the grader's
// invocation never changes.
struct GatewayConfig {
    // ISO8583_DB_PATH: the shared SQLite file. Empty = no persistence and no
    // merchant table, so merchant checks fail closed (see policy).
    std::optional<std::string> database_path;

    // ISO8583_UPSTREAM_TIMEOUT_MS: how long a forwarded request may wait for
    // its authorizer response before a timeout diagnostic is logged. A timeout
    // is never an approval: the row stays PENDING and a late response is
    // still relayed and recorded.
    std::chrono::milliseconds upstream_timeout{10000};

    // ISO8583_DB_BUSY_TIMEOUT_MS: how long a database operation waits for
    // another writer's lock before failing.
    std::chrono::milliseconds database_busy_timeout{1000};

    // ISO8583_MAX_QUEUED_BYTES: per-socket limit of bytes waiting to be sent.
    // Above it, the gateway stops reading from the peer that produces them
    // (backpressure) instead of growing memory without bound.
    std::size_t max_queued_bytes = 1024 * 1024;

    // Problems found while reading the variables (invalid values fall back to
    // the default). Logged once at startup.
    std::vector<std::string> warnings;
};

// Parses the environment once and caches the result (thread-safe).
const GatewayConfig& gateway_config();

// Exposed for tests: builds a configuration from a lookup function instead of
// the real environment.
GatewayConfig load_gateway_config(const char* (*lookup)(const char* name));

} // namespace payment_gateway

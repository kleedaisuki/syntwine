#pragma once

#include <map>
#include <memory>
#include <string>

namespace syntwine::telemetry {

struct Response {
    long code = 0;
    std::string body;
    bool truncated = false;
};

// A single factory exported by the wheel's private HTTP extension.
// The sink resolves it at construction; flushing requires no Python calls.
struct Http {
    using Headers = std::map<std::string, std::string>;

    virtual ~Http() = default;
    virtual Response send(const std::string& url, const std::string& payload) = 0;
};

struct Transport {
    std::unique_ptr<Http> (*connect)(const Http::Headers&, double);
};

inline constexpr char transport_name[] = "syntwine._http._transport";

} // namespace syntwine::telemetry

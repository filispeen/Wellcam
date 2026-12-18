#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace wellcam
{
    struct DiscoveredService
    {
        std::string host;
        uint16_t port = 0;
    };

    // Parses an RFC 6762 mDNS response for _wellcam._tcp.local (PTR/SRV/A).
    // If an SRV record is found without a matching A record, fallbackHost is used when non-empty.
    bool ParseMdnsResponse(const uint8_t* data, size_t size, const std::string& fallbackHost, DiscoveredService& out);

    // Sends an mDNS PTR query for _wellcam._tcp.local and waits up to timeoutMs for a response.
    bool DiscoverWellcamMdns(int timeoutMs, DiscoveredService& out);
}

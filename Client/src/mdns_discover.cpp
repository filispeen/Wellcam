#include "mdns_discover.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <chrono>
#endif

namespace wellcam
{
    namespace
    {
        constexpr uint16_t DnsTypeA = 1;
        constexpr uint16_t DnsTypePtr = 12;
        constexpr uint16_t DnsTypeSrv = 33;

        uint16_t ReadBe16(const uint8_t* p)
        {
            return static_cast<uint16_t>((p[0] << 8) | p[1]);
        }

        std::string ToLower(std::string text)
        {
            for (char& c : text)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return text;
        }

        bool EndsWith(const std::string& text, const std::string& suffix)
        {
            return text.size() >= suffix.size() &&
                   text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
        }

        bool ReadDnsName(const uint8_t* packet, size_t size, size_t& offset, std::string& out)
        {
            out.clear();
            size_t pos = offset;
            bool jumped = false;
            size_t nextOffset = offset;
            int hops = 0;

            while (pos < size)
            {
                const uint8_t len = packet[pos];
                if (len == 0)
                {
                    if (!jumped) nextOffset = pos + 1;
                    offset = nextOffset;
                    return true;
                }
                if ((len & 0xC0) == 0xC0)
                {
                    if (pos + 1 >= size) return false;
                    if (++hops > 16) return false;
                    const size_t ptr = static_cast<size_t>(((len & 0x3F) << 8) | packet[pos + 1]);
                    if (ptr >= size) return false;
                    if (!jumped) nextOffset = pos + 2;
                    jumped = true;
                    pos = ptr;
                    continue;
                }
                if ((len & 0xC0) != 0) return false;
                ++pos;
                if (pos + len > size) return false;
                if (!out.empty()) out.push_back('.');
                out.append(reinterpret_cast<const char*>(packet + pos), len);
                pos += len;
            }
            return false;
        }

        std::string FormatIpv4(const uint8_t* p)
        {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
            return buf;
        }

#ifdef _WIN32
        std::vector<uint8_t> BuildWellcamPtrQuery()
        {
            // DNS Header (12 bytes): ID=0, Flags=0, QDCOUNT=1
            std::vector<uint8_t> query = {
                0x00, 0x00, 0x00, 0x00,
                0x00, 0x01, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00
            };
            const char* labels[] = {"_wellcam", "_tcp", "local"};
            for (const char* label : labels)
            {
                const size_t len = std::strlen(label);
                query.push_back(static_cast<uint8_t>(len));
                query.insert(query.end(), label, label + len);
            }
            query.push_back(0x00);
            // QTYPE = PTR (12)
            query.push_back(0x00);
            query.push_back(0x0C);
            // QCLASS = IN (1) | QU unicast-response bit (0x8000)
            query.push_back(0x80);
            query.push_back(0x01);
            return query;
        }
#endif
    }

    bool ParseMdnsResponse(const uint8_t* data, size_t size, const std::string& fallbackHost, DiscoveredService& out)
    {
        if (!data || size < 12) return false;

        const uint16_t flags = ReadBe16(data + 2);
        if ((flags & 0x8000u) == 0) return false; // Must be a DNS response

        const uint16_t qdcount = ReadBe16(data + 4);
        const uint16_t ancount = ReadBe16(data + 6);
        const uint16_t nscount = ReadBe16(data + 8);
        const uint16_t arcount = ReadBe16(data + 10);

        size_t pos = 12;
        std::string name;
        for (uint16_t i = 0; i < qdcount; ++i)
        {
            if (!ReadDnsName(data, size, pos, name)) return false;
            if (pos + 4 > size) return false;
            pos += 4;
        }

        struct SrvRecord
        {
            std::string serviceName;
            std::string target;
            uint16_t port = 0;
        };

        std::vector<std::string> ptrInstances;
        std::vector<SrvRecord> srvs;
        std::map<std::string, std::string> hosts;

        const uint32_t totalRecords = static_cast<uint32_t>(ancount) + nscount + arcount;
        for (uint32_t i = 0; i < totalRecords; ++i)
        {
            if (!ReadDnsName(data, size, pos, name)) break;
            if (pos + 10 > size) break;

            const uint16_t type = ReadBe16(data + pos);
            const uint16_t rdlength = ReadBe16(data + pos + 8);
            pos += 10;
            if (pos + rdlength > size) break;

            const size_t rdataStart = pos;
            const std::string lowerName = ToLower(name);

            if (type == DnsTypePtr && lowerName == "_wellcam._tcp.local")
            {
                size_t p = rdataStart;
                std::string instance;
                if (ReadDnsName(data, size, p, instance))
                    ptrInstances.push_back(ToLower(instance));
            }
            else if (type == DnsTypeSrv && rdlength >= 6)
            {
                const uint16_t port = ReadBe16(data + rdataStart + 4);
                size_t p = rdataStart + 6;
                std::string target;
                if (ReadDnsName(data, size, p, target) && port > 0)
                    srvs.push_back({lowerName, ToLower(target), port});
            }
            else if (type == DnsTypeA && rdlength == 4)
            {
                hosts[lowerName] = FormatIpv4(data + rdataStart);
            }

            pos = rdataStart + rdlength;
        }

        for (const auto& srv : srvs)
        {
            const bool matchesPtr = std::find(ptrInstances.begin(), ptrInstances.end(), srv.serviceName) != ptrInstances.end();
            const bool matchesSuffix = EndsWith(srv.serviceName, "._wellcam._tcp.local");
            if (!matchesPtr && !matchesSuffix) continue;

            const auto it = hosts.find(srv.target);
            if (it != hosts.end())
            {
                out.host = it->second;
                out.port = srv.port;
                return true;
            }
            if (!fallbackHost.empty())
            {
                out.host = fallbackHost;
                out.port = srv.port;
                return true;
            }
        }

        return false;
    }

    bool DiscoverWellcamMdns(int timeoutMs, DiscoveredService& out)
    {
#ifndef _WIN32
        (void)timeoutMs;
        (void)out;
        return false;
#else
        SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) return false;

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = INADDR_ANY;
        local.sin_port = 0;
        if (bind(sock, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0)
        {
            closesocket(sock);
            return false;
        }

        sockaddr_in mcast{};
        mcast.sin_family = AF_INET;
        mcast.sin_port = htons(5353);
        inet_pton(AF_INET, "224.0.0.251", &mcast.sin_addr);

        const std::vector<uint8_t> query = BuildWellcamPtrQuery();
        auto sendQuery = [&] {
            sendto(sock, reinterpret_cast<const char*>(query.data()), static_cast<int>(query.size()), 0,
                   reinterpret_cast<const sockaddr*>(&mcast), sizeof(mcast));
        };

        sendQuery();

        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        const auto deadline = start + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 2000);
        bool retried = false;
        uint8_t buf[2048];

        while (Clock::now() < deadline)
        {
            const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (remainingMs <= 0) break;

            if (!retried && remainingMs < (timeoutMs / 2))
            {
                sendQuery();
                retried = true;
            }

            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(sock, &readable);
            const long waitMs = std::min<long>(static_cast<long>(remainingMs), 250);
            timeval tv{waitMs / 1000, (waitMs % 1000) * 1000};
            const int ready = select(0, &readable, nullptr, nullptr, &tv);
            if (ready <= 0) continue;

            sockaddr_in sender{};
            int senderLen = sizeof(sender);
            const int received = recvfrom(sock, reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
                                          reinterpret_cast<sockaddr*>(&sender), &senderLen);
            if (received <= 0) continue;

            char ipBuf[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &sender.sin_addr, ipBuf, sizeof(ipBuf));
            if (ParseMdnsResponse(buf, static_cast<size_t>(received), ipBuf, out))
            {
                closesocket(sock);
                return true;
            }
        }

        closesocket(sock);
        return false;
#endif
    }
}

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <cmath>
#include <limits>

#include "control.h"
#include "latency_stats.h"
#include "mdns_discover.h"
#include "nv12_utils.h"
#include "protocol.h"

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* expr, int line)
    {
        if (!condition)
        {
            std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
            ++g_failures;
        }
    }

#define CHECK(cond) Check((cond), #cond, __LINE__)

    void AppendBe16(std::vector<uint8_t>& out, uint16_t v)
    {
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(v & 0xFF));
    }

    void AppendBe32(std::vector<uint8_t>& out, uint32_t v)
    {
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(v & 0xFF));
    }

    void AppendBe64(std::vector<uint8_t>& out, uint64_t v)
    {
        AppendBe32(out, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
        AppendBe32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    }

    void AppendDnsLabel(std::vector<uint8_t>& out, const char* label)
    {
        const size_t len = std::strlen(label);
        out.push_back(static_cast<uint8_t>(len));
        out.insert(out.end(), label, label + len);
    }

    std::vector<uint8_t> MakeHeader(uint8_t codec, uint16_t w, uint16_t h, uint16_t fps, uint16_t rot)
    {
        std::vector<uint8_t> out = {'W', 'C', 'A', 'M', 2, codec};
        AppendBe16(out, w);
        AppendBe16(out, h);
        AppendBe16(out, fps);
        AppendBe16(out, rot);
        return out;
    }

    std::vector<uint8_t> MakePacket(uint8_t type, uint8_t flags, uint64_t pts, const std::vector<uint8_t>& payload)
    {
        std::vector<uint8_t> out;
        out.push_back(type);
        out.push_back(flags);
        AppendBe64(out, pts);
        AppendBe32(out, static_cast<uint32_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    }

    void TestBuildCommand()
    {
        const std::vector<uint8_t> cmd = wellcam::BuildCommand(wellcam::CommandStateRequest, "{}");
        CHECK(cmd.size() == 9);
        CHECK(cmd[0] == 'W' && cmd[1] == 'C' && cmd[2] == 'M' && cmd[3] == 'D');
        CHECK(cmd[4] == wellcam::CommandStateRequest);
        CHECK(cmd[5] == 0 && cmd[6] == 2);
        CHECK(cmd[7] == '{' && cmd[8] == '}');
    }

    void TestStreamParserSyncAndPackets()
    {
        std::vector<wellcam::StreamHeader> headers;
        struct CapturedPacket
        {
            wellcam::PacketType type;
            bool keyframe;
            uint8_t orientation;
            uint64_t pts;
            std::vector<uint8_t> data;
        };
        std::vector<CapturedPacket> packets;

        wellcam::StreamParser parser(
            [&](const wellcam::StreamHeader& h) { headers.push_back(h); },
            [&](const wellcam::Packet& p) {
                packets.push_back({p.type, p.keyframe, p.orientation, p.pts,
                                   std::vector<uint8_t>(p.data, p.data + p.size)});
            });

        std::vector<uint8_t> stream = {0xAA, 0xBB, 'W', 'C', 0x00}; // 5 bytes garbage
        const auto h1 = MakeHeader(1, 1920, 1080, 60, 90);
        const auto p1 = MakePacket(0, 0, 0, {0x00, 0x00, 0x00, 0x01, 0x67});
        const auto p2 = MakePacket(1, 1 | (3 << 1), 123456789ULL, {0xDE, 0xAD, 0xBE, 0xEF});
        const auto h2 = MakeHeader(2, 1280, 720, 30, 270); // mid-stream header resync
        const std::string stateStr = R"({"v":1})";
        const auto p3 = MakePacket(2, 0, 0, std::vector<uint8_t>(stateStr.begin(), stateStr.end()));

        stream.insert(stream.end(), h1.begin(), h1.end());
        stream.insert(stream.end(), p1.begin(), p1.end());
        stream.insert(stream.end(), p2.begin(), p2.end());
        stream.insert(stream.end(), h2.begin(), h2.end());
        stream.insert(stream.end(), p3.begin(), p3.end());

        // Feed byte-by-byte to verify streaming/fragmentation handling
        for (uint8_t b : stream)
        {
            parser.Feed(&b, 1);
        }

        CHECK(parser.SkippedBytes() == 5);
        CHECK(headers.size() == 2);
        CHECK(headers[0].codec == wellcam::Codec::H264);
        CHECK(headers[0].width == 1920 && headers[0].height == 1080);
        CHECK(headers[0].fps == 60 && headers[0].rotation == 90);

        CHECK(headers[1].codec == wellcam::Codec::H265);
        CHECK(headers[1].width == 1280 && headers[1].height == 720);
        CHECK(headers[1].fps == 30 && headers[1].rotation == 270);

        CHECK(packets.size() == 3);
        CHECK(packets[0].type == wellcam::PacketType::Config);
        CHECK(!packets[0].keyframe);
        CHECK(packets[0].data.size() == 5);

        CHECK(packets[1].type == wellcam::PacketType::Frame);
        CHECK(packets[1].keyframe);
        CHECK(packets[1].orientation == 3);
        CHECK(packets[1].pts == 123456789ULL);
        CHECK(packets[1].data.size() == 4);

        CHECK(packets[2].type == wellcam::PacketType::State);
        CHECK(std::string(packets[2].data.begin(), packets[2].data.end()) == stateStr);
    }

    void TestControllerStateAndCommands()
    {
        wellcam::Controller controller;

        const std::string stateJson = R"JSON({
            "v": 1,
            "cameras": ["Back (ID 0)", "Front (ID 1)"],
            "camera": "Back (ID 0)",
            "resolutions": [
                {"ratio": "16:9", "sizes": ["1920x1080", "1280x720"]},
                {"ratio": "4:3", "sizes": ["1600x1200"]}
            ],
            "resolution": "1920x1080",
            "fpsList": [30, 60],
            "fps": 30,
            "codecs": ["H.264", "H.265"],
            "codec": "H.264",
            "autoBitrate": true,
            "constantBitrate": true,
            "bitrate": "12.4",
            "max": "18.7",
            "min": "6.2",
            "shutter": {"manual": false, "ns": 16666667, "minNs": 100000, "maxNs": 500000000},
            "iso": {"manual": false, "value": 400, "min": 50, "max": 3200},
            "zoom": {"value": 1.5, "max": 8.0},
            "torch": {"available": true, "on": false}
        })JSON";

        CHECK(controller.OnState(reinterpret_cast<const uint8_t*>(stateJson.data()), stateJson.size()));
        CHECK(!controller.OnState(reinterpret_cast<const uint8_t*>(stateJson.data()), stateJson.size()));

        std::vector<uint8_t> out;
        std::string msg;
        controller.Handle("show", out, msg);
        CHECK(out.empty());
        CHECK(msg.find("16:9: 1920x1080, 1280x720") != std::string::npos);
        CHECK(msg.find("4:3: 1600x1200") != std::string::npos);
        CHECK(msg.find("zoom: 1.50x (1.0x to 8.0x)") != std::string::npos);
        CHECK(msg.find("torch: off") != std::string::npos);

        // Valid resolution
        out.clear();
        msg.clear();
        controller.Handle("resolution 1280x720", out, msg);
        CHECK(msg.empty());
        CHECK(out.size() > 7);
        CHECK(out[4] == wellcam::CommandSet);
        const std::string resPayload(out.begin() + 7, out.end());
        CHECK(resPayload.find("1280x720") != std::string::npos);

        // Invalid resolution rejected against state
        out.clear();
        msg.clear();
        controller.Handle("resolution 640x480", out, msg);
        CHECK(out.empty());
        CHECK(msg.find("Unknown resolution") != std::string::npos);

        // Shutter fraction parsing
        out.clear();
        msg.clear();
        controller.Handle("shutter 1/120", out, msg);
        CHECK(msg.empty());
        const std::string shutterPayload(out.begin() + 7, out.end());
        CHECK(shutterPayload.find("\"shutterManual\":true") != std::string::npos);
        CHECK(shutterPayload.find("8333333") != std::string::npos);

        // Shutter auto
        out.clear();
        msg.clear();
        controller.Handle("shutter auto", out, msg);
        CHECK(msg.empty());
        const std::string shutterAuto(out.begin() + 7, out.end());
        CHECK(shutterAuto.find("\"shutterManual\":false") != std::string::npos);

        // ISO manual and invalid
        out.clear();
        msg.clear();
        controller.Handle("iso 800", out, msg);
        CHECK(msg.empty());
        const std::string isoPayload(out.begin() + 7, out.end());
        CHECK(isoPayload.find("\"iso\":800") != std::string::npos);

        out.clear();
        msg.clear();
        controller.Handle("iso -10", out, msg);
        CHECK(out.empty());
        CHECK(msg.find("Usage: iso") != std::string::npos);

        // Zoom valid, below 1.0, and above max
        out.clear();
        msg.clear();
        controller.Handle("zoom 2.5", out, msg);
        CHECK(msg.empty());
        const std::string zoomPayload(out.begin() + 7, out.end());
        CHECK(zoomPayload.find("\"zoom\":2.5") != std::string::npos);

        out.clear();
        msg.clear();
        controller.Handle("zoom 0.5", out, msg);
        CHECK(out.empty());
        CHECK(msg.find("Usage: zoom") != std::string::npos);

        out.clear();
        msg.clear();
        controller.Handle("zoom 10.0", out, msg);
        CHECK(out.empty());
        CHECK(msg.find("Zoom out of range") != std::string::npos);

        // Torch on / off
        out.clear();
        msg.clear();
        controller.Handle("torch on", out, msg);
        CHECK(msg.empty());
        const std::string torchOn(out.begin() + 7, out.end());
        CHECK(torchOn.find("\"torch\":true") != std::string::npos);

        out.clear();
        msg.clear();
        controller.Handle("torch off", out, msg);
        CHECK(msg.empty());
        const std::string torchOff(out.begin() + 7, out.end());
        CHECK(torchOff.find("\"torch\":false") != std::string::npos);

        // Torch unavailable camera
        const std::string frontState = R"JSON({"v": 1, "torch": {"available": false, "on": false}})JSON";
        controller.OnState(reinterpret_cast<const uint8_t*>(frontState.data()), frontState.size());
        out.clear();
        msg.clear();
        controller.Handle("torch on", out, msg);
        CHECK(out.empty());
        CHECK(msg.find("not available") != std::string::npos);

        // Camera name with spaces (restore full state)
        controller.OnState(reinterpret_cast<const uint8_t*>(stateJson.data()), stateJson.size());
        out.clear();
        msg.clear();
        controller.Handle("camera Front (ID 1)", out, msg);
        CHECK(msg.empty());
        const std::string camPayload(out.begin() + 7, out.end());
        CHECK(camPayload.find("Front (ID 1)") != std::string::npos);
    }

    void TestMdnsParser()
    {
        // Build an RFC 6762 mDNS response with PTR, SRV, and A records using DNS compression pointers.
        std::vector<uint8_t> pkt;
        AppendBe16(pkt, 0);      // ID
        AppendBe16(pkt, 0x8400); // Flags: Response + Authoritative
        AppendBe16(pkt, 0);      // QDCOUNT
        AppendBe16(pkt, 1);      // ANCOUNT (PTR)
        AppendBe16(pkt, 0);      // NSCOUNT
        AppendBe16(pkt, 2);      // ARCOUNT (SRV + A)

        // Offset 12: _wellcam._tcp.local
        const size_t serviceOffset = pkt.size();
        AppendDnsLabel(pkt, "_wellcam");
        AppendDnsLabel(pkt, "_tcp");
        AppendDnsLabel(pkt, "local");
        pkt.push_back(0x00);

        AppendBe16(pkt, 12); // TYPE = PTR
        AppendBe16(pkt, 1);  // CLASS = IN
        AppendBe32(pkt, 120);
        // RDATA: "Wellcam" + pointer to serviceOffset
        const size_t ptrRdataLenPos = pkt.size();
        AppendBe16(pkt, 0);
        const size_t instanceOffset = pkt.size();
        AppendDnsLabel(pkt, "Wellcam");
        AppendBe16(pkt, static_cast<uint16_t>(0xC000u | serviceOffset));
        const uint16_t ptrRdataLen = static_cast<uint16_t>(pkt.size() - instanceOffset);
        pkt[ptrRdataLenPos] = static_cast<uint8_t>(ptrRdataLen >> 8);
        pkt[ptrRdataLenPos + 1] = static_cast<uint8_t>(ptrRdataLen & 0xFF);

        // Additional 1: SRV for Wellcam._wellcam._tcp.local -> android-phone.local:11203
        AppendBe16(pkt, static_cast<uint16_t>(0xC000u | instanceOffset));
        AppendBe16(pkt, 33); // TYPE = SRV
        AppendBe16(pkt, 1);  // CLASS = IN
        AppendBe32(pkt, 120);
        const size_t srvRdataLenPos = pkt.size();
        AppendBe16(pkt, 0);
        const size_t srvRdataStart = pkt.size();
        AppendBe16(pkt, 0);     // priority
        AppendBe16(pkt, 0);     // weight
        AppendBe16(pkt, 11203); // port
        const size_t targetOffset = pkt.size();
        AppendDnsLabel(pkt, "android-phone");
        AppendDnsLabel(pkt, "local");
        pkt.push_back(0x00);
        const uint16_t srvRdataLen = static_cast<uint16_t>(pkt.size() - srvRdataStart);
        pkt[srvRdataLenPos] = static_cast<uint8_t>(srvRdataLen >> 8);
        pkt[srvRdataLenPos + 1] = static_cast<uint8_t>(srvRdataLen & 0xFF);

        // Snapshot without A record to test fallbackHost
        std::vector<uint8_t> pktNoA = pkt;
        pktNoA[11] = 1; // ARCOUNT = 1 (only SRV)

        // Additional 2: A record for android-phone.local -> 192.168.1.42
        AppendBe16(pkt, static_cast<uint16_t>(0xC000u | targetOffset));
        AppendBe16(pkt, 1); // TYPE = A
        AppendBe16(pkt, 1); // CLASS = IN
        AppendBe32(pkt, 120);
        AppendBe16(pkt, 4);
        pkt.push_back(192);
        pkt.push_back(168);
        pkt.push_back(1);
        pkt.push_back(42);

        wellcam::DiscoveredService found;
        CHECK(wellcam::ParseMdnsResponse(pkt.data(), pkt.size(), "10.0.0.1", found));
        CHECK(found.host == "192.168.1.42");
        CHECK(found.port == 11203);

        wellcam::DiscoveredService fallbackFound;
        CHECK(wellcam::ParseMdnsResponse(pktNoA.data(), pktNoA.size(), "10.0.0.55", fallbackFound));
        CHECK(fallbackFound.host == "10.0.0.55");
        CHECK(fallbackFound.port == 11203);

        // Query packet (QR=0) must be ignored
        std::vector<uint8_t> query = pkt;
        query[2] = 0x00;
        query[3] = 0x00;
        wellcam::DiscoveredService ignored;
        CHECK(!wellcam::ParseMdnsResponse(query.data(), query.size(), "10.0.0.1", ignored));
    }

    void TestLatencyWindow()
    {
        wellcam::LatencyWindow window(16);

        // Empty window protection
        const auto empty = window.Summary();
        CHECK(empty.count == 0);
        CHECK(empty.minMs == 0.0);
        CHECK(empty.avgMs == 0.0);
        CHECK(empty.p50Ms == 0.0);
        CHECK(empty.p95Ms == 0.0);
        CHECK(empty.maxMs == 0.0);

        // Invalid values ignored
        window.Record(-1.5);
        window.Record(std::numeric_limits<double>::quiet_NaN());
        window.Record(std::numeric_limits<double>::infinity());
        CHECK(window.Count() == 0);

        // Single sample
        window.Record(3.25);
        const auto single = window.Summary();
        CHECK(single.count == 1);
        CHECK(std::fabs(single.minMs - 3.25) < 1e-9);
        CHECK(std::fabs(single.avgMs - 3.25) < 1e-9);
        CHECK(std::fabs(single.p50Ms - 3.25) < 1e-9);
        CHECK(std::fabs(single.p95Ms - 3.25) < 1e-9);
        CHECK(std::fabs(single.maxMs - 3.25) < 1e-9);

        // Reset clears window
        window.Reset();
        CHECK(window.Count() == 0);
        CHECK(window.Summary().count == 0);

        // 100 unsorted samples: 1.0 .. 100.0
        for (int i = 100; i >= 1; --i)
        {
            window.Record(static_cast<double>(i));
        }
        const auto stats = window.Summary();
        CHECK(stats.count == 100);
        CHECK(std::fabs(stats.minMs - 1.0) < 1e-9);
        CHECK(std::fabs(stats.avgMs - 50.5) < 1e-9);
        CHECK(std::fabs(stats.p50Ms - 50.0) < 1e-9);
        CHECK(std::fabs(stats.p95Ms - 95.0) < 1e-9);
        CHECK(std::fabs(stats.maxMs - 100.0) < 1e-9);
    }

    void TestDirectNv12CopyAndRotate()
    {
        // Packed 4x4 NV12 copy
        const uint32_t w = 4;
        const uint32_t h = 4;
        std::vector<uint8_t> srcY(w * h);
        for (size_t i = 0; i < srcY.size(); ++i) srcY[i] = static_cast<uint8_t>(16 + i);
        std::vector<uint8_t> srcUV(w * (h / 2));
        for (size_t i = 0; i < srcUV.size(); ++i) srcUV[i] = static_cast<uint8_t>(100 + i);

        std::vector<uint8_t> dst(w * h + w * h / 2, 0);
        CHECK(wellcam::CopyNv12Planes(srcY.data(), static_cast<int>(w), srcUV.data(), static_cast<int>(w), w, h, dst.data()));
        CHECK(std::memcmp(dst.data(), srcY.data(), srcY.size()) == 0);
        CHECK(std::memcmp(dst.data() + w * h, srcUV.data(), srcUV.size()) == 0);

        // Padded stride (e.g., D3D11VA aligned pitch = 8 for width = 4)
        const int paddedStride = 8;
        std::vector<uint8_t> paddedY(static_cast<size_t>(paddedStride) * h, 0xFF);
        std::vector<uint8_t> paddedUV(static_cast<size_t>(paddedStride) * (h / 2), 0xEE);
        for (uint32_t y = 0; y < h; ++y)
            std::memcpy(paddedY.data() + static_cast<size_t>(y) * paddedStride, srcY.data() + y * w, w);
        for (uint32_t y = 0; y < h / 2; ++y)
            std::memcpy(paddedUV.data() + static_cast<size_t>(y) * paddedStride, srcUV.data() + y * w, w);

        std::vector<uint8_t> dstPadded(w * h + w * h / 2, 0);
        CHECK(wellcam::CopyNv12Planes(paddedY.data(), paddedStride, paddedUV.data(), paddedStride, w, h, dstPadded.data()));
        CHECK(dstPadded == dst);

        // Invalid dimensions / strides rejected
        CHECK(!wellcam::CopyNv12Planes(srcY.data(), 3, srcUV.data(), 4, 3, 4, dst.data()));
        CHECK(!wellcam::CopyNv12Planes(srcY.data(), 4, srcUV.data(), 4, 4, 3, dst.data()));
        CHECK(!wellcam::CopyNv12Planes(srcY.data(), 2, srcUV.data(), 4, 4, 4, dst.data()));
        CHECK(!wellcam::CopyNv12Planes(nullptr, 4, srcUV.data(), 4, 4, 4, dst.data()));

        // Strided RotatePlane 90 degrees on 2x2 plane inside stride=4
        const uint8_t src2x2[8] = {
            1, 2, 99, 99,
            3, 4, 99, 99
        };
        uint8_t rot90[4] = {};
        wellcam::RotatePlane<uint8_t>(src2x2, 4, 2, 2, 90, rot90, 2);
        // 90 deg CW: [1,2; 3,4] -> [3,1; 4,2]
        CHECK(rot90[0] == 3 && rot90[1] == 1 && rot90[2] == 4 && rot90[3] == 2);

        uint8_t rot180[4] = {};
        wellcam::RotatePlane<uint8_t>(src2x2, 4, 2, 2, 180, rot180, 2);
        CHECK(rot180[0] == 4 && rot180[1] == 3 && rot180[2] == 2 && rot180[3] == 1);

        uint8_t rot270[4] = {};
        wellcam::RotatePlane<uint8_t>(src2x2, 4, 2, 2, 270, rot270, 2);
        CHECK(rot270[0] == 2 && rot270[1] == 4 && rot270[2] == 1 && rot270[3] == 3);
    }
}

int main()
{
    TestBuildCommand();
    TestStreamParserSyncAndPackets();
    TestControllerStateAndCommands();
    TestMdnsParser();
    TestLatencyWindow();
    TestDirectNv12CopyAndRotate();
    if (g_failures > 0)
    {
        std::fprintf(stderr, "%d check(s) failed.\n", g_failures);
        return 1;
    }
    std::printf("All wellcam_tests passed.\n");
    return 0;
}

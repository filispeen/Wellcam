#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "control.h"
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
            "iso": {"manual": false, "value": 400, "min": 50, "max": 3200}
        })JSON";

        CHECK(controller.OnState(reinterpret_cast<const uint8_t*>(stateJson.data()), stateJson.size()));
        CHECK(!controller.OnState(reinterpret_cast<const uint8_t*>(stateJson.data()), stateJson.size()));

        std::vector<uint8_t> out;
        std::string msg;
        controller.Handle("show", out, msg);
        CHECK(out.empty());
        CHECK(msg.find("16:9: 1920x1080, 1280x720") != std::string::npos);
        CHECK(msg.find("4:3: 1600x1200") != std::string::npos);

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

        // Camera name with spaces
        out.clear();
        msg.clear();
        controller.Handle("camera Front (ID 1)", out, msg);
        CHECK(msg.empty());
        const std::string camPayload(out.begin() + 7, out.end());
        CHECK(camPayload.find("Front (ID 1)") != std::string::npos);
    }
}

int main()
{
    TestBuildCommand();
    TestStreamParserSyncAndPackets();
    TestControllerStateAndCommands();
    if (g_failures > 0)
    {
        std::fprintf(stderr, "%d check(s) failed.\n", g_failures);
        return 1;
    }
    std::printf("All wellcam_tests passed.\n");
    return 0;
}

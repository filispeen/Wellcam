#pragma once

#include <cstdint>
#include <vector>

#include "FrameBridge.h"

struct AVFrame;
struct SwsContext;

namespace wellcam
{
    struct RenderTimings
    {
        double renderMs = 0.0;
        double bridgeWriteMs = 0.0;
        bool directNv12 = false;
    };

    class Renderer
    {
    public:
        Renderer(FrameBridge::Writer& writer, uint32_t forcedWidth, uint32_t forcedHeight);
        Renderer(const Renderer&) = delete;
        Renderer& operator=(const Renderer&) = delete;
        ~Renderer();

        void SetRotation(int degrees);
        bool Present(const AVFrame& frame, RenderTimings* timings = nullptr);
        uint32_t OutputWidth() const { return lockedWidth_; }
        uint32_t OutputHeight() const { return lockedHeight_; }

    private:
        void LockOutput(uint32_t width, uint32_t height);
        bool EnsureSwsContext(const AVFrame& frame, uint32_t dstWidth, uint32_t dstHeight);

        FrameBridge::Writer& writer_;
        int rotation_ = 0;
        uint32_t lockedWidth_ = 0;
        uint32_t lockedHeight_ = 0;
        uint64_t layoutKey_ = 0;
        SwsContext* convert_ = nullptr;
        int lastColorspace_ = -1;
        int lastColorRange_ = -1;
        std::vector<uint8_t> converted_;
        std::vector<uint8_t> canvas_;
    };
}

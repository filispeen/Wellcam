#include "renderer.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>

#include "nv12_utils.h"

extern "C"
{
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace wellcam
{
    namespace
    {
        int Coefficients(const AVFrame& frame)
        {
            switch (frame.colorspace)
            {
            case AVCOL_SPC_BT709:
                return SWS_CS_ITU709;
            case AVCOL_SPC_BT470BG:
            case AVCOL_SPC_SMPTE170M:
                return SWS_CS_ITU601;
            case AVCOL_SPC_BT2020_NCL:
            case AVCOL_SPC_BT2020_CL:
                return SWS_CS_BT2020;
            default:
                return frame.height >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601;
            }
        }
    }

    Renderer::Renderer(FrameBridge::Writer& writer, uint32_t forcedWidth, uint32_t forcedHeight)
        : writer_(writer)
    {
        if (forcedWidth > 0 && forcedHeight > 0)
            LockOutput(forcedWidth, forcedHeight);
        else
            LockOutput(FrameBridge::DefaultWidth, FrameBridge::DefaultHeight);
    }

    Renderer::~Renderer()
    {
        if (convert_) sws_freeContext(convert_);
    }

    void Renderer::SetRotation(int degrees)
    {
        rotation_ = (((degrees % 360) + 360) % 360) / 90 * 90;
    }

    void Renderer::LockOutput(uint32_t width, uint32_t height)
    {
        if (width == 0 || height == 0) return;
        const double fit = std::min({1.0,
                                     static_cast<double>(FrameBridge::MaxWidth) / width,
                                     static_cast<double>(FrameBridge::MaxHeight) / height});
        lockedWidth_ = std::max<uint32_t>(2, static_cast<uint32_t>(width * fit) & ~1u);
        lockedHeight_ = std::max<uint32_t>(2, static_cast<uint32_t>(height * fit) & ~1u);
    }

    bool Renderer::EnsureSwsContext(const AVFrame& frame, uint32_t dstWidth, uint32_t dstHeight)
    {
        SwsContext* previous = convert_;
        convert_ = sws_getCachedContext(
            convert_, frame.width, frame.height, static_cast<AVPixelFormat>(frame.format),
            static_cast<int>(dstWidth), static_cast<int>(dstHeight), AV_PIX_FMT_NV12, SWS_BILINEAR,
            nullptr, nullptr, nullptr);
        if (!convert_) return false;

        const int cs = Coefficients(frame);
        const int srcRange = frame.color_range == AVCOL_RANGE_JPEG ? 1 : 0;
        if (convert_ != previous || cs != lastColorspace_ || srcRange != lastColorRange_)
        {
            sws_setColorspaceDetails(
                convert_, sws_getCoefficients(cs), srcRange,
                sws_getCoefficients(SWS_CS_ITU709), 0, 0, 1 << 16, 1 << 16);
            lastColorspace_ = cs;
            lastColorRange_ = srcRange;
        }
        return true;
    }

    bool Renderer::Present(const AVFrame& frame, RenderTimings* timings)
    {
        using Clock = std::chrono::steady_clock;
        const auto renderStart = Clock::now();

        const int srcWidth = frame.width;
        const int srcHeight = frame.height;
        if (srcWidth <= 0 || srcHeight <= 0 || frame.format < 0 || lockedWidth_ == 0) return false;

        const bool quarter = rotation_ == 90 || rotation_ == 270;
        const uint32_t rotatedWidth = static_cast<uint32_t>(quarter ? srcHeight : srcWidth);
        const uint32_t rotatedHeight = static_cast<uint32_t>(quarter ? srcWidth : srcHeight);

        const double factor = std::min(static_cast<double>(lockedWidth_) / rotatedWidth,
                                       static_cast<double>(lockedHeight_) / rotatedHeight);
        const uint32_t fitWidth = std::max<uint32_t>(2, static_cast<uint32_t>(rotatedWidth * factor) & ~1u);
        const uint32_t fitHeight = std::max<uint32_t>(2, static_cast<uint32_t>(rotatedHeight * factor) & ~1u);
        const uint32_t offsetX = ((lockedWidth_ - std::min(fitWidth, lockedWidth_)) / 2) & ~1u;
        const uint32_t offsetY = ((lockedHeight_ - std::min(fitHeight, lockedHeight_)) / 2) & ~1u;

        const uint32_t preWidth = quarter ? fitHeight : fitWidth;
        const uint32_t preHeight = quarter ? fitWidth : fitHeight;

        const bool directNv12 =
            frame.format == AV_PIX_FMT_NV12 &&
            static_cast<uint32_t>(srcWidth) == preWidth &&
            static_cast<uint32_t>(srcHeight) == preHeight &&
            frame.color_range != AVCOL_RANGE_JPEG &&
            frame.data[0] != nullptr &&
            frame.data[1] != nullptr &&
            frame.linesize[0] >= static_cast<int>(preWidth) &&
            frame.linesize[1] >= static_cast<int>(preWidth) &&
            (frame.linesize[1] & 1) == 0;

        const size_t canvasLuma = static_cast<size_t>(lockedWidth_) * lockedHeight_;
        const size_t canvasBytes = canvasLuma + canvasLuma / 2;

        // Fast path: 0-degree full-frame writes directly into FrameBridge shared memory
        // without touching intermediate converted_ or canvas_ buffers.
        if (rotation_ == 0 && preWidth == lockedWidth_ && preHeight == lockedHeight_)
        {
            layoutKey_ = (static_cast<uint64_t>(fitWidth) << 32) | fitHeight;
            if (directNv12)
            {
                const auto writeStart = Clock::now();
                const bool ok = writer_.WriteNV12InPlace(
                    lockedWidth_, lockedHeight_,
                    [&](uint8_t* dst, uint32_t) {
                        return CopyNv12Planes(
                            frame.data[0], frame.linesize[0],
                            frame.data[1], frame.linesize[1],
                            lockedWidth_, lockedHeight_, dst);
                    });
                const auto writeEnd = Clock::now();
                if (timings)
                {
                    timings->renderMs = std::chrono::duration<double, std::milli>(writeStart - renderStart).count();
                    timings->bridgeWriteMs = std::chrono::duration<double, std::milli>(writeEnd - writeStart).count();
                    timings->directNv12 = true;
                }
                return ok;
            }

            if (!EnsureSwsContext(frame, lockedWidth_, lockedHeight_)) return false;
            const auto writeStart = Clock::now();
            double swsMs = 0.0;
            const bool ok = writer_.WriteNV12InPlace(
                lockedWidth_, lockedHeight_,
                [&](uint8_t* dst, uint32_t) {
                    const auto swsStart = Clock::now();
                    uint8_t* dstPlanes[4] = {dst, dst + canvasLuma, nullptr, nullptr};
                    const int dstStrides[4] = {static_cast<int>(lockedWidth_), static_cast<int>(lockedWidth_), 0, 0};
                    const int scaled = sws_scale(convert_, frame.data, frame.linesize, 0, srcHeight, dstPlanes, dstStrides);
                    swsMs = std::chrono::duration<double, std::milli>(Clock::now() - swsStart).count();
                    return scaled > 0;
                });
            const auto writeEnd = Clock::now();
            if (timings)
            {
                const double setupMs = std::chrono::duration<double, std::milli>(writeStart - renderStart).count();
                const double writeTotalMs = std::chrono::duration<double, std::milli>(writeEnd - writeStart).count();
                timings->renderMs = setupMs + swsMs;
                timings->bridgeWriteMs = std::max(0.0, writeTotalMs - swsMs);
                timings->directNv12 = false;
            }
            return ok;
        }

        const uint8_t* srcY = nullptr;
        size_t srcYStride = 0;
        const uint16_t* srcUv = nullptr;
        size_t srcUvStride = 0;

        if (directNv12)
        {
            srcY = frame.data[0];
            srcYStride = static_cast<size_t>(frame.linesize[0]);
            srcUv = reinterpret_cast<const uint16_t*>(frame.data[1]);
            srcUvStride = static_cast<size_t>(frame.linesize[1]) / 2;
        }
        else
        {
            if (!EnsureSwsContext(frame, preWidth, preHeight)) return false;
            const size_t preLuma = static_cast<size_t>(preWidth) * preHeight;
            const size_t preBytes = preLuma + preLuma / 2;
            if (converted_.size() != preBytes) converted_.resize(preBytes);

            uint8_t* convertedPlanes[4] = {converted_.data(), converted_.data() + preLuma, nullptr, nullptr};
            const int convertedStrides[4] = {static_cast<int>(preWidth), static_cast<int>(preWidth), 0, 0};
            sws_scale(convert_, frame.data, frame.linesize, 0, srcHeight, convertedPlanes, convertedStrides);

            srcY = converted_.data();
            srcYStride = preWidth;
            srcUv = reinterpret_cast<const uint16_t*>(converted_.data() + preLuma);
            srcUvStride = preWidth / 2;
        }

        const uint64_t key = (static_cast<uint64_t>(fitWidth) << 32) | fitHeight;
        if (canvas_.size() != canvasBytes || layoutKey_ != key)
        {
            canvas_.resize(canvasBytes);
            FillBlackNv12(canvas_.data(), lockedWidth_, lockedHeight_);
            layoutKey_ = key;
        }

        // Rotate Y plane (1 byte per pixel)
        RotatePlane<uint8_t>(
            srcY, srcYStride, preWidth, preHeight, rotation_,
            canvas_.data() + static_cast<size_t>(offsetY) * lockedWidth_ + offsetX, lockedWidth_);

        // Rotate interleaved UV plane (2 bytes per 2x2 chroma sample)
        const uint32_t uvPreWidth = preWidth / 2;
        const uint32_t uvPreHeight = preHeight / 2;
        const size_t uvDstStride = lockedWidth_ / 2;
        auto* dstUv = reinterpret_cast<uint16_t*>(canvas_.data() + canvasLuma);
        RotatePlane<uint16_t>(
            srcUv, srcUvStride, uvPreWidth, uvPreHeight, rotation_,
            dstUv + static_cast<size_t>(offsetY / 2) * uvDstStride + (offsetX / 2), uvDstStride);

        const auto writeStart = Clock::now();
        const bool ok = writer_.WriteNV12(canvas_.data(), lockedWidth_, lockedHeight_);
        const auto writeEnd = Clock::now();
        if (timings)
        {
            timings->renderMs = std::chrono::duration<double, std::milli>(writeStart - renderStart).count();
            timings->bridgeWriteMs = std::chrono::duration<double, std::milli>(writeEnd - writeStart).count();
            timings->directNv12 = directNv12;
        }
        return ok;
    }
}

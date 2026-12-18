#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace wellcam
{
    inline void FillBlackNv12(uint8_t* destination, uint32_t width, uint32_t height)
    {
        if (!destination || width == 0 || height == 0) return;
        const size_t luma = static_cast<size_t>(width) * height;
        std::memset(destination, 16, luma);
        std::memset(destination + luma, 128, luma / 2);
    }

    inline bool CopyNv12Planes(
        const uint8_t* srcY, int srcYStride,
        const uint8_t* srcUV, int srcUVStride,
        uint32_t width, uint32_t height,
        uint8_t* dst)
    {
        if (!srcY || !srcUV || !dst) return false;
        if (width == 0 || height == 0 || (width & 1u) != 0 || (height & 1u) != 0) return false;
        if (srcYStride < static_cast<int>(width) || srcUVStride < static_cast<int>(width)) return false;

        const size_t lumaBytes = static_cast<size_t>(width) * height;
        const size_t chromaHeight = height / 2;

        if (static_cast<uint32_t>(srcYStride) == width)
        {
            std::memcpy(dst, srcY, lumaBytes);
        }
        else
        {
            for (uint32_t y = 0; y < height; ++y)
            {
                std::memcpy(dst + static_cast<size_t>(y) * width,
                            srcY + static_cast<size_t>(y) * static_cast<size_t>(srcYStride),
                            width);
            }
        }

        uint8_t* dstUV = dst + lumaBytes;
        if (static_cast<uint32_t>(srcUVStride) == width)
        {
            std::memcpy(dstUV, srcUV, lumaBytes / 2);
        }
        else
        {
            for (size_t y = 0; y < chromaHeight; ++y)
            {
                std::memcpy(dstUV + y * width,
                            srcUV + y * static_cast<size_t>(srcUVStride),
                            width);
            }
        }
        return true;
    }

    template <typename T>
    inline void RotatePlane(const T* src, size_t srcStride, uint32_t width, uint32_t height,
                            int degrees, T* dst, size_t dstStride)
    {
        if (degrees == 0)
        {
            for (uint32_t y = 0; y < height; ++y)
                std::memcpy(dst + static_cast<size_t>(y) * dstStride,
                            src + static_cast<size_t>(y) * srcStride,
                            static_cast<size_t>(width) * sizeof(T));
            return;
        }

        if (degrees == 180)
        {
            for (uint32_t y = 0; y < height; ++y)
            {
                const T* row = src + static_cast<size_t>(height - 1 - y) * srcStride;
                T* out = dst + static_cast<size_t>(y) * dstStride;
                for (uint32_t x = 0; x < width; ++x) out[x] = row[width - 1 - x];
            }
            return;
        }

        constexpr uint32_t tile = 32;
        for (uint32_t r0 = 0; r0 < width; r0 += tile)
        {
            const uint32_t r1 = std::min(r0 + tile, width);
            for (uint32_t c0 = 0; c0 < height; c0 += tile)
            {
                const uint32_t c1 = std::min(c0 + tile, height);
                if (degrees == 90)
                {
                    for (uint32_t r = r0; r < r1; ++r)
                        for (uint32_t c = c0; c < c1; ++c)
                            dst[static_cast<size_t>(r) * dstStride + c] =
                                src[static_cast<size_t>(height - 1 - c) * srcStride + r];
                }
                else
                {
                    for (uint32_t r = r0; r < r1; ++r)
                        for (uint32_t c = c0; c < c1; ++c)
                            dst[static_cast<size_t>(r) * dstStride + c] =
                                src[static_cast<size_t>(c) * srcStride + (width - 1 - r)];
                }
            }
        }
    }
}

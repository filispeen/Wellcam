#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#pragma comment(lib, "advapi32.lib")
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace FrameBridge
{
    constexpr uint32_t MaxWidth = 3840;
    constexpr uint32_t MaxHeight = 2160;
    constexpr uint32_t BytesPerPixel = 4;
    constexpr uint32_t MaxFrameBytes = MaxWidth * MaxHeight * BytesPerPixel;
    constexpr uint32_t DefaultWidth = 1920;
    constexpr uint32_t DefaultHeight = 1080;
    constexpr uint32_t DefaultFps = 30;
    constexpr uint32_t MinFps = 1;
    constexpr uint32_t MaxFps = 120;

    enum class PixelFormat : uint32_t
    {
        BGRA = 0,
        NV12 = 1
    };

    enum class ReadStatus : uint32_t
    {
        Ok = 0,
        NoFrame = 1,
        FormatMismatch = 2,
        Error = 3
    };

    inline uint32_t FrameByteSize(uint32_t width, uint32_t height, PixelFormat format)
    {
        if (format == PixelFormat::NV12)
        {
            if ((width & 1u) != 0 || (height & 1u) != 0) return 0;
            return width * height / 2 * 3;
        }
        return width * height * BytesPerPixel;
    }

    struct Header
    {
        uint32_t magic;
        uint32_t width;
        uint32_t height;
        uint32_t bytes;
        uint32_t fps;
        uint32_t format;
        uint64_t sequence;
        uint64_t publishTimeUs;
        uint64_t readAgeUs;
        uint64_t readSequence;
        uint64_t reserved;
    };

    static_assert(sizeof(Header) == 64, "FrameBridge::Header must be 64 bytes");

    constexpr uint32_t Magic = 0x344D4356; // VCM4
    constexpr size_t MappingBytes = sizeof(Header) + MaxFrameBytes;
    constexpr wchar_t MappingName[] = L"Global\\CppVirtualCamera.Frame";
    constexpr wchar_t Sddl[] = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)(A;;GA;;;AU)";
    constexpr wchar_t TracePath[] = L"C:\\ProgramData\\WellcamBridge.log";
    constexpr wchar_t TraceMarkerPath[] = L"C:\\ProgramData\\WellcamBridge.trace";

    inline bool& TraceEnabled()
    {
        static bool enabled = GetFileAttributesW(TraceMarkerPath) != INVALID_FILE_ATTRIBUTES;
        return enabled;
    }

    inline void Trace(const char* text, DWORD code = 0)
    {
        if (!TraceEnabled()) return;
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;WD)", SDDL_REVISION_1, &descriptor, nullptr))
        {
            attributes.lpSecurityDescriptor = descriptor;
        }
        HANDLE file = CreateFileW(TracePath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  descriptor ? &attributes : nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (descriptor) LocalFree(descriptor);
        if (file == INVALID_HANDLE_VALUE) return;
        SYSTEMTIME time;
        GetLocalTime(&time);
        char line[512];
        const int length = std::snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u pid=%lu %s code=%lu\r\n",
                                         time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
                                         GetCurrentProcessId(), text, code);
        if (length > 0)
        {
            DWORD written = 0;
            WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr);
        }
        CloseHandle(file);
    }

    inline uint64_t MonotonicTimeUs()
    {
        static const uint64_t frequency = []() -> uint64_t {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            return f.QuadPart > 0 ? static_cast<uint64_t>(f.QuadPart) : 0;
        }();
        if (frequency == 0) return 0;
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        if (counter.QuadPart <= 0) return 0;
        const uint64_t ticks = static_cast<uint64_t>(counter.QuadPart);
        return (ticks / frequency) * 1000000ULL + ((ticks % frequency) * 1000000ULL) / frequency;
    }

    inline uint64_t LoadU64(const uint64_t* field)
    {
        const uint64_t value = *reinterpret_cast<const volatile uint64_t*>(field);
        MemoryBarrier();
        return value;
    }

    inline uint64_t LoadSequence(const Header* header)
    {
        return LoadU64(&header->sequence);
    }

    inline uint32_t ClampFps(uint32_t fps)
    {
        if (fps < MinFps || fps > MaxFps) return DefaultFps;
        return fps;
    }

    class Writer
    {
    public:
        Writer() = default;
        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;
        ~Writer() { Close(); }

        bool Open()
        {
            if (view_) return true;

            PSECURITY_DESCRIPTOR descriptor = nullptr;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    Sddl, SDDL_REVISION_1, &descriptor, nullptr))
                return false;

            SECURITY_ATTRIBUTES attributes{};
            attributes.nLength = sizeof(attributes);
            attributes.lpSecurityDescriptor = descriptor;
            attributes.bInheritHandle = FALSE;

            mapping_ = CreateFileMappingW(
                INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE,
                static_cast<DWORD>(static_cast<uint64_t>(MappingBytes) >> 32),
                static_cast<DWORD>(MappingBytes & 0xFFFFFFFFu), MappingName);
            LocalFree(descriptor);
            if (!mapping_) return false;

            view_ = static_cast<uint8_t*>(MapViewOfFile(
                mapping_, FILE_MAP_ALL_ACCESS, 0, 0, MappingBytes));
            if (!view_) { Release(); return false; }

            auto* header = reinterpret_cast<Header*>(view_);
            if (LoadSequence(header) & 1) InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&header->sequence));
            return true;
        }

        template <typename FillFn>
        bool WriteFrameInPlace(uint32_t width, uint32_t height, PixelFormat format, FillFn&& fill)
        {
            if (!view_) return false;
            if (width == 0 || height == 0 || width > MaxWidth || height > MaxHeight) return false;

            const uint32_t bytes = FrameByteSize(width, height, format);
            if (bytes == 0 || bytes > MaxFrameBytes) return false;

            auto* header = reinterpret_cast<Header*>(view_);

            InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&header->sequence));
            const bool ok = fill(view_ + sizeof(Header), bytes);
            if (ok)
            {
                header->magic = Magic;
                header->width = width;
                header->height = height;
                header->bytes = bytes;
                header->fps = fps_;
                header->format = static_cast<uint32_t>(format);
                header->publishTimeUs = MonotonicTimeUs();
                header->reserved = 0;
            }
            else
            {
                header->bytes = 0;
                header->publishTimeUs = 0;
            }
            InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&header->sequence));
            return ok;
        }

        bool WriteFrame(const uint8_t* pixels, uint32_t width, uint32_t height, PixelFormat format)
        {
            if (!pixels) return false;
            return WriteFrameInPlace(width, height, format, [pixels](uint8_t* dst, uint32_t bytes) {
                std::memcpy(dst, pixels, bytes);
                return true;
            });
        }

        bool Write(const uint8_t* pixels, uint32_t width, uint32_t height)
        {
            return WriteFrame(pixels, width, height, PixelFormat::BGRA);
        }

        bool WriteNV12(const uint8_t* pixels, uint32_t width, uint32_t height)
        {
            return WriteFrame(pixels, width, height, PixelFormat::NV12);
        }

        template <typename FillFn>
        bool WriteNV12InPlace(uint32_t width, uint32_t height, FillFn&& fill)
        {
            return WriteFrameInPlace(width, height, PixelFormat::NV12, static_cast<FillFn&&>(fill));
        }

        bool TryReadLastBridgeAgeUs(uint64_t& lastSeenSeq, uint64_t& ageUs) const
        {
            if (!view_) return false;
            const auto* header = reinterpret_cast<const Header*>(view_);
            const uint64_t seq = LoadU64(&header->readSequence);
            if (seq == 0 || seq == lastSeenSeq) return false;
            ageUs = LoadU64(&header->readAgeUs);
            lastSeenSeq = seq;
            return true;
        }

        void Announce(uint32_t width, uint32_t height, uint32_t fps = DefaultFps, PixelFormat format = PixelFormat::NV12)
        {
            if (!view_ || width == 0 || height == 0 || width > MaxWidth || height > MaxHeight) return;
            fps_ = ClampFps(fps);
            auto* header = reinterpret_cast<Header*>(view_);
            InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&header->sequence));
            header->magic = Magic;
            header->width = width;
            header->height = height;
            header->bytes = 0;
            header->fps = fps_;
            header->format = static_cast<uint32_t>(format);
            header->publishTimeUs = 0;
            header->readAgeUs = 0;
            header->readSequence = 0;
            header->reserved = 0;
            InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&header->sequence));
        }

        void Clear()
        {
            if (!view_) return;
            auto* header = reinterpret_cast<Header*>(view_);
            InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&header->sequence));
            header->bytes = 0;
            header->publishTimeUs = 0;
            InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&header->sequence));
        }

        void Close()
        {
            Clear();
            Release();
        }

        bool IsOpen() const { return view_ != nullptr; }

    private:
        void Release()
        {
            if (view_) { UnmapViewOfFile(view_); view_ = nullptr; }
            if (mapping_) { CloseHandle(mapping_); mapping_ = nullptr; }
        }

        HANDLE mapping_ = nullptr;
        uint8_t* view_ = nullptr;
        uint32_t fps_ = DefaultFps;
    };

    class Reader
    {
    public:
        Reader() = default;
        Reader(const Reader&) = delete;
        Reader& operator=(const Reader&) = delete;
        ~Reader() { Release(); }

        bool PeekConfig(uint32_t& width, uint32_t& height, uint32_t& fps)
        {
            if (!Ensure()) return false;
            const auto* header = reinterpret_cast<const Header*>(view_);

            for (int attempt = 0; attempt < 8; ++attempt)
            {
                const uint64_t before = LoadSequence(header);
                if (before & 1)
                {
                    if (attempt < 4) SwitchToThread();
                    else Sleep(1);
                    continue;
                }
                const uint32_t magic = header->magic;
                const uint32_t w = header->width;
                const uint32_t h = header->height;
                const uint32_t f = header->fps;
                MemoryBarrier();
                if (LoadSequence(header) != before) continue;

                const bool ok = magic == Magic && w != 0 && h != 0 && w <= MaxWidth && h <= MaxHeight;
                if (ok)
                {
                    width = w;
                    height = h;
                    fps = ClampFps(f);
                }
                return ok;
            }
            return false;
        }

        bool PeekSize(uint32_t& width, uint32_t& height)
        {
            uint32_t fps = DefaultFps;
            return PeekConfig(width, height, fps);
        }

        ReadStatus ReadFrameStatus(uint8_t* destination, uint32_t capacity, uint32_t& width, uint32_t& height,
                                   PixelFormat& format, const PixelFormat* requiredFormat = nullptr,
                                   uint64_t* outAgeUs = nullptr)
        {
            if (!destination || !Ensure()) return ReadStatus::Error;
            const auto* header = reinterpret_cast<const Header*>(view_);

            for (int attempt = 0; attempt < 16; ++attempt)
            {
                const uint64_t before = LoadSequence(header);
                if (before & 1)
                {
                    if (attempt < 4) SwitchToThread();
                    else Sleep(1);
                    continue;
                }

                const uint32_t magic = header->magic;
                const uint32_t w = header->width;
                const uint32_t h = header->height;
                const uint32_t bytes = header->bytes;
                const uint32_t rawFormat = header->format;
                const uint64_t publishUs = header->publishTimeUs;
                const bool knownFormat = rawFormat == static_cast<uint32_t>(PixelFormat::BGRA) ||
                                         rawFormat == static_cast<uint32_t>(PixelFormat::NV12);
                const PixelFormat fmt = knownFormat ? static_cast<PixelFormat>(rawFormat) : PixelFormat::BGRA;
                const uint32_t expectedBytes = knownFormat ? FrameByteSize(w, h, fmt) : 0;

                const bool formatMismatch = magic == Magic && knownFormat && bytes != 0 &&
                                            requiredFormat != nullptr && fmt != *requiredFormat;
                const bool valid = magic == Magic && knownFormat && !formatMismatch && w != 0 && h != 0 &&
                                   w <= MaxWidth && h <= MaxHeight && expectedBytes != 0 &&
                                   bytes == expectedBytes && bytes <= capacity;
                if (valid) std::memcpy(destination, view_ + sizeof(Header), bytes);
                MemoryBarrier();
                if (LoadSequence(header) != before)
                {
                    if (attempt < 4) SwitchToThread();
                    else Sleep(1);
                    continue;
                }

                if (formatMismatch)
                {
                    format = fmt;
                    return ReadStatus::FormatMismatch;
                }
                if (!valid)
                {
                    Note(3, "bridge has no frame", bytes);
                    return bytes == 0 ? ReadStatus::NoFrame : ReadStatus::Error;
                }

                uint64_t ageUs = 0;
                if (publishUs != 0)
                {
                    const uint64_t nowUs = MonotonicTimeUs();
                    if (nowUs >= publishUs) ageUs = nowUs - publishUs;
                    if (canWriteMetrics_)
                    {
                        auto* mutableHeader = reinterpret_cast<Header*>(mutableView_);
                        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&mutableHeader->readAgeUs),
                                              static_cast<LONG64>(ageUs));
                        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&mutableHeader->readSequence),
                                              static_cast<LONG64>(before));
                    }
                }
                if (outAgeUs) *outAgeUs = ageUs;

                width = w;
                height = h;
                format = fmt;
                Note(4, "bridge frames flowing", w);
                return ReadStatus::Ok;
            }

            Note(5, "bridge read kept tearing", 0);
            return ReadStatus::Error;
        }

        bool ReadFrame(uint8_t* destination, uint32_t capacity, uint32_t& width, uint32_t& height,
                       PixelFormat& format, uint64_t* outAgeUs = nullptr)
        {
            return ReadFrameStatus(destination, capacity, width, height, format, nullptr, outAgeUs) == ReadStatus::Ok;
        }

        bool Read(uint8_t* destination, uint32_t capacity, uint32_t& width, uint32_t& height)
        {
            PixelFormat format = PixelFormat::BGRA;
            const PixelFormat required = PixelFormat::BGRA;
            return ReadFrameStatus(destination, capacity, width, height, format, &required) == ReadStatus::Ok;
        }

    private:
        void Note(int state, const char* text, DWORD code)
        {
            if (state == state_) return;
            state_ = state;
            Trace(text, code);
        }

        bool Ensure()
        {
            if (view_) return true;
            mapping_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, MappingName);
            if (mapping_)
            {
                mutableView_ = static_cast<uint8_t*>(MapViewOfFile(
                    mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, MappingBytes));
                if (mutableView_)
                {
                    view_ = mutableView_;
                    canWriteMetrics_ = true;
                    Note(6, "bridge mapping opened", 0);
                    return true;
                }
                CloseHandle(mapping_);
                mapping_ = nullptr;
            }

            mapping_ = OpenFileMappingW(FILE_MAP_READ, FALSE, MappingName);
            if (!mapping_)
            {
                Note(1, "OpenFileMapping failed", GetLastError());
                return false;
            }
            view_ = static_cast<const uint8_t*>(MapViewOfFile(
                mapping_, FILE_MAP_READ, 0, 0, MappingBytes));
            if (!view_)
            {
                Note(2, "MapViewOfFile failed", GetLastError());
                Release();
                return false;
            }
            canWriteMetrics_ = false;
            Note(6, "bridge mapping opened", 0);
            return true;
        }

        void Release()
        {
            if (view_) { UnmapViewOfFile(view_); view_ = nullptr; mutableView_ = nullptr; }
            if (mapping_) { CloseHandle(mapping_); mapping_ = nullptr; }
            canWriteMetrics_ = false;
        }

        HANDLE mapping_ = nullptr;
        const uint8_t* view_ = nullptr;
        uint8_t* mutableView_ = nullptr;
        bool canWriteMetrics_ = false;
        int state_ = 0;
    };

    namespace detail
    {
        inline std::mutex& SharedReaderMutex()
        {
            static std::mutex guard;
            return guard;
        }

        inline Reader& SharedReader()
        {
            static Reader reader;
            return reader;
        }
    }

    inline bool PeekConfig(uint32_t& width, uint32_t& height, uint32_t& fps)
    {
        std::lock_guard<std::mutex> lock(detail::SharedReaderMutex());
        return detail::SharedReader().PeekConfig(width, height, fps);
    }

    inline bool PeekSize(uint32_t& width, uint32_t& height)
    {
        uint32_t fps = DefaultFps;
        return PeekConfig(width, height, fps);
    }

    inline bool ReadFrame(uint8_t* destination, uint32_t capacity, uint32_t& width, uint32_t& height,
                          PixelFormat& format, uint64_t* outAgeUs = nullptr)
    {
        std::lock_guard<std::mutex> lock(detail::SharedReaderMutex());
        return detail::SharedReader().ReadFrame(destination, capacity, width, height, format, outAgeUs);
    }

    inline ReadStatus ReadNV12Status(uint8_t* destination, uint32_t capacity, uint32_t& width, uint32_t& height,
                                     uint64_t* outAgeUs = nullptr)
    {
        std::lock_guard<std::mutex> lock(detail::SharedReaderMutex());
        PixelFormat format = PixelFormat::NV12;
        const PixelFormat required = PixelFormat::NV12;
        return detail::SharedReader().ReadFrameStatus(destination, capacity, width, height, format, &required, outAgeUs);
    }

    inline bool ReadBGRA(uint8_t* destination, uint32_t capacity, uint32_t& width, uint32_t& height)
    {
        PixelFormat format = PixelFormat::BGRA;
        if (!ReadFrame(destination, capacity, width, height, format)) return false;
        return format == PixelFormat::BGRA;
    }

    inline bool ReadNV12(uint8_t* destination, uint32_t capacity, uint32_t& width, uint32_t& height)
    {
        return ReadNV12Status(destination, capacity, width, height) == ReadStatus::Ok;
    }
}

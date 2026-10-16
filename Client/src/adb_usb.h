#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct libusb_context;
struct libusb_device_handle;

namespace wellcam
{
    enum class AdbUsbResult
    {
        Ok,
        NoDevice,
        Busy,
        Refused,
        Failed
    };

    class AdbUsb
    {
    public:
        explicit AdbUsb(std::function<void(const std::string&)> notify);
        ~AdbUsb();

        AdbUsbResult Open(const std::string& serial, int port, std::string& message);
        int Read(uint8_t* buffer, int capacity);
        bool Write(const uint8_t* data, int size);
        void Close();

        const std::string& Serial() const { return device_; }

    private:
        struct Message;

        AdbUsbResult OpenDevice(const std::string& serial, std::string& message);
        bool Handshake(std::string& message);
        bool OpenStream(int port, std::string& message);
        void ReleaseDevice();
        bool SendPacket(uint32_t command, uint32_t arg0, uint32_t arg1, const uint8_t* data, uint32_t length);
        bool ReadExact(uint8_t* destination, int length, int timeoutMs, bool& idle);
        bool ReadMessage(Message& message, std::vector<uint8_t>& payload, int timeoutMs, bool& idle);
        int Deliver(uint8_t* buffer, int capacity);

        std::function<void(const std::string&)> notify_;
        libusb_context* context_ = nullptr;
        libusb_device_handle* handle_ = nullptr;
        int interface_ = -1;
        uint8_t endpointIn_ = 0;
        uint8_t endpointOut_ = 0;
        bool connected_ = false;
        bool streamOpen_ = false;
        bool refused_ = false;
        uint32_t maxData_ = 4096;
        uint32_t localId_ = 1;
        uint32_t remoteId_ = 0;
        std::string device_;
        std::vector<uint8_t> pending_;
        size_t pendingOffset_ = 0;
    };
}

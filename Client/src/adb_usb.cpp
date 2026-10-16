#include "adb_usb.h"

#include <libusb.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace wellcam
{
    namespace
    {
        constexpr uint32_t CmdCnxn = 0x4e584e43;
        constexpr uint32_t CmdAuth = 0x48545541;
        constexpr uint32_t CmdOpen = 0x4e45504f;
        constexpr uint32_t CmdOkay = 0x59414b4f;
        constexpr uint32_t CmdClse = 0x45534c43;
        constexpr uint32_t CmdWrte = 0x45545257;

        constexpr uint32_t AdbVersion = 0x01000000;
        constexpr uint32_t HostMaxData = 256 * 1024;
        constexpr uint32_t MaxPayload = 1024 * 1024;
        constexpr int AuthToken = 1;
        constexpr int AuthSignature = 2;
        constexpr int AuthPublicKey = 3;
        constexpr int RsaBytes = 256;
        constexpr int WriteTimeoutMs = 5000;

        using Clock = std::chrono::steady_clock;

        struct AdbKey
        {
            EVP_PKEY* key = nullptr;
            std::vector<uint8_t> publicKey;

            ~AdbKey()
            {
                if (key) EVP_PKEY_free(key);
            }
        };

        std::vector<uint8_t> BuildPublicKey(EVP_PKEY* pkey)
        {
            BIGNUM* n = nullptr;
            BIGNUM* e = nullptr;
            if (!EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_N, &n) ||
                !EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_E, &e) || BN_num_bytes(n) != RsaBytes)
            {
                BN_free(n);
                BN_free(e);
                return {};
            }

            BN_CTX* ctx = BN_CTX_new();
            BIGNUM* two32 = BN_new();
            BIGNUM* n0 = BN_new();
            BIGNUM* r = BN_new();
            BIGNUM* rr = BN_new();
            BN_set_bit(two32, 32);
            BN_mod(n0, n, two32, ctx);
            BIGNUM* inverse = BN_mod_inverse(nullptr, n0, two32, ctx);
            BN_set_bit(r, RsaBytes * 16);
            BN_mod(rr, r, n, ctx);

            std::vector<uint8_t> blob(4 + 4 + RsaBytes + RsaBytes + 4, 0);
            const uint32_t words = RsaBytes / 4;
            const uint32_t n0inv = inverse ? 0u - static_cast<uint32_t>(BN_get_word(inverse)) : 0u;
            const uint32_t exponent = static_cast<uint32_t>(BN_get_word(e));
            std::memcpy(blob.data(), &words, 4);
            std::memcpy(blob.data() + 4, &n0inv, 4);
            BN_bn2lebinpad(n, blob.data() + 8, RsaBytes);
            BN_bn2lebinpad(rr, blob.data() + 8 + RsaBytes, RsaBytes);
            std::memcpy(blob.data() + 8 + RsaBytes * 2, &exponent, 4);

            BN_free(inverse);
            BN_free(rr);
            BN_free(r);
            BN_free(n0);
            BN_free(two32);
            BN_CTX_free(ctx);
            BN_free(n);
            BN_free(e);

            std::vector<uint8_t> encoded(4 * ((blob.size() + 2) / 3) + 1);
            const int length = EVP_EncodeBlock(encoded.data(), blob.data(), static_cast<int>(blob.size()));
            encoded.resize(static_cast<size_t>(length));
            const char suffix[] = " wellcam@connect";
            encoded.insert(encoded.end(), suffix, suffix + sizeof(suffix) - 1);
            encoded.push_back(0);
            return encoded;
        }

        bool LoadKey(AdbKey& out)
        {
            const char* profile = std::getenv("USERPROFILE");
            if (!profile) return false;
            const std::string directory = std::string(profile) + "\\.android";
            const std::string path = directory + "\\adbkey";

            EVP_PKEY* pkey = nullptr;
            if (BIO* bio = BIO_new_file(path.c_str(), "rb"))
            {
                pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
                BIO_free(bio);
            }

            if (!pkey)
            {
                pkey = EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", static_cast<size_t>(RsaBytes * 8));
                if (!pkey) return false;
                CreateDirectoryA(directory.c_str(), nullptr);
                if (BIO* bio = BIO_new_file(path.c_str(), "wb"))
                {
                    PEM_write_bio_PrivateKey(bio, pkey, nullptr, nullptr, 0, nullptr, nullptr);
                    BIO_free(bio);
                }
            }

            out.publicKey = BuildPublicKey(pkey);
            if (out.publicKey.empty())
            {
                EVP_PKEY_free(pkey);
                return false;
            }
            out.key = pkey;
            return true;
        }

        AdbKey* Key()
        {
            static AdbKey instance;
            static bool loaded = false;
            static bool ok = false;
            if (!loaded)
            {
                loaded = true;
                ok = LoadKey(instance);
            }
            return ok ? &instance : nullptr;
        }

        bool Sign(AdbKey& key, const uint8_t* token, size_t length, std::vector<uint8_t>& signature)
        {
            EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(key.key, nullptr);
            if (!ctx) return false;
            bool ok = EVP_PKEY_sign_init(ctx) > 0 && EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_PADDING) > 0 &&
                      EVP_PKEY_CTX_set_signature_md(ctx, EVP_sha1()) > 0;
            size_t size = 0;
            if (ok) ok = EVP_PKEY_sign(ctx, nullptr, &size, token, length) > 0;
            if (ok)
            {
                signature.resize(size);
                ok = EVP_PKEY_sign(ctx, signature.data(), &size, token, length) > 0;
                signature.resize(size);
            }
            EVP_PKEY_CTX_free(ctx);
            return ok;
        }
    }

    struct AdbUsb::Message
    {
        uint32_t command = 0;
        uint32_t arg0 = 0;
        uint32_t arg1 = 0;
        uint32_t length = 0;
        uint32_t check = 0;
        uint32_t magic = 0;
    };

    AdbUsb::AdbUsb(std::function<void(const std::string&)> notify) : notify_(std::move(notify)) {}

    AdbUsb::~AdbUsb()
    {
        ReleaseDevice();
        if (context_) libusb_exit(context_);
    }

    void AdbUsb::ReleaseDevice()
    {
        if (handle_)
        {
            if (interface_ >= 0) libusb_release_interface(handle_, interface_);
            libusb_close(handle_);
        }
        handle_ = nullptr;
        interface_ = -1;
        connected_ = false;
        streamOpen_ = false;
        pending_.clear();
        pendingOffset_ = 0;
    }

    AdbUsbResult AdbUsb::Open(const std::string& serial, int port, std::string& message)
    {
        if (!context_ && libusb_init(&context_) != 0)
        {
            context_ = nullptr;
            message = "libusb init failed";
            return AdbUsbResult::Failed;
        }

        if (!connected_ || !handle_)
        {
            ReleaseDevice();
            const AdbUsbResult result = OpenDevice(serial, message);
            if (result != AdbUsbResult::Ok) return result;
            if (!Handshake(message))
            {
                ReleaseDevice();
                return AdbUsbResult::Failed;
            }
        }

        refused_ = false;
        if (!OpenStream(port, message))
        {
            if (!connected_) ReleaseDevice();
            return refused_ ? AdbUsbResult::Refused : AdbUsbResult::Failed;
        }
        return AdbUsbResult::Ok;
    }

    AdbUsbResult AdbUsb::OpenDevice(const std::string& serial, std::string& message)
    {
        libusb_device** list = nullptr;
        const ssize_t count = libusb_get_device_list(context_, &list);
        if (count < 0)
        {
            message = "libusb device list failed";
            return AdbUsbResult::Failed;
        }

        struct Candidate
        {
            libusb_device_handle* handle;
            int iface;
            uint8_t in;
            uint8_t out;
            std::string serial;
        };
        std::vector<Candidate> found;
        bool busy = false;

        for (ssize_t i = 0; i < count; ++i)
        {
            libusb_device_descriptor descriptor{};
            if (libusb_get_device_descriptor(list[i], &descriptor) != 0) continue;
            libusb_config_descriptor* config = nullptr;
            if (libusb_get_active_config_descriptor(list[i], &config) != 0 || !config) continue;

            int iface = -1;
            uint8_t in = 0;
            uint8_t out = 0;
            for (uint8_t k = 0; k < config->bNumInterfaces && iface < 0; ++k)
            {
                const libusb_interface_descriptor& alt = config->interface[k].altsetting[0];
                if (alt.bInterfaceClass != 0xFF || alt.bInterfaceSubClass != 0x42 || alt.bInterfaceProtocol != 0x01) continue;
                uint8_t foundIn = 0;
                uint8_t foundOut = 0;
                for (uint8_t e = 0; e < alt.bNumEndpoints; ++e)
                {
                    const libusb_endpoint_descriptor& endpoint = alt.endpoint[e];
                    if ((endpoint.bmAttributes & 0x03) != LIBUSB_TRANSFER_TYPE_BULK) continue;
                    if (endpoint.bEndpointAddress & 0x80) foundIn = endpoint.bEndpointAddress;
                    else foundOut = endpoint.bEndpointAddress;
                }
                if (foundIn && foundOut)
                {
                    iface = alt.bInterfaceNumber;
                    in = foundIn;
                    out = foundOut;
                }
            }
            libusb_free_config_descriptor(config);
            if (iface < 0) continue;

            libusb_device_handle* handle = nullptr;
            if (libusb_open(list[i], &handle) != 0 || !handle)
            {
                busy = true;
                continue;
            }
            unsigned char text[256] = {};
            if (descriptor.iSerialNumber) libusb_get_string_descriptor_ascii(handle, descriptor.iSerialNumber, text, sizeof(text));
            found.push_back({handle, iface, in, out, reinterpret_cast<char*>(text)});
        }
        libusb_free_device_list(list, 1);

        auto closeAll = [&](int keep) {
            for (size_t i = 0; i < found.size(); ++i)
            {
                if (static_cast<int>(i) != keep) libusb_close(found[i].handle);
            }
        };

        int chosen = -1;
        if (!serial.empty())
        {
            for (size_t i = 0; i < found.size(); ++i)
            {
                if (found[i].serial == serial) chosen = static_cast<int>(i);
            }
        }
        else if (found.size() == 1)
        {
            chosen = 0;
        }
        else if (found.size() > 1)
        {
            std::string names;
            for (const Candidate& item : found) names += (names.empty() ? "" : ", ") + item.serial;
            closeAll(-1);
            message = "Several ADB devices: " + names + ". Use --serial.";
            return AdbUsbResult::Failed;
        }

        if (chosen < 0)
        {
            closeAll(-1);
            if (!found.empty())
            {
                message = "ADB device " + serial + " not found.";
                return AdbUsbResult::NoDevice;
            }
            message = busy ? "ADB USB interface cannot be opened (WinUSB driver missing or adb server holds it)."
                           : "No ADB USB device.";
            return busy ? AdbUsbResult::Busy : AdbUsbResult::NoDevice;
        }

        closeAll(chosen);
        handle_ = found[static_cast<size_t>(chosen)].handle;
        interface_ = -1;
        if (libusb_claim_interface(handle_, found[static_cast<size_t>(chosen)].iface) != 0)
        {
            ReleaseDevice();
            message = "ADB USB interface is busy (adb server is running).";
            return AdbUsbResult::Busy;
        }
        interface_ = found[static_cast<size_t>(chosen)].iface;
        endpointIn_ = found[static_cast<size_t>(chosen)].in;
        endpointOut_ = found[static_cast<size_t>(chosen)].out;
        device_ = found[static_cast<size_t>(chosen)].serial;
        return AdbUsbResult::Ok;
    }

    bool AdbUsb::SendPacket(uint32_t command, uint32_t arg0, uint32_t arg1, const uint8_t* data, uint32_t length)
    {
        if (!handle_) return false;
        Message header;
        header.command = command;
        header.arg0 = arg0;
        header.arg1 = arg1;
        header.length = length;
        header.check = 0;
        for (uint32_t i = 0; i < length; ++i) header.check += data[i];
        header.magic = command ^ 0xFFFFFFFFu;

        auto write = [&](const uint8_t* bytes, int size) {
            int offset = 0;
            while (offset < size)
            {
                int transferred = 0;
                const int rc = libusb_bulk_transfer(handle_, endpointOut_, const_cast<uint8_t*>(bytes) + offset,
                                                    size - offset, &transferred, WriteTimeoutMs);
                if (rc != 0 && !(rc == LIBUSB_ERROR_TIMEOUT && transferred > 0)) return false;
                if (transferred <= 0) return false;
                offset += transferred;
            }
            return true;
        };

        if (!write(reinterpret_cast<const uint8_t*>(&header), static_cast<int>(sizeof(header)))) return false;
        if (length > 0 && !write(data, static_cast<int>(length))) return false;
        return true;
    }

    bool AdbUsb::ReadExact(uint8_t* destination, int length, int timeoutMs, bool& idle)
    {
        idle = false;
        int got = 0;
        int empty = 0;
        int timeouts = 0;
        while (got < length)
        {
            int transferred = 0;
            const int rc = libusb_bulk_transfer(handle_, endpointIn_, destination + got, length - got, &transferred, timeoutMs);
            if (rc == 0)
            {
                if (transferred == 0)
                {
                    if (++empty > 8) return false;
                    continue;
                }
                got += transferred;
                continue;
            }
            if (rc == LIBUSB_ERROR_TIMEOUT)
            {
                got += transferred;
                if (got == 0)
                {
                    idle = true;
                    return false;
                }
                if (++timeouts > 10) return false;
                continue;
            }
            return false;
        }
        return true;
    }

    bool AdbUsb::ReadMessage(Message& message, std::vector<uint8_t>& payload, int timeoutMs, bool& idle)
    {
        payload.clear();
        if (!handle_) return false;
        if (!ReadExact(reinterpret_cast<uint8_t*>(&message), static_cast<int>(sizeof(Message)), timeoutMs, idle)) return false;
        if (message.magic != (message.command ^ 0xFFFFFFFFu) || message.length > MaxPayload) return false;
        if (message.length > 0)
        {
            payload.resize(message.length);
            bool payloadIdle = false;
            if (!ReadExact(payload.data(), static_cast<int>(message.length), 3000, payloadIdle)) return false;
        }
        return true;
    }

    bool AdbUsb::Handshake(std::string& message)
    {
        AdbKey* key = Key();
        if (!key)
        {
            message = "Cannot load or create the ADB key in %USERPROFILE%\\.android\\adbkey.";
            return false;
        }

        const char identity[] = "host::wellcam";
        if (!SendPacket(CmdCnxn, AdbVersion, HostMaxData, reinterpret_cast<const uint8_t*>(identity), sizeof(identity)))
        {
            message = "USB write failed.";
            return false;
        }

        bool signedOnce = false;
        bool sentKey = false;
        const auto deadline = Clock::now() + std::chrono::seconds(60);
        while (Clock::now() < deadline)
        {
            Message incoming;
            std::vector<uint8_t> payload;
            bool idle = false;
            if (!ReadMessage(incoming, payload, 1000, idle))
            {
                if (idle) continue;
                message = "USB read failed during the ADB handshake.";
                return false;
            }

            if (incoming.command == CmdCnxn)
            {
                maxData_ = std::min(incoming.arg1, HostMaxData);
                if (maxData_ < 4096) maxData_ = 4096;
                connected_ = true;
                return true;
            }

            if (incoming.command == CmdAuth && incoming.arg0 == AuthToken)
            {
                if (!signedOnce)
                {
                    std::vector<uint8_t> signature;
                    if (!Sign(*key, payload.data(), payload.size(), signature) ||
                        !SendPacket(CmdAuth, AuthSignature, 0, signature.data(), static_cast<uint32_t>(signature.size())))
                    {
                        message = "ADB signing failed.";
                        return false;
                    }
                    signedOnce = true;
                }
                else if (!sentKey)
                {
                    if (!SendPacket(CmdAuth, AuthPublicKey, 0, key->publicKey.data(), static_cast<uint32_t>(key->publicKey.size())))
                    {
                        message = "USB write failed.";
                        return false;
                    }
                    sentKey = true;
                    if (notify_) notify_("Accept the USB debugging prompt on the phone (tick Always allow).");
                }
            }
        }

        message = "ADB authorization timed out.";
        return false;
    }

    bool AdbUsb::OpenStream(int port, std::string& message)
    {
        streamOpen_ = false;
        pending_.clear();
        pendingOffset_ = 0;
        ++localId_;

        const std::string service = "tcp:" + std::to_string(port);
        if (!SendPacket(CmdOpen, localId_, 0, reinterpret_cast<const uint8_t*>(service.c_str()),
                         static_cast<uint32_t>(service.size() + 1)))
        {
            connected_ = false;
            message = "USB write failed.";
            return false;
        }

        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (Clock::now() < deadline)
        {
            Message incoming;
            std::vector<uint8_t> payload;
            bool idle = false;
            if (!ReadMessage(incoming, payload, 1000, idle))
            {
                if (idle) continue;
                connected_ = false;
                message = "USB read failed.";
                return false;
            }
            if (incoming.arg1 != localId_) continue;
            if (incoming.command == CmdOkay)
            {
                remoteId_ = incoming.arg0;
                streamOpen_ = true;
                return true;
            }
            if (incoming.command == CmdClse)
            {
                refused_ = true;
                message = "The phone refused tcp:" + std::to_string(port) + ". Press Start in the Wellcam app.";
                return false;
            }
        }

        message = "Timed out opening tcp:" + std::to_string(port) + ".";
        return false;
    }

    int AdbUsb::Deliver(uint8_t* buffer, int capacity)
    {
        const size_t available = pending_.size() - pendingOffset_;
        const size_t n = std::min(available, static_cast<size_t>(capacity));
        std::memcpy(buffer, pending_.data() + pendingOffset_, n);
        pendingOffset_ += n;
        if (pendingOffset_ >= pending_.size())
        {
            pending_.clear();
            pendingOffset_ = 0;
        }
        return static_cast<int>(n);
    }

    int AdbUsb::Read(uint8_t* buffer, int capacity)
    {
        if (!streamOpen_) return -1;
        if (pendingOffset_ < pending_.size()) return Deliver(buffer, capacity);

        Message incoming;
        std::vector<uint8_t> payload;
        bool idle = false;
        if (!ReadMessage(incoming, payload, 500, idle))
        {
            if (idle) return 0;
            connected_ = false;
            streamOpen_ = false;
            return -1;
        }
        if (incoming.arg1 != localId_) return 0;

        if (incoming.command == CmdWrte)
        {
            if (!SendPacket(CmdOkay, localId_, remoteId_, nullptr, 0))
            {
                connected_ = false;
                streamOpen_ = false;
                return -1;
            }
            pending_ = std::move(payload);
            pendingOffset_ = 0;
            return pending_.empty() ? 0 : Deliver(buffer, capacity);
        }
        if (incoming.command == CmdClse)
        {
            streamOpen_ = false;
            return -1;
        }
        return 0;
    }

    bool AdbUsb::Write(const uint8_t* data, int size)
    {
        if (!streamOpen_ || size <= 0) return false;
        int offset = 0;
        while (offset < size)
        {
            const uint32_t chunk = std::min(static_cast<uint32_t>(size - offset), maxData_);
            if (!SendPacket(CmdWrte, localId_, remoteId_, data + offset, chunk))
            {
                connected_ = false;
                streamOpen_ = false;
                return false;
            }

            const auto deadline = Clock::now() + std::chrono::seconds(3);
            bool acknowledged = false;
            while (!acknowledged && Clock::now() < deadline)
            {
                Message incoming;
                std::vector<uint8_t> payload;
                bool idle = false;
                if (!ReadMessage(incoming, payload, 500, idle))
                {
                    if (idle) continue;
                    connected_ = false;
                    streamOpen_ = false;
                    return false;
                }
                if (incoming.arg1 != localId_) continue;
                if (incoming.command == CmdOkay)
                {
                    acknowledged = true;
                }
                else if (incoming.command == CmdWrte)
                {
                    if (!SendPacket(CmdOkay, localId_, remoteId_, nullptr, 0)) return false;
                    pending_.insert(pending_.end(), payload.begin(), payload.end());
                }
                else if (incoming.command == CmdClse)
                {
                    streamOpen_ = false;
                    return false;
                }
            }
            if (!acknowledged) return false;
            offset += static_cast<int>(chunk);
        }
        return true;
    }

    void AdbUsb::Close()
    {
        if (streamOpen_) SendPacket(CmdClse, localId_, remoteId_, nullptr, 0);
        streamOpen_ = false;
        pending_.clear();
        pendingOffset_ = 0;
    }
}

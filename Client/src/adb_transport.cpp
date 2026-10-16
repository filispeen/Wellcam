#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include "adb_usb.h"
#include "transport.h"

namespace wellcam
{
    namespace
    {
        constexpr DWORD AdbTimeoutMs = 8000;

        bool FileExists(const std::string& path)
        {
            const DWORD attributes = GetFileAttributesA(path.c_str());
            return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
        }

        std::string Env(const char* name)
        {
            char buffer[MAX_PATH * 2] = {};
            const DWORD n = GetEnvironmentVariableA(name, buffer, static_cast<DWORD>(sizeof(buffer)));
            return n > 0 && n < sizeof(buffer) ? std::string(buffer, n) : std::string();
        }

        std::string ExecutableDirectory()
        {
            char buffer[MAX_PATH * 2] = {};
            const DWORD n = GetModuleFileNameA(nullptr, buffer, static_cast<DWORD>(sizeof(buffer)));
            std::string path(buffer, n);
            const size_t slash = path.find_last_of("\\/");
            return slash == std::string::npos ? std::string() : path.substr(0, slash);
        }

        std::string FindAdb(const std::string& explicitPath)
        {
            if (!explicitPath.empty()) return FileExists(explicitPath) ? explicitPath : std::string();

            std::vector<std::string> candidates;
            const std::string dir = ExecutableDirectory();
            if (!dir.empty())
            {
                candidates.push_back(dir + "\\platform-tools\\adb.exe");
                candidates.push_back(dir + "\\adb.exe");
            }
            for (const char* name : {"ANDROID_SDK_ROOT", "ANDROID_HOME"})
            {
                const std::string root = Env(name);
                if (!root.empty()) candidates.push_back(root + "\\platform-tools\\adb.exe");
            }
            const std::string local = Env("LOCALAPPDATA");
            if (!local.empty()) candidates.push_back(local + "\\Android\\Sdk\\platform-tools\\adb.exe");

            for (const std::string& candidate : candidates)
            {
                if (FileExists(candidate)) return candidate;
            }

            char found[MAX_PATH * 2] = {};
            if (SearchPathA(nullptr, "adb.exe", nullptr, static_cast<DWORD>(sizeof(found)), found, nullptr) > 0) return found;
            return std::string();
        }

        bool Run(const std::string& commandLine, std::string& output, DWORD timeoutMs)
        {
            output.clear();
            SECURITY_ATTRIBUTES attributes{};
            attributes.nLength = sizeof(attributes);
            attributes.bInheritHandle = TRUE;

            HANDLE readPipe = nullptr;
            HANDLE writePipe = nullptr;
            if (!CreatePipe(&readPipe, &writePipe, &attributes, 0)) return false;
            SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

            STARTUPINFOA startup{};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
            startup.wShowWindow = SW_HIDE;
            startup.hStdOutput = writePipe;
            startup.hStdError = writePipe;
            startup.hStdInput = INVALID_HANDLE_VALUE;

            PROCESS_INFORMATION process{};
            std::string mutableCommand = commandLine;
            const BOOL created = CreateProcessA(nullptr, mutableCommand.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                                nullptr, nullptr, &startup, &process);
            CloseHandle(writePipe);
            if (!created)
            {
                CloseHandle(readPipe);
                return false;
            }

            bool ok = false;
            if (WaitForSingleObject(process.hProcess, timeoutMs) == WAIT_OBJECT_0)
            {
                DWORD exitCode = 1;
                GetExitCodeProcess(process.hProcess, &exitCode);
                ok = exitCode == 0;
            }
            else
            {
                TerminateProcess(process.hProcess, 1);
            }

            char chunk[4096];
            for (;;)
            {
                DWORD available = 0;
                if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) break;
                DWORD read = 0;
                const DWORD want = available < sizeof(chunk) ? available : static_cast<DWORD>(sizeof(chunk));
                if (!ReadFile(readPipe, chunk, want, &read, nullptr) || read == 0) break;
                output.append(chunk, read);
            }

            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            CloseHandle(readPipe);
            return ok;
        }

        std::string Quote(const std::string& value)
        {
            return "\"" + value + "\"";
        }

        std::string Trim(const std::string& text)
        {
            size_t begin = 0;
            size_t end = text.size();
            while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' || text[begin] == '\n')) ++begin;
            while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' || text[end - 1] == '\n')) --end;
            return text.substr(begin, end - begin);
        }

        class AdbTransport final : public Transport
        {
        public:
            AdbTransport(std::string adbPath, std::string serial, std::string port, std::string mode)
                : adbPath_(std::move(adbPath)), serial_(std::move(serial)), port_(std::move(port)),
                  mode_(std::move(mode)),
                  usb_([this](const std::string& message) { Report(message); }),
                  inner_(MakeTcpTransport("127.0.0.1", port_))
            {
            }

            ~AdbTransport() override { Close(); }

            const char* Name() const override { return "ADB"; }

            bool Open() override
            {
                std::string nativeNote;
                useUsb_ = false;
                if (mode_ != "exe")
                {
                    std::string message;
                    const AdbUsbResult result = usb_.Open(serial_, std::atoi(port_.c_str()), message);
                    if (result == AdbUsbResult::Ok)
                    {
                        useUsb_ = true;
                        Report("ADB USB device " + usb_.Serial() + ", tcp:" + port_);
                        return true;
                    }
                    if (result == AdbUsbResult::Refused || mode_ == "usb")
                    {
                        Report(message);
                        return false;
                    }
                    nativeNote = message;
                }

                if (adb_.empty())
                {
                    adb_ = FindAdb(adbPath_);
                    if (adb_.empty())
                    {
                        Report((nativeNote.empty() ? std::string() : nativeNote + " ") +
                               "adb.exe not found. Put it next to wellcam_connect.exe (or in platform-tools), set ANDROID_HOME, add it to PATH or pass --adb-path.");
                        return false;
                    }
                }

                std::string device;
                if (!ResolveDevice(device)) return false;

                std::string output;
                const std::string forward = Quote(adb_) + " -s " + device + " forward tcp:" + port_ + " tcp:" + port_;
                if (!Run(forward, output, AdbTimeoutMs))
                {
                    Report("adb forward failed: " + Trim(output));
                    return false;
                }

                if (!inner_->Open()) return false;
                Report("ADB device " + device + ", forwarded tcp:" + port_);
                return true;
            }

            int Read(uint8_t* buffer, int capacity) override
            {
                return useUsb_ ? usb_.Read(buffer, capacity) : inner_->Read(buffer, capacity);
            }

            bool Write(const uint8_t* data, int size) override
            {
                return useUsb_ ? usb_.Write(data, size) : inner_->Write(data, size);
            }

            void Resync() override
            {
                if (!useUsb_) inner_->Resync();
            }

            void Close() override
            {
                if (useUsb_) usb_.Close();
                else inner_->Close();
            }

        private:
            void Report(const std::string& message)
            {
                if (message == lastMessage_) return;
                lastMessage_ = message;
                std::printf("%s\n", message.c_str());
            }

            bool ResolveDevice(std::string& device)
            {
                std::string output;
                if (!Run(Quote(adb_) + " devices", output, AdbTimeoutMs))
                {
                    Report("adb devices failed: " + Trim(output));
                    return false;
                }

                std::vector<std::string> ready;
                std::vector<std::string> blocked;
                std::istringstream lines(output);
                std::string line;
                while (std::getline(lines, line))
                {
                    line = Trim(line);
                    const size_t tab = line.find('\t');
                    if (tab == std::string::npos) continue;
                    const std::string serial = line.substr(0, tab);
                    const std::string state = Trim(line.substr(tab + 1));
                    if (state == "device") ready.push_back(serial);
                    else blocked.push_back(serial + " (" + state + ")");
                }

                if (!serial_.empty())
                {
                    for (const std::string& serial : ready)
                    {
                        if (serial == serial_)
                        {
                            device = serial;
                            return true;
                        }
                    }
                    Report("ADB device " + serial_ + " is not ready.");
                    return false;
                }

                if (ready.size() == 1)
                {
                    device = ready[0];
                    return true;
                }

                if (ready.empty())
                {
                    if (blocked.empty())
                    {
                        Report("No ADB device. Connect the phone with USB debugging enabled.");
                    }
                    else
                    {
                        std::string list;
                        for (const std::string& item : blocked) list += (list.empty() ? "" : ", ") + item;
                        Report("ADB device not ready: " + list + ". Accept the USB debugging prompt on the phone.");
                    }
                    return false;
                }

                std::string list;
                for (const std::string& item : ready) list += (list.empty() ? "" : ", ") + item;
                Report("Several ADB devices: " + list + ". Use --serial.");
                return false;
            }

            std::string adbPath_;
            std::string serial_;
            std::string port_;
            std::string mode_;
            std::string adb_;
            std::string lastMessage_;
            bool useUsb_ = false;
            AdbUsb usb_;
            std::unique_ptr<Transport> inner_;
        };
    }

    std::unique_ptr<Transport> MakeAdbTransport(const std::string& adbPath, const std::string& serial, const std::string& port,
                                                const std::string& mode)
    {
        return std::make_unique<AdbTransport>(adbPath, serial, port, mode);
    }
}

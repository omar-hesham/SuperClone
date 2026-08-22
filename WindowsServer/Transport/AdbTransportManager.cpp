#include "AdbTransportManager.h"
#include "AdbProcess.h"
#include <windows.h>
#include <sstream>
#include <vector>

namespace superclone {

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
    return w;
}

bool AdbTransportManager::Initialize() {
    wchar_t buf[MAX_PATH]{};

    if (GetEnvironmentVariableW(L"SUPERCLONE_ADB", buf, MAX_PATH) > 0 &&
        GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES) {
        m_AdbPath = buf;
        return true;
    }

    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH) > 0) {
        std::wstring sdkAdb = std::wstring(buf) + L"\\Android\\Sdk\\platform-tools\\adb.exe";
        if (GetFileAttributesW(sdkAdb.c_str()) != INVALID_FILE_ATTRIBUTES) {
            m_AdbPath = sdkAdb;
            return true;
        }
    }

    wchar_t found[MAX_PATH]{};
    if (SearchPathW(nullptr, L"adb.exe", nullptr, MAX_PATH, found, nullptr) > 0) {
        m_AdbPath = found;
        return true;
    }
    return false;
}

void AdbTransportManager::Start(uint16_t devicePort, uint16_t hostPort, EventCallback callback) {
    m_DevicePort = devicePort;
    m_HostPort = hostPort;
    m_Callback = std::move(callback);

    if (m_AdbPath.empty()) {
        if (m_Callback) m_Callback(DeviceEvent::AdbMissing, "", "adb.exe not found (set SUPERCLONE_ADB or install platform-tools)");
        return;
    }

    m_Running = true;
    m_Thread = std::thread(&AdbTransportManager::MonitorLoop, this);
}

void AdbTransportManager::Stop() {
    m_Running = false;
    if (m_Thread.joinable()) m_Thread.join();

    // Remove only our own mapping; never touch other tools' reverses.
    if (!m_ActiveSerial.empty()) {
        std::wstringstream args;
        args << L"-s " << Utf8ToWide(m_ActiveSerial)
             << L" reverse --remove tcp:" << m_DevicePort;
        RunAdbCommand(m_AdbPath, args.str(), 3000);
    }
}

bool AdbTransportManager::InstallReverse(const std::string& serial) {
    std::wstringstream args;
    args << L"-s " << Utf8ToWide(serial)
         << L" reverse tcp:" << m_DevicePort << L" tcp:" << m_HostPort;
    AdbResult r = RunAdbCommand(m_AdbPath, args.str(), 5000);
    return r.launched && !r.timedOut && r.exitCode == 0;
}

void AdbTransportManager::MonitorLoop() {
    // Reuse a healthy running server; start one only if absent (start-server
    // is a no-op when the daemon already runs, so this is safe for Android Studio).
    // captureOutput=false: the spawned daemon would inherit a capture pipe and hang us.
    if (!m_Running) return;
    RunAdbCommand(m_AdbPath, L"start-server", 10000, /*captureOutput=*/false);

    int consecutiveFailures = 0;

    while (m_Running) {
        AdbResult r = RunAdbCommand(m_AdbPath, L"devices", 5000);
        if (!m_Running) return;

        if (!r.launched || r.timedOut) {
            if (++consecutiveFailures == 3) {
                // Recovery ladder step 1: try to (re)start the daemon. We never
                // run kill-server automatically - that would disrupt other tools.
                RunAdbCommand(m_AdbPath, L"start-server", 10000, /*captureOutput=*/false);
            }
        } else {
            consecutiveFailures = 0;

            // Parse "serial<TAB>state" lines, skipping the banner.
            std::string serial, state;
            std::istringstream lines(r.output);
            std::string line;
            std::vector<std::pair<std::string, std::string>> devices;
            while (std::getline(lines, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                if (line.empty() || line.find("List of devices") != std::string::npos) continue;
                if (line.rfind("* daemon", 0) == 0) continue;
                size_t tab = line.find('\t');
                if (tab == std::string::npos) continue;
                devices.emplace_back(line.substr(0, tab), line.substr(tab + 1));
            }

            // Single-device policy (personal use): stick to the serial that first
            // reached "device" state; otherwise take the first entry listed.
            const std::pair<std::string, std::string>* target = nullptr;
            for (const auto& d : devices) {
                if (!m_ActiveSerial.empty() && d.first == m_ActiveSerial) { target = &d; break; }
            }
            if (!target && !devices.empty()) target = &devices.front();

            if (!target) {
                if (!m_ActiveSerial.empty() || m_LastState == "device") {
                    if (m_Callback) m_Callback(DeviceEvent::Lost, m_ActiveSerial, "device disconnected");
                }
                m_ActiveSerial.clear();
                m_LastState.clear();
            } else {
                serial = target->first;
                state = target->second;

                if (state != m_LastState) {
                    if (state == "device") {
                        if (InstallReverse(serial)) {
                            m_ActiveSerial = serial;
                            if (m_Callback) m_Callback(DeviceEvent::Ready, serial, "reverse tunnel installed");
                        } else {
                            if (m_Callback) m_Callback(DeviceEvent::ReverseFailed, serial, "adb reverse failed");
                        }
                    } else if (state == "unauthorized") {
                        if (m_Callback) m_Callback(DeviceEvent::Unauthorized, serial, "accept the USB debugging prompt on the tablet");
                    } else if (state == "offline") {
                        if (m_Callback) m_Callback(DeviceEvent::Offline, serial, "device offline, waiting");
                    }
                    m_LastState = state;
                } else if (state == "device" && ++m_RepairCounter >= 5) {
                    // Self-heal: reinstalling the reverse is idempotent and cheap,
                    // and repairs a mapping silently dropped by an adb restart.
                    m_RepairCounter = 0;
                    InstallReverse(serial);
                }
            }
        }

        for (int i = 0; i < 20 && m_Running; ++i) {
            Sleep(100);
        }
    }
}

} // namespace superclone

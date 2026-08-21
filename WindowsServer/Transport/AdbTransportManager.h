#pragma once
#include <string>
#include <functional>
#include <thread>
#include <atomic>
#include <cstdint>

namespace superclone {

// Watches adb for the tablet, installs/repairs the reverse tunnel
// (tablet 127.0.0.1:<devicePort>  ->  PC 127.0.0.1:<hostPort>),
// and reports device-state transitions.
class AdbTransportManager {
public:
    enum class DeviceEvent {
        AdbMissing,     // no adb.exe found anywhere
        Ready,          // authorized device present, reverse tunnel installed
        Unauthorized,   // user must accept the RSA prompt on the tablet
        Offline,
        Lost,           // device disappeared (cable unplugged)
        ReverseFailed,
    };
    using EventCallback = std::function<void(DeviceEvent, const std::string& serial, const std::string& detail)>;

    // Discovery order: SUPERCLONE_ADB env var -> %LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe -> PATH.
    bool Initialize();
    void Start(uint16_t devicePort, uint16_t hostPort, EventCallback callback);
    void Stop();

    const std::wstring& AdbPath() const { return m_AdbPath; }

private:
    void MonitorLoop();
    bool InstallReverse(const std::string& serial);

    std::wstring m_AdbPath;
    uint16_t m_DevicePort = 8080;
    uint16_t m_HostPort = 8080;
    EventCallback m_Callback;
    std::thread m_Thread;
    std::atomic<bool> m_Running{ false };
    std::string m_ActiveSerial;   // device currently holding our reverse tunnel
    std::string m_LastState;      // last reported state for the active serial
    int m_RepairCounter = 0;
};

} // namespace superclone

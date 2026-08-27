#include "ControlChannel.h"

#pragma comment(lib, "Ws2_32.lib")

#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <cstring>

#include "Transport/AdbProcess.h"

namespace superclone {

std::wstring ControlChannel::Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
    return w;
}

std::string ControlChannel::WideToUtf8(const std::wstring& s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

ControlChannel::ControlChannel() = default;

ControlChannel::~ControlChannel() {
    Stop();
}

bool ControlChannel::DiscoverSerial() {
    AdbResult r = RunAdbCommand(m_AdbPath, L"devices", 5000);
    if (!r.launched || r.timedOut) return false;
    std::istringstream lines(r.output);
    std::string line;
    while (std::getline(lines, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line.find("List of devices") != std::string::npos) continue;
        if (line.rfind("* daemon", 0) == 0) continue;
        size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string serial = line.substr(0, tab);
        std::string state = line.substr(tab + 1);
        if (state == "device") {
            m_Serial = serial;
            std::cout << "[control] auto-selected device " << serial << std::endl;
            return true;
        }
    }
    return false;
}

bool ControlChannel::PushDex() {
    // Verify the dex exists locally before pushing.
    {
        std::ifstream f(WideToUtf8(m_DexPathOnPc), std::ios::binary);
        if (!f.good()) {
            std::cerr << "[control] dex not found at "
                      << WideToUtf8(m_DexPathOnPc) << std::endl;
            return false;
        }
    }
    std::wstring args = L"-s " + Utf8ToWide(m_Serial) + L" push \""
                      + m_DexPathOnPc + L"\" /data/local/tmp/scln-agent.dex";
    AdbResult r = RunAdbCommand(m_AdbPath, args, 20000);
    if (!r.launched || r.timedOut || r.exitCode != 0) {
        std::cerr << "[control] push failed (code " << r.exitCode << ")" << std::endl;
        return false;
    }
    std::cout << "[control] dex pushed to /data/local/tmp/scln-agent.dex" << std::endl;
    return true;
}

bool ControlChannel::QueryDisplaySize(int& w, int& h) {
    std::wstring args = L"-s " + Utf8ToWide(m_Serial) + L" shell wm size";
    AdbResult r = RunAdbCommand(m_AdbPath, args, 8000);
    if (!r.launched || r.timedOut || r.exitCode != 0) return false;

    std::string out = r.output;
    size_t start = out.find("Physical size:");
    size_t scan = (start == std::string::npos) ? 0 : start + strlen("Physical size:");
    size_t i = scan;
    while (i < out.size()) {
        if (out[i] >= '0' && out[i] <= '9') {
            size_t s = i;
            while (i < out.size() && out[i] >= '0' && out[i] <= '9') ++i;
            if (i < out.size() && out[i] == 'x') {
                size_t j = i + 1;
                size_t s2 = j;
                while (j < out.size() && out[j] >= '0' && out[j] <= '9') ++j;
                if (j > s2) {
                    w = std::stoi(out.substr(s, i - s));
                    h = std::stoi(out.substr(s2, j - s2));
                    std::cout << "[control] display size " << w << "x" << h << std::endl;
                    return true;
                }
            }
        }
        ++i;
    }
    std::cerr << "[control] could not parse display size from: " << out << std::endl;
    return false;
}

bool ControlChannel::LaunchAgent() {
    if (m_DisplayW <= 0 || m_DisplayH <= 0) {
        std::cerr << "[control] display size unknown - cannot launch agent" << std::endl;
        return false;
    }

    std::wstringstream cmd;
    cmd << L"-s " << Utf8ToWide(m_Serial)
        << L" shell CLASSPATH=/data/local/tmp/scln-agent.dex app_process /system/bin"
        << L" com.superclone.control.Server scln-control " << m_DisplayW << L" " << m_DisplayH;
    std::wstring fullCmd = L"\"" + m_AdbPath + L"\" " + cmd.str();

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = INVALID_HANDLE_VALUE, writePipe = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        std::cerr << "[control] pipe creation failed" << std::endl;
        return false;
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    si.hStdInput = INVALID_HANDLE_VALUE;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = fullCmd;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (!ok) {
        CloseHandle(readPipe);
        std::cerr << "[control] failed to launch agent shell: " << GetLastError() << std::endl;
        return false;
    }
    CloseHandle(pi.hThread);
    m_AgentProcess = pi.hProcess;
    m_AgentPid = pi.dwProcessId;
    m_AgentReadPipe = readPipe;
    m_AgentRunning = true;
    m_AgentLogThread = std::thread([this]() { AgentLogDrainer(); });
    std::cout << "[control] agent launched (pid " << m_AgentPid << ")" << std::endl;
    return true;
}

void ControlChannel::AgentLogDrainer() {
    HANDLE readPipe = reinterpret_cast<HANDLE>(m_AgentReadPipe);
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(readPipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
        std::string chunk(buf, got);
        std::cout << "[agent] " << chunk;
        if (!chunk.empty() && chunk.back() != '\n') std::cout << std::endl;
    }
    m_AgentRunning = false;
    std::cout << "[control] agent process exited" << std::endl;
    CloseHandle(readPipe);
    m_AgentReadPipe = nullptr;
}

bool ControlChannel::SetupForward(int& localPort) {
    std::wstring args = L"-s " + Utf8ToWide(m_Serial)
                      + L" forward tcp:0 localabstract:scln-control";
    AdbResult r = RunAdbCommand(m_AdbPath, args, 8000);
    if (!r.launched || r.timedOut || r.exitCode != 0 || r.output.empty()) {
        std::cerr << "[control] forward failed (code " << r.exitCode << ")" << std::endl;
        return false;
    }
    // adb prints the chosen local port, e.g. "0.0.0.0:37462" or "37462".
    std::string out = r.output;
    size_t colon = out.find_last_of(':');
    std::string portStr = (colon != std::string::npos) ? out.substr(colon + 1) : out;
    std::string digits;
    for (char c : portStr) if (c >= '0' && c <= '9') digits += c;
    if (digits.empty()) {
        std::cerr << "[control] could not parse forward port from: " << out << std::endl;
        return false;
    }
    localPort = std::stoi(digits);
    std::cout << "[control] forwarded tcp:" << localPort
              << " -> localabstract:scln-control" << std::endl;
    return true;
}

bool ControlChannel::ConnectLocal(int localPort) {
    for (int attempt = 0; attempt < 25; ++attempt) {
        m_Socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_Socket == INVALID_SOCKET) {
            std::cerr << "[control] socket() failed: " << WSAGetLastError() << std::endl;
            return false;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<u_short>(localPort));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(m_Socket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            std::cout << "[control] connected to 127.0.0.1:" << localPort << std::endl;
            m_Connected = true;
            return true;
        }
        closesocket(m_Socket);
        m_Socket = INVALID_SOCKET;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    std::cerr << "[control] could not connect to local forward after retries" << std::endl;
    return false;
}

bool ControlChannel::Start(const std::wstring& adbPath, const std::string& serial,
                           const std::wstring& dexPathOnPc) {
    m_AdbPath = adbPath;
    m_Serial = serial;
    m_DexPathOnPc = dexPathOnPc;

    // WSAStartup is ref-counted; safe even if Main already initialized it.
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    if (m_AdbPath.empty()) {
        std::cerr << "[control] no adb path provided" << std::endl;
        return false;
    }
    if (m_Serial.empty() && !DiscoverSerial()) {
        std::cerr << "[control] no device serial (connect a device or pass one)" << std::endl;
        return false;
    }
    if (!PushDex()) return false;
    if (!QueryDisplaySize(m_DisplayW, m_DisplayH)) return false;
    if (!LaunchAgent()) return false;

    int port = 0;
    if (!SetupForward(port)) { Stop(); return false; }
    m_LocalPort = port;
    if (!ConnectLocal(port)) { Stop(); return false; }
    return true;
}

void ControlChannel::Stop() {
    m_Connected = false;
    if (m_Socket != INVALID_SOCKET) {
        closesocket(m_Socket);
        m_Socket = INVALID_SOCKET;
    }
    if (m_LocalPort != 0 && !m_AdbPath.empty()) {
        std::wstring args = L"-s " + Utf8ToWide(m_Serial)
                          + L" forward --remove tcp:" + std::to_wstring(m_LocalPort);
        RunAdbCommand(m_AdbPath, args, 5000);
        m_LocalPort = 0;
    }
    if (m_AgentProcess != nullptr) {
        TerminateProcess(reinterpret_cast<HANDLE>(m_AgentProcess), 1);
        WaitForSingleObject(reinterpret_cast<HANDLE>(m_AgentProcess), 2000);
        CloseHandle(reinterpret_cast<HANDLE>(m_AgentProcess));
        m_AgentProcess = nullptr;
    }
    if (m_AgentLogThread.joinable()) m_AgentLogThread.join();

    // Best-effort: kill any orphaned agent left on the device.
    if (!m_AdbPath.empty()) {
        std::wstring killArgs = L"-s " + Utf8ToWide(m_Serial)
            + L" shell \"pkill -9 -f com.superclone.control.Server\"";
        RunAdbCommand(m_AdbPath, killArgs, 5000);
    }
    std::cout << "[control] channel stopped" << std::endl;
}

bool ControlChannel::SendPointer(uint8_t type, float nx, float ny, float pressure, bool stylus) {
    if (!m_Connected.load()) return false;

    const int inx = static_cast<int>(std::max(0.0f, std::min(1.0f, nx)) * 65535.0f + 0.5f);
    const int iny = static_cast<int>(std::max(0.0f, std::min(1.0f, ny)) * 65535.0f + 0.5f);
    const int ip  = static_cast<int>(std::max(0.0f, std::min(1.0f, pressure)) * 65535.0f + 0.5f);

    uint8_t buf[9];
    buf[0] = static_cast<uint8_t>(type & 0xFF);
    buf[1] = static_cast<uint8_t>((inx >> 8) & 0xFF);
    buf[2] = static_cast<uint8_t>(inx & 0xFF);
    buf[3] = static_cast<uint8_t>((iny >> 8) & 0xFF);
    buf[4] = static_cast<uint8_t>(iny & 0xFF);
    buf[5] = static_cast<uint8_t>((ip >> 8) & 0xFF);
    buf[6] = static_cast<uint8_t>(ip & 0xFF);
    buf[7] = stylus ? 0x01 : 0x00;
    buf[8] = 0x00;

    std::lock_guard<std::mutex> lock(m_SendMutex);
    if (m_Socket == INVALID_SOCKET) return false;

    int total = 0;
    while (total < static_cast<int>(sizeof(buf))) {
        int n = send(m_Socket, reinterpret_cast<const char*>(buf) + total,
                     static_cast<int>(sizeof(buf)) - total, 0);
        if (n <= 0) {
            std::cerr << "[control] send failed: " << WSAGetLastError() << std::endl;
            m_Connected = false;
            return false;
        }
        total += n;
    }
    return true;
}

} // namespace superclone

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
#include <vector>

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
    int ready = 0;
    while (std::getline(lines, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line.find("List of devices") != std::string::npos) continue;
        if (line.rfind("* daemon", 0) == 0) continue;
        size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string serial = line.substr(0, tab);
        std::string state = line.substr(tab + 1);
        if (state == "device") {
            if (m_Serial.empty()) m_Serial = serial;
            ++ready;
        }
    }
    if (ready == 0) return false;
    // Only reached when the caller had no serial to give us, so this picks the
    // first ready device. With more than one attached that is a coin toss, and
    // control landing on the wrong tablet is confusing enough to be worth
    // saying out loud rather than discovering by watching the wrong screen.
    if (ready > 1) {
        std::cerr << "[control] " << ready << " devices are ready - using "
                  << m_Serial << ". Pass a serial to choose deliberately."
                  << std::endl;
    } else {
        std::cout << "[control] auto-selected device " << m_Serial << std::endl;
    }
    return true;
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
    // Primary: the CURRENT (rotation-applied) logical size. `wm size` reports the
    // natural/portrait resolution, which is wrong when the tablet runs landscape
    // - the agent would then map normalized coords onto swapped dims and inject
    // a rotated pointer. `dumpsys window displays` exposes `cur=WxH` for the
    // active rotation (vs `init=WxH` natural), so prefer it.
    {
        std::wstring args = L"-s " + Utf8ToWide(m_Serial) + L" shell dumpsys window displays";
        AdbResult r = RunAdbCommand(m_AdbPath, args, 8000);
        if (r.launched && !r.timedOut) {
            const std::string out = r.output;
            // Pick the DEFAULT display (mDisplayId=0), not our reverse-capture
            // VirtualDisplay (a separate mDisplayId whose cur= is the encoder size,
            // e.g. 1280x800). Anchor the cur= search after "mDisplayId=0".
            size_t anchor = out.find("mDisplayId=0");
            size_t cur = out.find("cur=", anchor == std::string::npos ? 0 : anchor);
            if (cur != std::string::npos) {
                size_t i = cur + strlen("cur=");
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
                                m_DisplayRotation = QueryRotation();
                                std::cout << "[control] control display " << w << "x" << h
                                          << " rot=" << m_DisplayRotation << " (dumpsys cur)" << std::endl;
                                return true;
                            }
                        }
                    }
                    ++i;
                }
            }
        }
    }
    // Fallback: `wm size` gives the natural size; swap to landscape if the
    // current rotation is 1 or 3 (90/270).
    if (QueryDisplaySizeWm(w, h)) {
        const int rot = QueryRotation();
        if (rot == 1 || rot == 3) { int t = w; w = h; h = t; }
        m_DisplayRotation = rot;
        std::cout << "[control] control display " << w << "x" << h
                  << " rot=" << rot << " (wm fallback)" << std::endl;
        return true;
    }
    std::cerr << "[control] could not determine display size" << std::endl;
    return false;
}

bool ControlChannel::QueryDisplaySizeWm(int& w, int& h) {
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
                    return true;
                }
            }
        }
        ++i;
    }
    return false;
}

int ControlChannel::QueryRotation() {
    // ROTATION_90/180/270 -> 1/2/3. `mCurrentRotation` in `dumpsys display` is
    // the most reliable single source; fall back to 0 if undetectable.
    std::wstring args = L"-s " + Utf8ToWide(m_Serial) + L" shell dumpsys display";
    AdbResult r = RunAdbCommand(m_AdbPath, args, 8000);
    if (!r.launched || r.timedOut) return 0;
    const std::string out = r.output;
    size_t pos = out.find("mCurrentRotation");
    if (pos == std::string::npos) return 0;
    const std::string rest = out.substr(pos);
    const char* sym[] = { "ROTATION_0", "ROTATION_90", "ROTATION_180", "ROTATION_270" };
    const int val[] = { 0, 1, 2, 3 };
    for (int k = 1; k < 4; ++k) {
        if (rest.find(sym[k]) != std::string::npos) return val[k];
    }
    if (rest.find(sym[0]) != std::string::npos) return 0;
    // numeric form "mCurrentRotation=1"
    size_t i = 0;
    while (i < rest.size() && (rest[i] < '0' || rest[i] > '9')) ++i;
    if (i < rest.size()) {
        size_t s = i;
        while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9') ++i;
        return std::stoi(rest.substr(s, i - s));
    }
    return 0;
}

bool ControlChannel::LaunchAgent() {
    if (m_DisplayW <= 0 || m_DisplayH <= 0) {
        std::cerr << "[control] display size unknown - cannot launch agent" << std::endl;
        return false;
    }

    // Kill any stale agent so the abstract socket "scln-control" is free and we
    // never land in "Address already in use". The process name is app_process,
    // not com.superclone.control, so match on the command line instead.
    {
        std::wstring killArgs = L"-s " + Utf8ToWide(m_Serial)
            + L" shell \"for p in /proc/[0-9]*; do grep -qa com.superclone.control $p/cmdline 2>/dev/null && kill -9 ${p##*/} 2>/dev/null; done; true\"";
        RunAdbCommand(m_AdbPath, killArgs, 5000);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    std::wstringstream cmd;
    cmd << L"-s " << Utf8ToWide(m_Serial)
        << L" shell CLASSPATH=/data/local/tmp/scln-agent.dex app_process /system/bin"
        << L" com.superclone.control.Server server scln-control " << m_DisplayW << L" " << m_DisplayH;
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
    // The agent sends one ready byte (0xAA) right after accept(); we must read it
    // before considering the channel live. adb accepts the PC's connect()
    // immediately (local side) but the bridge to the device-side abstract socket
    // may not be wired yet, leaving a half-open connection whose first send is
    // reset (WSAECONNABORTED). So: connect, set a recv timeout, read the byte,
    // and only mark connected on 0xAA - otherwise re-connect (the forward
    // persists) up to 10 times.
    const int MAX_ATTEMPTS = 10;
    const int RETRY_SLEEP_MS = 200;
    const int READY_TIMEOUT_MS = 800;
    constexpr uint8_t READY_BYTE = 0xAA;

    for (int attempt = 0; attempt < MAX_ATTEMPTS; ++attempt) {
        m_Socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_Socket == INVALID_SOCKET) {
            std::cerr << "[control] socket() failed: " << WSAGetLastError() << std::endl;
            return false;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<u_short>(localPort));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(m_Socket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(m_Socket);
            m_Socket = INVALID_SOCKET;
            std::this_thread::sleep_for(std::chrono::milliseconds(RETRY_SLEEP_MS));
            continue;
        }

        // Bound the handshake read so a half-open connection cannot hang forever.
        DWORD rcvTimeout = READY_TIMEOUT_MS;
        setsockopt(m_Socket, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&rcvTimeout), sizeof(rcvTimeout));

        uint8_t b = 0;
        int n = recv(m_Socket, reinterpret_cast<char*>(&b), 1, 0);
        if (n == 1 && b == READY_BYTE) {
            // Clear the recv timeout so the socket behaves normally for sending.
            rcvTimeout = 0;
            setsockopt(m_Socket, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&rcvTimeout), sizeof(rcvTimeout));

            // Bound every send. adb multiplexes control over the same USB pipe as
            // the video, so a stalled bridge used to park the caller inside send()
            // indefinitely. The sender thread absorbs that now, but an unbounded
            // send would still wedge the queue behind one dead write.
            DWORD sndTimeout = 2000;
            setsockopt(m_Socket, SOL_SOCKET, SO_SNDTIMEO,
                       reinterpret_cast<const char*>(&sndTimeout), sizeof(sndTimeout));

            std::cout << "[control] connected to 127.0.0.1:" << localPort
                      << " (handshake 0xAA ok)" << std::endl;
            m_Connected = true;
            m_SenderRunning = true;
            m_SenderThread = std::thread(&ControlChannel::SenderLoop, this);
            return true;
        }

        // Bad/missing byte (timeout, 0, or wrong value): reset and retry.
        std::cerr << "[control] ready-byte handshake failed (n=" << n
                  << ", byte=0x" << std::hex << int(b) << std::dec
                  << ") - retrying connect (" << (attempt + 1) << "/"
                  << MAX_ATTEMPTS << ")" << std::endl;
        closesocket(m_Socket);
        m_Socket = INVALID_SOCKET;
        std::this_thread::sleep_for(std::chrono::milliseconds(RETRY_SLEEP_MS));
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

    // Seed the last-sent size with the launch size so the poller only re-sends
    // when the live display size actually changes (rotation).
    m_LastSentW = m_DisplayW;
    m_LastSentH = m_DisplayH;
    m_RotationRunning = true;
    m_RotationThread = std::thread([this]() { RotationPoller(); });
    return true;
}

void ControlChannel::Stop() {
    m_Connected = false;
    m_RotationRunning = false;
    if (m_RotationThread.joinable()) {
        m_RotationThread.join();
        std::cout << "[control] rotation poller stopped" << std::endl;
    }
    // Wake the sender before the socket closes under it, so it exits through the
    // running flag rather than through a write error.
    if (m_SenderRunning.exchange(false)) {
        m_QueueWake.notify_all();
        if (m_SenderThread.joinable()) m_SenderThread.join();
        const SendStats s = Stats();
        std::cout << "[control] sender stopped queued=" << s.queued
                  << " sent=" << s.sent << " coalesced=" << s.coalesced
                  << " dropped=" << s.dropped << std::endl;
        std::lock_guard<std::mutex> lock(m_QueueMutex);
        m_Queue.clear();
    }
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
            + L" shell \"for p in /proc/[0-9]*; do grep -qa com.superclone.control $p/cmdline 2>/dev/null && kill -9 ${p##*/} 2>/dev/null; done; true\"";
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

    return Enqueue(buf, sizeof(buf), type);
}

bool ControlChannel::SendSetDisplay(int w, int h) {
    if (!m_Connected.load()) return false;
    if (w <= 0 || w > 65535 || h <= 0 || h > 65535) return false;

    uint8_t buf[9];
    buf[0] = static_cast<uint8_t>(5 & 0xFF);            // TYPE_SET_DISPLAY
    buf[1] = static_cast<uint8_t>((w >> 8) & 0xFF);      // displayW high
    buf[2] = static_cast<uint8_t>(w & 0xFF);            // displayW low
    buf[3] = static_cast<uint8_t>((h >> 8) & 0xFF);      // displayH high
    buf[4] = static_cast<uint8_t>(h & 0xFF);            // displayH low
    buf[5] = 0x00;
    buf[6] = 0x00;
    buf[7] = 0x00;
    buf[8] = 0x00;

    return Enqueue(buf, sizeof(buf), 5);
}

// Pointer motion is the only thing that arrives faster than the agent can
// consume it, and only its newest value carries meaning. Everything else is an
// event whose order and existence matter.
static bool IsCoalescible(uint8_t type) {
    return type == 1 /* MOVE */ || type == 3 /* HOVER */;
}

bool ControlChannel::Enqueue(const uint8_t* data, size_t len, uint8_t type) {
    if (!m_Connected.load() || !m_SenderRunning.load()) return false;
    {
        std::lock_guard<std::mutex> lock(m_QueueMutex);

        // A newer position supersedes an unsent one. This keeps the queue at a
        // couple of entries during a fast drag instead of building a backlog
        // that would make the cursor lag behind the mouse by whole seconds.
        if (IsCoalescible(type) && !m_Queue.empty() && m_Queue.back().type == type) {
            m_Queue.back().bytes.assign(data, data + len);
            m_Coalesced.fetch_add(1);
            return true;
        }

        if (m_Queue.size() >= MAX_QUEUED_COMMANDS) {
            // The socket is stalled. Shed the oldest motion rather than an event:
            // losing an intermediate position is invisible, losing an UP is not.
            auto victim = std::find_if(m_Queue.begin(), m_Queue.end(),
                                       [](const OutCommand& c) { return IsCoalescible(c.type); });
            if (victim != m_Queue.end()) {
                m_Queue.erase(victim);
            } else if (IsCoalescible(type)) {
                m_DroppedCommands.fetch_add(1);
                return false;
            } else {
                // Nothing sheddable and this is an event: let the queue grow
                // rather than corrupt gesture state. If we are here the channel
                // is already in trouble and the send timeout will surface it.
                m_DroppedCommands.fetch_add(1);
            }
        }

        m_Queue.push_back(OutCommand{ type, std::vector<uint8_t>(data, data + len) });
        m_Queued.fetch_add(1);
    }
    m_QueueWake.notify_one();
    return true;
}

void ControlChannel::SenderLoop() {
    while (m_SenderRunning.load()) {
        OutCommand cmd;
        {
            std::unique_lock<std::mutex> lock(m_QueueMutex);
            m_QueueWake.wait(lock, [this] {
                return !m_Queue.empty() || !m_SenderRunning.load();
            });
            if (!m_SenderRunning.load()) break;
            cmd = std::move(m_Queue.front());
            m_Queue.pop_front();
        }
        if (SendAll(cmd.bytes.data(), cmd.bytes.size())) {
            m_Sent.fetch_add(1);
        } else {
            // SendAll already marked the channel down and logged the reason.
            // Discard the backlog: it is addressed to a socket that is gone.
            std::lock_guard<std::mutex> lock(m_QueueMutex);
            m_Queue.clear();
        }
    }
}

ControlChannel::SendStats ControlChannel::Stats() const {
    SendStats s;
    s.queued = m_Queued.load();
    s.sent = m_Sent.load();
    s.coalesced = m_Coalesced.load();
    s.dropped = m_DroppedCommands.load();
    {
        std::lock_guard<std::mutex> lock(m_QueueMutex);
        s.depth = m_Queue.size();
    }
    return s;
}

bool ControlChannel::SendAll(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(m_SendMutex);
    if (m_Socket == INVALID_SOCKET) return false;

    size_t total = 0;
    while (total < len) {
        int n = send(m_Socket, reinterpret_cast<const char*>(data) + total,
                     static_cast<int>(len - total), 0);
        if (n <= 0) {
            std::cerr << "[control] send failed: " << WSAGetLastError() << std::endl;
            m_Connected = false;
            return false;
        }
        total += static_cast<size_t>(n);
    }
    return true;
}

bool ControlChannel::SendKey(uint16_t androidKeyCode, uint8_t action, uint8_t meta) {
    if (!m_Connected.load()) return false;

    uint8_t buf[9];
    buf[0] = 6;                                          // TYPE_KEY
    buf[1] = static_cast<uint8_t>((androidKeyCode >> 8) & 0xFF);
    buf[2] = static_cast<uint8_t>(androidKeyCode & 0xFF);
    buf[3] = static_cast<uint8_t>(action & 0xFF);
    buf[4] = static_cast<uint8_t>(meta & 0xFF);
    buf[5] = 0x00;
    buf[6] = 0x00;
    buf[7] = 0x00;
    buf[8] = 0x00;
    return Enqueue(buf, sizeof(buf), 6);
}

bool ControlChannel::SendText(const std::wstring& utf16) {
    if (!m_Connected.load()) return false;
    const std::string utf8 = WideToUtf8(utf16);
    if (utf8.size() > 0xFFFF) return false;

    const size_t len = utf8.size();
    std::vector<uint8_t> buf;
    buf.reserve(3 + len);
    buf.push_back(7);                                    // TYPE_TEXT
    buf.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(len & 0xFF));
    for (unsigned char c : utf8) buf.push_back(c);
    return Enqueue(buf.data(), buf.size(), 7);
}

void ControlChannel::RotationPoller() {
    constexpr int POLL_MS = 700;
    while (m_RotationRunning.load()) {
        // Only poll while the channel is actually live; otherwise just wait.
        if (m_Connected.load()) {
            int w = 0, h = 0;
            if (QueryDisplaySize(w, h)) {
                if (w != m_LastSentW || h != m_LastSentH) {
                    if (SendSetDisplay(w, h)) {
                        m_LastSentW = w;
                        m_LastSentH = h;
                        std::cout << "[control] control display updated " << w << "x" << h << std::endl;
                    }
                }
            }
        }
        // Sleep in short slices so Stop() is responsive.
        for (int i = 0; i < POLL_MS / 50 && m_RotationRunning.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

} // namespace superclone

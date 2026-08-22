#include <iostream>
#include <string>
#include <thread>
#include <atomic>
#include <vector>
#include <cstring>
#include <algorithm>
#include "CaptureManager.h"
#include "Encoder.h"
#include "Protocol.h"
#include "InputInjector.h"
#include "Transport/AdbTransportManager.h"
#include "Connection/ConnectionManager.h"

using namespace superclone;

static std::atomic<bool> g_Running = true;

static BOOL WINAPI ConsoleHandler(DWORD signal) {
    if (signal == CTRL_C_EVENT || signal == CTRL_CLOSE_EVENT) {
        g_Running = false;
        return TRUE;
    }
    return FALSE;
}

int main(int argc, char* argv[]) {
    bool testPattern = false;
    bool listDisplays = false;
    uint16_t wifiPort = 8081;
    UINT displayIndex = 0;
    Encoder::Pref encoderPref = Encoder::Pref::Auto;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--test-pattern") == 0) testPattern = true;
        else if (std::strcmp(argv[i], "--list-displays") == 0) listDisplays = true;
        else if (std::strcmp(argv[i], "--display") == 0 && i + 1 < argc) displayIndex = UINT(std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--wifi-port") == 0 && i + 1 < argc) wifiPort = uint16_t(std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--encoder") == 0 && i + 1 < argc) {
            const char* v = argv[++i];
            if (std::strcmp(v, "qsv") == 0 || std::strcmp(v, "intel") == 0) encoderPref = Encoder::Pref::QuickSync;
            else if (std::strcmp(v, "nvenc") == 0 || std::strcmp(v, "nvidia") == 0) encoderPref = Encoder::Pref::Nvenc;
        }
        else if (std::strcmp(argv[i], "--help") == 0) {
            std::cout << "SuperCloneServer [--display N] [--list-displays] [--test-pattern]\n"
                         "                 [--encoder auto|qsv|nvenc] [--wifi-port P]\n"
                      << "  --display N       which monitor to stream (0 = primary; use --list-displays)\n"
                      << "                    point this at the virtual display for Extend mode\n"
                      << "  --encoder qsv     force Intel Quick Sync (use if the Quadro misbehaves)\n"
                      << "  --encoder nvenc   force the NVIDIA encoder\n";
            return 0;
        }
    }

    std::cout << "SuperClone Server starting..." << (testPattern ? " [test-pattern mode]" : "") << std::endl;
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);
    // Physical-pixel coordinates everywhere (capture, metrics, pen injection),
    // regardless of per-monitor display scaling.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    std::cout << "Available displays:" << std::endl;
    CaptureManager::ListOutputs();
    if (listDisplays) return 0;

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "WSAStartup failed" << std::endl;
        return -1;
    }

    // Capture/encoder come FIRST so the handshake advertises the true stream
    // dimensions - the client letterboxes and maps touch from these.
    CaptureManager captureMgr;
    Encoder encoder;
    bool capturePipeline = false;
    if (!testPattern) {
        if (captureMgr.Initialize(displayIndex) &&
            encoder.Initialize(captureMgr.GetDevice(), captureMgr.Width(), captureMgr.Height(),
                               60, 15'000'000 /*15 Mbit/s CBR*/, encoderPref)) {
            capturePipeline = true;
        } else {
            std::cerr << "Capture/encoder init failed - falling back to --test-pattern mode" << std::endl;
            testPattern = true;
        }
    }

    ConnectionManager connectionMgr;
    ConnectionManager::Config config;
    config.wifiPort = wifiPort;
    if (capturePipeline) {
        config.width = uint16_t(captureMgr.Width());
        config.height = uint16_t(captureMgr.Height());
    }

    const UINT injectWidth = capturePipeline ? captureMgr.Width() : UINT(GetSystemMetrics(SM_CXSCREEN));
    const UINT injectHeight = capturePipeline ? captureMgr.Height() : UINT(GetSystemMetrics(SM_CYSCREEN));
    const LONG injectOriginX = capturePipeline ? captureMgr.OriginX() : 0;
    const LONG injectOriginY = capturePipeline ? captureMgr.OriginY() : 0;

    InputInjector injector;
    const bool penReady = injector.Initialize();

    std::atomic<uint64_t> inputCount{ 0 };
    if (!connectionMgr.Start(
            config,
            [&injector, &inputCount, injectWidth, injectHeight, injectOriginX, injectOriginY, penReady](const InputEvent& ev) {
                if (penReady) injector.Inject(ev, injectWidth, injectHeight, injectOriginX, injectOriginY);
                uint64_t n = ++inputCount;
                if (ev.action == 0 || n % 300 == 0) {
                    std::cout << "[input] action=" << int(ev.action)
                              << " x=" << ev.x << " y=" << ev.y
                              << " p=" << ev.pressure << " (#" << n << ")" << std::endl;
                }
            },
            [](const std::string& message) {
                std::cout << "[conn] " << message << std::endl;
            })) {
        WSACleanup();
        return -1;
    }

    AdbTransportManager adbMgr;
    if (adbMgr.Initialize()) {
        std::wcout << L"[adb] using " << adbMgr.AdbPath() << std::endl;
        adbMgr.Start(8080 /*tablet-side port*/, connectionMgr.UsbPort(),
            [](AdbTransportManager::DeviceEvent ev, const std::string& serial, const std::string& detail) {
                const char* name = "?";
                switch (ev) {
                case AdbTransportManager::DeviceEvent::AdbMissing:    name = "ADB-MISSING"; break;
                case AdbTransportManager::DeviceEvent::Ready:         name = "USB-READY"; break;
                case AdbTransportManager::DeviceEvent::Unauthorized:  name = "UNAUTHORIZED"; break;
                case AdbTransportManager::DeviceEvent::Offline:       name = "OFFLINE"; break;
                case AdbTransportManager::DeviceEvent::Lost:          name = "USB-LOST"; break;
                case AdbTransportManager::DeviceEvent::ReverseFailed: name = "REVERSE-FAILED"; break;
                }
                std::cout << "[adb] " << name << (serial.empty() ? "" : " " + serial)
                          << (detail.empty() ? "" : " - " + detail) << std::endl;
            });
    } else {
        std::cout << "[adb] adb.exe not found - USB mode unavailable, Wi-Fi only. "
                     "Set SUPERCLONE_ADB or install platform-tools." << std::endl;
    }

    uint32_t syntheticSeq = 0;
    const auto frameInterval = std::chrono::microseconds(1000000 / config.fps);
    auto nextFrame = std::chrono::steady_clock::now();
    auto lastEncode = std::chrono::steady_clock::now() - frameInterval;
    auto nextEncodeDue = std::chrono::steady_clock::now();
    bool pendingDirty = false;  // a captured change still waiting for the fps gate
    bool sessionWasActive = false;
    uint64_t statFrames = 0, statBytes = 0;
    uint64_t statEncodeCalls = 0, statEncodeUs = 0, statSendUs = 0;
    uint64_t statCaptureAcquires = 0, statCaptureTimeouts = 0, statSourcePresents = 0;
    uint64_t statPacingWaits = 0, statPacingWaitUs = 0, statKeepalives = 0;
    auto statWindowStart = std::chrono::steady_clock::now();

    while (g_Running) {
        if (!connectionMgr.HasActiveSession()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            nextFrame = std::chrono::steady_clock::now();
            sessionWasActive = false;
            continue;
        }

        if (!sessionWasActive) {
            const auto now = std::chrono::steady_clock::now();
            sessionWasActive = true;
            pendingDirty = false;
            nextEncodeDue = now;
            statWindowStart = now;
            statFrames = statBytes = statEncodeCalls = statEncodeUs = statSendUs = 0;
            statCaptureAcquires = statCaptureTimeouts = statSourcePresents = 0;
            statPacingWaits = statPacingWaitUs = statKeepalives = 0;
        }

        if (testPattern) {
            // Synthetic transport-validation frames: the client counts them
            // (FLAG_VIDEO_SYNTHETIC) instead of decoding.
            std::vector<uint8_t> payload(2048, 0);
            std::memcpy(payload.data(), "SCLNTEST", 8);
            uint32_t seq = syntheticSeq++;
            payload[8] = uint8_t(seq >> 24); payload[9] = uint8_t(seq >> 16);
            payload[10] = uint8_t(seq >> 8); payload[11] = uint8_t(seq);

            uint8_t flags = FLAG_VIDEO_SYNTHETIC;
            if (connectionMgr.ConsumeKeyframeRequest()) flags |= FLAG_VIDEO_CONFIG;
            connectionMgr.SendVideoFrame(payload.data(), payload.size(), flags);

            nextFrame += frameInterval;
            std::this_thread::sleep_until(nextFrame);
        } else if (capturePipeline) {
            // Short poll: a long wait here plus the encoder drain used to stack
            // into ~160ms per frame (~6fps). The fps cap below does the pacing.
            ID3D11Texture2D* frame = captureMgr.AcquireLatestFrame(8);
            if (frame) {
                ++statCaptureAcquires;
                statSourcePresents += std::max(1u, captureMgr.LastAccumulatedFrames());
                // A change arrived. If the fps gate suppresses it we must NOT
                // forget it: duplication is change-driven, so the suppressed
                // frame would otherwise wait for the 500ms keepalive - the
                // single worst source of perceived lag.
                pendingDirty = true;
            } else {
                ++statCaptureTimeouts;
                // A cursor moving over an otherwise static desktop produces no
                // duplication frame at all - repaint it ourselves so the mirror
                // does not look frozen.
                if (captureMgr.RefreshCursorOnly()) pendingDirty = true;
                frame = captureMgr.LatestFrame();
            }

            if (frame) {
                // Cap to the negotiated fps (the monitor may refresh at 75Hz+).
                // When a changed frame arrives just before the deadline, wait
                // only the precise remainder HERE. The old loop deferred it,
                // then paid another fixed 8ms AcquireNextFrame timeout before
                // reconsidering it, turning ~60Hz jitter into ~43fps output.
                auto now = std::chrono::steady_clock::now();
                const bool keepalive = !pendingDirty &&
                    now - lastEncode >= std::chrono::milliseconds(500);
                if (pendingDirty && now < nextEncodeDue) {
                    const auto waitStarted = now;
                    std::this_thread::sleep_until(nextEncodeDue);
                    now = std::chrono::steady_clock::now();
                    ++statPacingWaits;
                    statPacingWaitUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                        now - waitStarted).count());
                }
                if (pendingDirty || keepalive) {
                    bool force = connectionMgr.ConsumeKeyframeRequest();
                    std::vector<uint8_t> encoded;
                    bool isKeyframe = false;
                    const auto encodeStarted = std::chrono::steady_clock::now();
                    const bool accepted = encoder.EncodeFrame(frame, force, encoded, isKeyframe);
                    const auto encodeFinished = std::chrono::steady_clock::now();
                    ++statEncodeCalls;
                    statEncodeUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                        encodeFinished - encodeStarted).count());
                    if (accepted) {
                        pendingDirty = false;
                        lastEncode = encodeFinished; // only once the frame really entered the encoder
                        nextEncodeDue = encodeFinished + frameInterval;
                        if (keepalive) ++statKeepalives;
                        if (!encoded.empty()) {
                            const auto sendStarted = std::chrono::steady_clock::now();
                            const bool sent = connectionMgr.SendVideoFrame(
                                encoded.data(), encoded.size(), isKeyframe ? FLAG_VIDEO_CONFIG : 0);
                            const auto sendFinished = std::chrono::steady_clock::now();
                            statSendUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                sendFinished - sendStarted).count());
                            if (sent) {
                                statFrames++;
                                statBytes += encoded.size();
                            }
                        }
                    }
                }
            }

            auto now = std::chrono::steady_clock::now();
            if (now - statWindowStart >= std::chrono::seconds(5)) {
                double secs = std::chrono::duration<double>(now - statWindowStart).count();
                const double encodedN = statEncodeCalls ? double(statEncodeCalls) : 1.0;
                const double sentN = statFrames ? double(statFrames) : 1.0;
                const uint64_t coalesced = statSourcePresents > statCaptureAcquires
                    ? statSourcePresents - statCaptureAcquires : 0;
                std::cout << "[video] " << statFrames / secs << " fps, "
                          << (statBytes * 8.0 / secs) / 1e6 << " Mbit/s"
                          << " | capture " << statCaptureAcquires / secs << "/s"
                          << " source " << statSourcePresents / secs << "/s"
                          << " coalesced=" << coalesced
                          << " timeouts=" << statCaptureTimeouts
                          << " | pacing-waits=" << statPacingWaits
                          << " avg=" << (statPacingWaits ? statPacingWaitUs / statPacingWaits : 0) / 1000.0 << "ms"
                          << " keepalive=" << statKeepalives
                          << " | encode " << (statEncodeUs / encodedN) / 1000.0 << "ms"
                          << ", send " << (statSendUs / sentN) / 1000.0 << "ms" << std::endl;
                statFrames = 0;
                statBytes = 0;
                statEncodeCalls = 0;
                statEncodeUs = 0;
                statSendUs = 0;
                statCaptureAcquires = 0;
                statCaptureTimeouts = 0;
                statSourcePresents = 0;
                statPacingWaits = 0;
                statPacingWaitUs = 0;
                statKeepalives = 0;
                statWindowStart = now;
            }
        }
    }

    std::cout << "SuperClone Server stopping..." << std::endl;
    adbMgr.Stop();          // removes only our own reverse mapping
    connectionMgr.Stop();
    injector.Shutdown();
    WSACleanup();
    return 0;
}

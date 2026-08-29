#include <iostream>
#include <fstream>
#include <string>
#include <thread>
#include <atomic>
#include <vector>
#include <cstring>
#include <algorithm>
#include "CaptureManager.h"
#include "CompositionPin.h"
#include "Encoder.h"
#include "Protocol.h"
#include "MirrorState.h"
#include "ProtocolGate.h"
#include "ReverseVideoSink.h"
#include "InputInjector.h"
#include "Transport/AdbTransportManager.h"
#include "Transport/AdbProcess.h"
#include "ControlChannel.h"
#include "AppUi.h"
#include "StatusBoard.h"
#include "Settings.h"
#include "Connection/ConnectionManager.h"
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

using namespace superclone;

static std::atomic<bool> g_Running = true;

// Everything this program says goes through std::cout, and for three
// debugging rounds in a row the answer to "what did the server do?" was
// "nobody knows - it was launched from the shortcut and the console text went
// nowhere". A tee: every line still reaches the console, and also lands in
// SuperClone.log beside the exe, truncated on each start so the file is
// always exactly this run.
class TeeBuf : public std::streambuf {
public:
    TeeBuf(std::streambuf* console, std::streambuf* file)
        : m_Console(console), m_File(file) {}
private:
    int overflow(int c) override {
        if (c == EOF) return c;
        // The log must never take the program down with it - a full disk or a
        // locked file just means the console keeps working alone.
        if (m_File) m_File->sputc(char(c));
        return m_Console ? m_Console->sputc(char(c)) : c;
    }
    int sync() override {
        if (m_File) m_File->pubsync();
        return m_Console ? m_Console->pubsync() : 0;
    }
    std::streambuf* m_Console;
    std::streambuf* m_File;
};

static std::ofstream g_LogFile;
static TeeBuf* g_Tee = nullptr;

static void StartLogTee() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring path(exePath);
    const size_t sl = path.find_last_of(L"\\/");
    if (sl != std::wstring::npos) path = path.substr(0, sl);
    path += L"\\SuperClone.log";
    g_LogFile.open(path, std::ios::trunc);
    if (!g_LogFile.is_open()) return;   // console-only is fine
    g_Tee = new TeeBuf(std::cout.rdbuf(), g_LogFile.rdbuf());
    std::cout.rdbuf(g_Tee);
    std::cerr.rdbuf(g_Tee);
}

static double PercentileMs(std::vector<uint64_t> samplesUs, double percentile) {
    if (samplesUs.empty()) return 0.0;
    std::sort(samplesUs.begin(), samplesUs.end());
    const size_t index = size_t((samplesUs.size() - 1) * percentile + 0.5);
    return samplesUs[std::min(index, samplesUs.size() - 1)] / 1000.0;
}

static const char* DisplayTargetLabel(int target) {
    switch (target) {
    case 1: return "Screen 1";
    case 2: return "Screen 2";
    default: return "Drawing display";
    }
}

// Names for the [mirror] status log line, so a debugging session reads what
// the tablet actually reported instead of raw MIRROR_MODE_*/MIRROR_RESULT_*
// numbers. Deliberately local to Main.cpp - AppUi.cpp has its own ReasonText
// for the window, and the two must not be merged into a shared export: one
// speaks to a log file, the other to a window, and they will drift.
static const char* MirrorModeText(int mode) {
    switch (mode) {
    case MIRROR_MODE_FORWARD:              return "forward";
    case MIRROR_MODE_REVERSE_SCREEN:       return "reverse-screen";
    case MIRROR_MODE_REVERSE_FRONT_CAMERA: return "reverse-front-camera";
    case MIRROR_MODE_REVERSE_BACK_CAMERA:  return "reverse-back-camera";
    default:                               return "unknown-mode";
    }
}
static const char* MirrorProfileText(int profile) {
    switch (profile) {
    case MIRROR_PROFILE_SMOOTH: return "smooth";
    case MIRROR_PROFILE_SHARP:  return "sharp";
    case MIRROR_PROFILE_MAX:    return "max";
    default:                    return "unknown-profile";
    }
}
static const char* MirrorResultText(int result) {
    switch (result) {
    case MIRROR_RESULT_APPLIED:     return "applied";
    case MIRROR_RESULT_ROLLED_BACK: return "rolled-back";
    case MIRROR_RESULT_STOPPED:     return "stopped";
    case MIRROR_RESULT_IN_PROGRESS: return "in-progress";
    default:                        return "unknown-result";
    }
}
static const char* MirrorReasonText(int reason) {
    switch (reason) {
    case MIRROR_REASON_NONE:                 return "none";
    case MIRROR_REASON_CAMERA_PERMISSION:    return "camera permission refused";
    case MIRROR_REASON_CAMERA_UNAVAILABLE:   return "camera unavailable";
    case MIRROR_REASON_PROFILE_UNSUPPORTED:  return "profile unsupported";
    case MIRROR_REASON_ENCODER_FAILED:       return "encoder failed";
    case MIRROR_REASON_CONSENT_DENIED:       return "consent denied";
    case MIRROR_REASON_ACTIVITY_UNAVAILABLE: return "activity unavailable";
    case MIRROR_REASON_TABLET_TIMEOUT:       return "tablet timeout";
    case MIRROR_REASON_THERMAL:              return "thermal";
    default:                                 return "unknown-reason";
    }
}

// 15 Mbit/s was tuned for 1080p. The native tablet mode is 2456x1600 - nearly
// double the pixels - and keeping the old figure starved it, which shows up as
// mush plus dropped frames rather than as a lower number.
static UINT VideoBitrateFor(UINT w, UINT h) {
    const double pixels = double(w) * double(h);
    // 50 Mbit/s at 1080p, not the 15 we shipped first. This is not about image
    // quality - it is the single biggest latency lever measured on this machine.
    // Same synthetic high-motion content, same everything else:
    //     12 Mbit/s -> encode 197.97ms,  3.4 fps, coalesced 1691
    //     45 Mbit/s -> encode   3.60ms, 59.1 fps, coalesced   80
    // A fixed-function encoder is cheap when it has bits to spend and pathological
    // when CBR forces it to squeeze a high-entropy frame. Fast brush strokes are
    // exactly that frame, which is why drawing fast felt worse than drawing slow.
    // The USB link has ~240 Mbit/s available and we were using twelve of them.
    // Drawing wants headroom: measured, a starved rate controller turns a fast
    // brush stroke into a 197ms frame. Viewing does not need that, and a lower
    // ceiling is kinder to a busy network.
    const double perPixel = (Status().mode.load() == 1 ? 22'000'000.0 : 50'000'000.0)
                            / (1920.0 * 1080.0);
    double scaled = pixels * perPixel;
    // SUPERCLONE_BITRATE (Mbit/s) exists to answer one question: does the video
    // downlink starve the pen uplink? adb multiplexes both over one USB pipe.
    char buf[16] = {}; size_t n = 0;
    if (getenv_s(&n, buf, sizeof(buf), "SUPERCLONE_BITRATE") == 0 && n > 1) {
        const double mbit = atof(buf);
        if (mbit > 0.0) return UINT(mbit * 1'000'000.0);
    }
    const double floorBps = Status().mode.load() == 1 ? 12'000'000.0 : 30'000'000.0;
    return UINT(std::min(80'000'000.0, std::max(floorBps, scaled)));
}

static BOOL WINAPI ConsoleHandler(DWORD signal) {
    if (signal == CTRL_C_EVENT || signal == CTRL_CLOSE_EVENT) {
        g_Running = false;
        return TRUE;
    }
    return FALSE;
}

// Resolution for the control-agent dex (K1b live channel):
//   1) <exeDir>\ControlAgent\classes.dex            (deployment layout, preferred)
//   2) <repo>\...\ControlAgent\build\classes.dex    (repo build output; same
//      walker the K1a --test-control proof uses)
// Returns "" if neither is found.
static std::wstring ResolveControlDex() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    const size_t sl = dir.find_last_of(L"\\/");
    if (sl != std::wstring::npos) dir = dir.substr(0, sl);
    const std::wstring beside = dir + L"\\ControlAgent\\classes.dex";
    if (GetFileAttributesW(beside.c_str()) != INVALID_FILE_ATTRIBUTES) return beside;
    std::wstring up = dir;
    for (int i = 0; i < 6; ++i) {
        const std::wstring cand = up + L"\\ControlAgent\\build\\classes.dex";
        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) return cand;
        const size_t p = up.find_last_of(L"\\/");
        if (p == std::wstring::npos) break;
        up = up.substr(0, p);
    }
    return L"";
}

int main(int argc, char* argv[]) {
    StartLogTee();
    bool testPattern = false;
    bool testReverseSink = false;
    unsigned reverseTestSeconds = 600;
    bool listDisplays = false;
    // Default ON. Running the exe with no arguments used to capture the primary
    // 1920x1080 monitor, which is 16:9 against the tablet's 15.35:10 panel, so
    // Omar double-clicked it and got letterbox bars back with no idea why. The
    // whole point of this program is the tablet as a third display; capturing
    // the virtual one is the only sane default. --display N still overrides,
    // and if no virtual display exists this falls back to the primary anyway.
    bool displayAutoVirtual = true;    // --display auto-virtual
    uint16_t wifiPort = 8081;
    // Without this the client always wins on USB and the Wi-Fi path never gets
    // exercised - which is exactly how it stayed untested this long.
    bool noUsb = false;
    // The window is the default now. --console is for when the log matters more
    // than the UI, which is every debugging session in this project so far.
    bool consoleOnly = false;
    bool listEncoders = false;
    // Hidden K1a proof hook: spins up the persistent injection agent and runs a
    // scripted DRAG so the orchestrator can watch a real swipe on the tablet.
    bool testControl = false;
    std::string controlDexPath;   // --control-dex <abs path> (else resolved from exe)
    bool qualityFromFlag = false;
    bool displayFromFlag = false;
    UINT displayIndex = 0;
    Encoder::Pref encoderPref = Encoder::Pref::Auto;
    // Encode scale: 1.0 = pixel-exact, lower trades sharpness for a smoother
    // picture. The display stays at full resolution either way - only the
    // encoded stream shrinks, and the tablet scales it back up.
    double encodeScale = 1.0;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--test-pattern") == 0) testPattern = true;
        else if (std::strcmp(argv[i], "--test-reverse-sink") == 0) testReverseSink = true;
        else if (std::strcmp(argv[i], "--test-seconds") == 0 && i + 1 < argc) {
            reverseTestSeconds = std::max(1, std::atoi(argv[++i]));
        }
        else if (std::strcmp(argv[i], "--list-displays") == 0) listDisplays = true;
        else if (std::strcmp(argv[i], "--display") == 0 && i + 1 < argc) {
            const char* v = argv[++i];
            displayFromFlag = true;
            if (std::strcmp(v, "auto-virtual") == 0 || std::strcmp(v, "auto") == 0) {
                displayAutoVirtual = true;
            } else {
                displayIndex = UINT(std::atoi(v));
                displayAutoVirtual = false;   // explicit choice wins
            }
        }
        else if (std::strcmp(argv[i], "--wifi-port") == 0 && i + 1 < argc) wifiPort = uint16_t(std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--no-usb") == 0) noUsb = true;
        else if (std::strcmp(argv[i], "--console") == 0) consoleOnly = true;
        else if (std::strcmp(argv[i], "--list-encoders") == 0) listEncoders = true;
        else if (std::strcmp(argv[i], "--test-control") == 0) testControl = true;
        else if (std::strcmp(argv[i], "--control-dex") == 0 && i + 1 < argc) {
            controlDexPath = argv[++i];
        }
        else if (std::strcmp(argv[i], "--codec") == 0 && i + 1 < argc) {
            const char* v = argv[++i];
            if (std::strcmp(v, "hevc") == 0 || std::strcmp(v, "h265") == 0) {
                Encoder::s_Codec = Encoder::Codec::Hevc;
                superclone::g_ServerCodec = superclone::CODEC_HEVC;
            }
        }
        else if (std::strcmp(argv[i], "--quality") == 0 && i + 1 < argc) {
            qualityFromFlag = true;
            const char* v = argv[++i];
            if (std::strcmp(v, "sharp") == 0)       encodeScale = 1.0;
            else if (std::strcmp(v, "balanced") == 0) encodeScale = 0.75;
            else if (std::strcmp(v, "smooth") == 0)   encodeScale = 0.6;
            else encodeScale = std::min(1.0, std::max(0.4, atof(v)));
        }
        else if (std::strcmp(argv[i], "--encoder") == 0 && i + 1 < argc) {
            const char* v = argv[++i];
            if (std::strcmp(v, "qsv") == 0 || std::strcmp(v, "intel") == 0) encoderPref = Encoder::Pref::QuickSync;
            else if (std::strcmp(v, "nvenc") == 0 || std::strcmp(v, "nvidia") == 0) encoderPref = Encoder::Pref::Nvenc;
        }
        else if (std::strcmp(argv[i], "--help") == 0) {
            std::cout << "SuperCloneServer [--display N|auto-virtual] [--list-displays] [--test-pattern]\n"
                          "                 [--encoder auto|qsv|nvenc] [--wifi-port P]\n"
                       << "  --display N       which monitor to stream (0 = primary; use --list-displays)\n"
                       << "  --display auto-virtual\n"
                       << "                    pick the monitor on a virtual/indirect adapter\n"
                       << "                    (Amyuni usbmmIdd, spacedesk, SuperDisplay, ...) for Extend\n"
                       << "                    mode; falls back to the primary when none exists\n"
                       << "  --encoder qsv     force Intel Quick Sync (use if the Quadro misbehaves)\n"
                       << "  --encoder nvenc   force the NVIDIA encoder\n";
            return 0;
        }
    }
    // The end-to-end reverse gate owns a synthetic 1280x720 source and must not
    // depend on Desktop Duplication or an installed virtual display.
    if (testReverseSink) testPattern = true;

    std::cout << "SuperClone Server starting..." << (testPattern ? " [test-pattern mode]" : "") << std::endl;
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);
    // Physical-pixel coordinates everywhere (capture, metrics, pen injection),
    // regardless of per-monitor display scaling.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // 1ms timer resolution. Without it Windows' default ~15.6ms tick rounds
    // every sleep_until in the pacing path up to a whole tick, which capped a
    // 62fps source at ~30fps output (measured). Released at exit.
    timeBeginPeriod(1);

    if (listEncoders) {
        Encoder::ListHardwareEncoders();
        return 0;
    }

    // Last session's choices, unless this run was explicit about them. A flag
    // is someone saying what they want right now; the file is what they wanted
    // last time.
    settings::Load();
    if (!qualityFromFlag) {
        switch (Status().quality.load()) {
        case 1:  encodeScale = 0.75; break;
        case 2:  encodeScale = 0.60; break;
        default: encodeScale = 1.00; break;
        }
    } else {
        Status().quality.store(encodeScale >= 0.999 ? 0 : (encodeScale >= 0.70 ? 1 : 2));
    }
    if (!displayFromFlag) {
        // A remembered physical ordinal can outlive the monitor it referred
        // to. A stale Screen 1/2 choice degrades to the auto-resolved drawing
        // display instead of capturing an arbitrary renumbered output.
        const int saved = Status().displayTarget.load();
        if (saved > 0) {
            const int resolved = CaptureManager::FindPhysicalDisplayIndex(UINT(saved - 1));
            if (resolved >= 0) {
                displayIndex = UINT(resolved);
                displayAutoVirtual = false;
            } else {
                std::cout << "[settings] saved " << DisplayTargetLabel(saved)
                          << " no longer exists - using the drawing display" << std::endl;
                Status().displayTarget.store(0);
                settings::Save();
            }
        }
    } else {
        int target = 0;
        if (!displayAutoVirtual) {
            for (int candidate = 1; candidate <= 2; ++candidate) {
                const int physical = CaptureManager::FindPhysicalDisplayIndex(UINT(candidate - 1));
                if (physical >= 0 && UINT(physical) == displayIndex) {
                    target = candidate;
                    break;
                }
            }
        }
        Status().displayTarget.store(target);
    }
    Status().SetText(&Status().showingTarget,
                     DisplayTargetLabel(Status().displayTarget.load()));

    std::cout << "Available displays:" << std::endl;
    CaptureManager::ListOutputs();
    if (listDisplays) return 0;

    // The window comes up before the pipeline so the user sees something
    // immediately instead of a black console while the encoder negotiates.
    AppUi ui;
    if (!consoleOnly) {
        if (ui.Start()) {
            Status().SetText(&Status().note, "Starting up...");
            if (HWND console = GetConsoleWindow()) ShowWindow(console, SW_HIDE);
        } else {
            std::cout << "[ui] window could not be created - continuing headless"
                      << std::endl;
        }
    }

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "WSAStartup failed" << std::endl;
        return -1;
    }

    // Capture/encoder come FIRST so the handshake advertises the true stream
    // dimensions - the client letterboxes and maps touch from these.
    CaptureManager captureMgr;
    CompositionPin compositionPin;   // keeps DWM composing the captured output
    Encoder encoder;
    bool capturePipeline = false;
    if (!testPattern) {
        // --display auto-virtual resolves the index at start AND on every
        // recovery pass; with no virtual display present yet we give the
        // adapter a grace window to come up (e.g. VirtualDisplay.ps1 just ran).
        const auto autoVirtualDeadline = std::chrono::steady_clock::now() +
            (displayAutoVirtual ? std::chrono::seconds(30) : std::chrono::seconds(0));
        int lastReported = -2;   // avoid re-spamming the same status line
        while (g_Running) {
            if (displayAutoVirtual) {
                std::wstring adapterName;
                CaptureManager::RestoreVirtualNativeMode();
                const int virtualIndex = CaptureManager::FindVirtualDisplayIndex(&adapterName);
                if (virtualIndex >= 0) {
                    displayIndex = UINT(virtualIndex);
                    if (lastReported != virtualIndex) {
                        char a[128]{};
                        WideCharToMultiByte(CP_UTF8, 0, adapterName.c_str(), -1, a, sizeof(a) - 1, nullptr, nullptr);
                        std::cout << "[extend] virtual display found at --display " << virtualIndex
                                  << " (adapter: " << a << ")" << std::endl;
                        lastReported = virtualIndex;
                    }
                } else {
                    displayIndex = 0;
                    if (lastReported != -1) {
                        std::cout << "[extend] no virtual display present - waiting up to 30s"
                                     " (run tools\\VirtualDisplay.ps1 -Action Add),"
                                     " otherwise falling back to the primary" << std::endl;
                        lastReported = -1;
                    }
                    if (std::chrono::steady_clock::now() >= autoVirtualDeadline) break;
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    continue;
                }
            }
            if (captureMgr.Initialize(displayIndex)) break;
            if (std::chrono::steady_clock::now() >= autoVirtualDeadline) break;
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }

        // Must be up before the first AcquireNextFrame: without it a flip-mode
        // app on this output makes duplication go permanently blind.
        if (captureMgr.Width() > 0) {
            compositionPin.PinTo(captureMgr.OriginX(), captureMgr.OriginY(),
                                 captureMgr.Width(), captureMgr.Height());
            Status().width.store(captureMgr.Width());
            Status().height.store(captureMgr.Height());
            {
                char narrow[64]{};
                WideCharToMultiByte(CP_UTF8, 0, captureMgr.DeviceName().c_str(), -1,
                                    narrow, sizeof(narrow) - 1, nullptr, nullptr);
                Status().SetText(&Status().displayName, narrow);
            }
            Status().SetText(&Status().note, "Waiting for the tablet to connect");
        }

        // H.264 wants even dimensions; round to a multiple of 16 so the
        // encoder never pads internally.
        auto roundTo16 = [](double v) { return UINT((UINT(v) + 8) / 16 * 16); };
        const UINT encW = encodeScale >= 0.999 ? captureMgr.Width()
                                               : roundTo16(captureMgr.Width() * encodeScale);
        const UINT encH = encodeScale >= 0.999 ? captureMgr.Height()
                                               : roundTo16(captureMgr.Height() * encodeScale);
        if (encW != captureMgr.Width()) {
            std::cout << "[quality] encoding " << encW << "x" << encH
                      << " from a " << captureMgr.Width() << "x" << captureMgr.Height()
                      << " display (GPU scales during BGRA->NV12)" << std::endl;
        }
        // The window has no other way to tell the three forward profiles
        // apart. This line is the only place that knows the encoded geometry,
        // and it has been printing it to a console that the shortcut does not
        // redirect anywhere - so it has been saying this to nobody.
        Status().encodeWidth.store(encW);
        Status().encodeHeight.store(encH);
        if (captureMgr.GetDevice() &&
            encoder.Initialize(captureMgr.GetDevice(), captureMgr.Width(), captureMgr.Height(),
                               encW, encH,
                               60, VideoBitrateFor(encW, encH), encoderPref)) {
            capturePipeline = true;
        } else {
            captureMgr.Cleanup();
            std::cerr << "Capture/encoder init failed - falling back to --test-pattern mode" << std::endl;
            testPattern = true;
        }
    }
    // The sandbox identity cannot use Desktop Duplication (E_ACCESSDENIED).
    // The hidden gate still exercises the production encoder with a real D3D
    // texture instead of silently degrading its percentile evidence to a raw
    // transport-only pattern.
    ID3D11Device* testEncodeDevice = nullptr;
    ID3D11Texture2D* testEncodeTexture = nullptr;
    bool testEncoderPipeline = false;
    constexpr UINT testEncodeWidth = 1280;
    constexpr UINT testEncodeHeight = 720;
    if (testPattern && testReverseSink) {
        ID3D11DeviceContext* testContext = nullptr;
        D3D_FEATURE_LEVEL actualLevel{};
        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        HRESULT testHr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &testEncodeDevice, &actualLevel, &testContext);
        if (SUCCEEDED(testHr)) {
            std::vector<uint32_t> pixels(size_t(testEncodeWidth) * testEncodeHeight, 0xFF202830u);
            for (UINT y = 0; y < testEncodeHeight; ++y) {
                for (UINT x = 0; x < testEncodeWidth; ++x) {
                    if (((x / 64) + (y / 64)) & 1) pixels[size_t(y) * testEncodeWidth + x] = 0xFF405080u;
                }
            }
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = testEncodeWidth;
            desc.Height = testEncodeHeight;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            D3D11_SUBRESOURCE_DATA initial{};
            initial.pSysMem = pixels.data();
            initial.SysMemPitch = testEncodeWidth * sizeof(uint32_t);
            testHr = testEncodeDevice->CreateTexture2D(&desc, &initial, &testEncodeTexture);
            if (SUCCEEDED(testHr)) {
                testEncoderPipeline = encoder.Initialize(
                    testEncodeDevice, testEncodeWidth, testEncodeHeight,
                    testEncodeWidth, testEncodeHeight, 60,
                    VideoBitrateFor(testEncodeWidth, testEncodeHeight), encoderPref);
            }
        }
        if (testContext) testContext->Release();
        std::cout << "[reverse-gate] synthetic production encoder="
                  << (testEncoderPipeline ? "ready" : "unavailable") << std::endl;
    }

    ConnectionManager connectionMgr;
    // Which revisions have been answered, and which is outstanding - see
    // MirrorState.h. Declared before connectionMgr.Start() below because the
    // mirror-status callback given to it closes over this by reference; it
    // must already exist at the point that lambda is constructed, not merely
    // before the main loop that later reads it.
    MirrorTracker mirrorTracker;
    ProtocolGate reverseGate;
    ReverseVideoSink reverseSink;
    const std::wstring forbiddenReverseMonitor =
        (!testPattern && capturePipeline && Status().displayTarget.load() == 0)
            ? captureMgr.DeviceName() : L"";
    const bool reverseSinkReady = reverseSink.Start(forbiddenReverseMonitor);
    if (!reverseSinkReady) {
        std::cerr << "[reverse] receiver/renderer could not start" << std::endl;
    }
    reverseSink.SetIdrRequester([&connectionMgr] {
        connectionMgr.SendReverseControl(0x10, "");
    });

    // Offer the tablet's stream to Windows as a camera, so Zoom and OBS can
    // select it. Entirely optional: the device is a DirectShow filter that has
    // to be registered separately, and without it everything else still works.
    // The frames only cost anything once something actually opens the camera.
    VirtualCamera virtualCamera;
    reverseSink.SetVirtualCamera(&virtualCamera);

    // K1b live control channel. Lazily started the first time a reverse mirror
    // session becomes active (see main loop); stops with the mirror. A single
    // ControlChannel is shared with the renderer's mouse sink.
    superclone::ControlChannel liveControl;
    // Read by the pointer/key/text sinks, which run on the reverse video worker,
    // and written by the main loop as the mirror comes and goes.
    std::atomic<bool> liveControlStarted{ false };
    std::wstring liveControlDex;
    reverseSink.SetPointerSink([&liveControl, &liveControlStarted](
            uint8_t type, float nx, float ny, float pressure, bool stylus) {
        if (liveControlStarted.load() && liveControl.IsConnected())
            liveControl.SendPointer(type, nx, ny, pressure, stylus);
    });
    // K2 keyboard: key + text routes share the live control channel's lifecycle
    // with the pointer sink (only while the mirror session is connected).
    reverseSink.SetKeySink([&liveControl, &liveControlStarted](
            uint16_t keyCode, uint8_t action, uint8_t meta) {
        if (liveControlStarted.load() && liveControl.IsConnected())
            liveControl.SendKey(keyCode, action, meta);
    });
    reverseSink.SetTextSink([&liveControl, &liveControlStarted](
            const std::wstring& text) {
        if (liveControlStarted.load() && liveControl.IsConnected())
            liveControl.SendText(text);
    });
    ConnectionManager::Config config;
    config.wifiPort = wifiPort;
    if (capturePipeline) {
        config.width = uint16_t(captureMgr.Width());
        config.height = uint16_t(captureMgr.Height());
    } else if (testEncoderPipeline) {
        config.width = uint16_t(testEncodeWidth);
        config.height = uint16_t(testEncodeHeight);
    }

    // Injection geometry of the CAPTURED monitor. Atomics because Extend mode
    // refreshes them when a vanished display returns at a different position
    // or size. Note OriginX/Y can legitimately be NEGATIVE (a monitor placed
    // left of / above the primary) - the injector adds them to 0..W-1 pixel
    // coords and InjectSyntheticPointerInput accepts virtual-desktop coords.
    std::atomic<UINT> injectWidth{ capturePipeline ? captureMgr.Width()
                                                   : UINT(GetSystemMetrics(SM_CXSCREEN)) };
    std::atomic<UINT> injectHeight{ capturePipeline ? captureMgr.Height()
                                                    : UINT(GetSystemMetrics(SM_CYSCREEN)) };
    std::atomic<LONG> injectOriginX{ capturePipeline ? captureMgr.OriginX() : 0 };
    std::atomic<LONG> injectOriginY{ capturePipeline ? captureMgr.OriginY() : 0 };

    InputInjector injector;
    const bool penReady = injector.Initialize();

    std::atomic<uint64_t> inputCount{ 0 };
    if (!connectionMgr.Start(
            config,
            [&injector, &inputCount, &injectWidth, &injectHeight, &injectOriginX, &injectOriginY,
             &reverseGate, penReady, testReverseSink](const InputEvent& ev) {
                if (testReverseSink) reverseGate.RecordForwardInput();
                if (penReady && !testReverseSink) injector.Inject(ev, injectWidth.load(std::memory_order_relaxed),
                                              injectHeight.load(std::memory_order_relaxed),
                                              injectOriginX.load(std::memory_order_relaxed),
                                              injectOriginY.load(std::memory_order_relaxed));
                uint64_t n = ++inputCount;
                if (ev.action == 0 || n % 300 == 0) {
                    std::cout << "[input] action=" << int(ev.action)
                              << " x=" << ev.x << " y=" << ev.y
                              << " p=" << ev.pressure << " (#" << n << ")" << std::endl;
                }
            },
            [](uint8_t target) {
                Status().displayTarget.store(int(target));
                Status().applyRequested.store(true);
                std::cout << "[display] tablet requested " << DisplayTargetLabel(target) << std::endl;
            },
            [&reverseGate, &reverseSink](uint8_t flags, uint32_t seq,
                                         const uint8_t* data, size_t len) {
                reverseGate.RecordReverseFrame(len);
                reverseSink.Enqueue(flags, seq, data, len);
            },
            [&reverseSink](uint8_t reason, const std::string& detail) {
                reverseSink.OnControl(reason, detail);
            },
            [&reverseSink, &mirrorTracker](const MirrorStatus& st) {
                switch (JudgeStatus(mirrorTracker, st)) {
                case StatusVerdict::Drop:
                    return;
                case StatusVerdict::ResetTimer:
                    // Progress on the outstanding request. The tablet repeats
                    // this while it works, so the timeout means silence rather
                    // than slowness and a consent dialog can stay open.
                    mirrorTracker.progressSeen = true;
                    // Stage 6 is the tablet saying "alive but my window cannot
                    // come up - wake me". Plain progress disarms the wake (a
                    // wake would clear-task a dialog that may be showing);
                    // this stage is the one case where progress means the
                    // opposite, so it requests the wake instead. The window
                    // wait precedes any dialog, so the wake cannot kill one.
                    if (st.reason == 6 /*MIRROR_STAGE_AWAITING_USER_ACTION*/) {
                        mirrorTracker.wakeRequested = true;
                    }
                    Status().SetText(&Status().note, "Waiting for the tablet...");
                    return;
                case StatusVerdict::ApplyTerminal:
                    break;
                }
                if (!st.unsolicited) {
                    mirrorTracker.highestTerminalRevision = st.revision;
                }
                // An accepted terminal status describes the present whether or
                // not it was solicited, so whatever the tracker thought was
                // still outstanding is over either way. Clearing hasPending
                // only inside the !unsolicited branch above left it stale
                // after an unsolicited terminal (e.g. the tablet's camera
                // seized by another app mid-request): mirrorPending is cleared
                // unconditionally just below, but the tracker kept believing a
                // request was pending, and the 8s timeout cleanup reads
                // mirrorPending (already false) so it never fires to clear the
                // tracker either. A later stray IN_PROGRESS for that dead
                // revision would then get ResetTimer instead of Drop.
                mirrorTracker.hasPending = false;
                Status().mirrorPending.store(false);
                Status().appliedMode.store(st.mode);
                Status().appliedProfile.store(st.profile);
                Status().appliedWidth.store(st.width);
                Status().appliedHeight.store(st.height);
                Status().appliedFps.store(st.fps);
                Status().appliedRotation.store(st.quarterTurns * 90u);
                Status().appliedResult.store(st.result);
                Status().appliedReason.store(st.reason);
                Status().desiredMode.store(st.mode);
                Status().desiredProfile.store(st.profile);
                reverseSink.SetRotation(st.quarterTurns);
                // The only line that echoes what the tablet actually reported,
                // as opposed to what the PC asked for - every debugging session
                // on this project has been driven from this log.
                std::cout << "[mirror] status #" << st.revision
                          << " mode=" << MirrorModeText(st.mode)
                          << " profile=" << MirrorProfileText(st.profile)
                          << " result=" << MirrorResultText(st.result);
                if (st.reason != MIRROR_REASON_NONE) {
                    std::cout << " reason=" << MirrorReasonText(st.reason);
                }
                if (st.mode != MIRROR_MODE_FORWARD) {
                    std::cout << " " << st.width << "x" << st.height
                              << "@" << int(st.fps);
                }
                if (st.unsolicited) std::cout << " (unsolicited)";
                std::cout << std::endl;
            },
            [](const std::string& message) {
                std::cout << "[conn] " << message << std::endl;
            })) {
        WSACleanup();
        return -1;
    }

    // Manual transport selector: push the loaded/persisted choice into the
    // connection layer once, then follow the StatusBoard every loop pass - a
    // window click lands here within one pass, no encoder rebuild involved.
    int appliedTransportPolicy = Status().transportPolicy.load();
    // Seeded from the loaded setting so the first apply pass does not announce
    // a change that did not happen.
    int appliedQuality = Status().quality.load();
    // What the running forward pipeline was actually built with. applyRequested
    // fires for EVERY dashboard click - transport, mirror source, mirror
    // quality - and settingsChanged used to be set unconditionally, so a
    // mirror-only click tore down and rebuilt the whole forward capture and
    // encoder for nothing. With the encoder-session leak, that also meant
    // every such click cost 60-90MB. Rebuild only when a forward-relevant
    // setting really moved.
    int pipelineQuality = Status().quality.load();
    int pipelineMode = Status().mode.load();
    int pipelineTarget = Status().displayTarget.load();
    connectionMgr.SetTransportPolicy(appliedTransportPolicy);

    AdbTransportManager adbMgr;
    // Serial of the last Ready USB device. Written by adb's device-watch thread
    // and read by the main loop when it starts the control channel, so it needs
    // real ownership: a std::string torn mid-assignment hands the reader a
    // pointer into a buffer that is being freed.
    std::mutex deviceSerialMutex;
    std::string lastDeviceSerial;
    auto setDeviceSerial = [&](const std::string& s) {
        std::lock_guard<std::mutex> lock(deviceSerialMutex);
        lastDeviceSerial = s;
    };
    auto getDeviceSerial = [&]() {
        std::lock_guard<std::mutex> lock(deviceSerialMutex);
        return lastDeviceSerial;
    };
    if (noUsb) {
        std::cout << "[adb] --no-usb: not installing a reverse tunnel; "
                     "clients must reach the Wi-Fi listener" << std::endl;
    }
    else if (adbMgr.Initialize()) {
        std::wcout << L"[adb] using " << adbMgr.AdbPath() << std::endl;
        adbMgr.Start(8080 /*tablet-side port*/, connectionMgr.UsbPort(),
            [&setDeviceSerial](AdbTransportManager::DeviceEvent ev, const std::string& serial, const std::string& detail) {
                if (ev == AdbTransportManager::DeviceEvent::Ready && !serial.empty())
                    setDeviceSerial(serial);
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

    if (testReverseSink) {
        std::cout << "[reverse-gate] starting loopback gate for " << reverseTestSeconds
                  << "s on USB listener " << connectionMgr.UsbPort() << std::endl;
        if (!reverseSinkReady || !testEncoderPipeline || !reverseGate.Start(
                connectionMgr.UsbPort(), reverseTestSeconds,
                [&reverseSink] {
                    const ReverseSinkStats sink = reverseSink.Stats();
                    ReverseGateSinkStats gate;
                    gate.decoded = sink.decoded;
                    gate.presented = sink.presented;
                    gate.decoderErrors = sink.decoderErrors;
                    gate.presentationErrors = sink.presentationErrors;
                    return gate;
                })) {
            std::cerr << "[reverse-gate-final] FAIL could not start" << std::endl;
            g_Running = false;
        }
    }

    // ---------------------------------------------------------------------
    // K1a hidden proof hook: persistent injection agent + scripted DRAG.
    // Runs after adb is up. Pushes the agent dex, launches it on the device,
    // forwards a local port, then injects a continuous swipe so the
    // orchestrator can watch a real gesture on the tablet. Exits cleanly after.
    // ---------------------------------------------------------------------
    if (testControl) {
        std::wstring dexArg;
        if (!controlDexPath.empty()) {
            dexArg = std::wstring(controlDexPath.begin(), controlDexPath.end());
        } else {
            // Resolve ControlAgent/build/classes.dex by walking up from the exe
            // (build output dir depth varies: Debug/ x64/Debug/ ...).
            wchar_t exePath[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            std::wstring dir(exePath);
            const size_t sl0 = dir.find_last_of(L"\\/");
            if (sl0 != std::wstring::npos) dir = dir.substr(0, sl0);
            for (int up = 0; up < 6; ++up) {
                const std::wstring cand = dir + L"\\ControlAgent\\build\\classes.dex";
                if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    dexArg = cand;
                    break;
                }
                const size_t p = dir.find_last_of(L"\\/");
                if (p == std::wstring::npos) break;
                dir = dir.substr(0, p);
            }
            if (dexArg.empty()) {
                std::cerr << "[control] could not auto-locate classes.dex; "
                             "pass --control-dex <path>" << std::endl;
                WSACleanup();
                return -1;
            }
        }

        std::wstring adbPath = adbMgr.AdbPath();
        if (adbPath.empty() && !adbMgr.Initialize()) {
            std::cerr << "[control] adb unavailable - cannot run --test-control" << std::endl;
            WSACleanup();
            return -1;
        }

        std::cout << "[control] === K1a proof: persistent injection agent ===" << std::endl;
        superclone::ControlChannel chan;
        if (!chan.Start(adbPath, "", dexArg)) {
            std::cerr << "[control] FAILED to start ControlChannel" << std::endl;
            WSACleanup();
            return -1;
        }

        std::cout << "[control] performing scripted DRAG: DOWN(0.5,0.3) -> "
                     "20x MOVE -> UP(0.5,0.8)" << std::endl;
        const int N = 20;
        const int stepMs = 400 / N;

        std::cout << "[control] DOWN (0.50, 0.30) pressure=1.0 touch" << std::endl;
        chan.SendPointer(0, 0.50f, 0.30f, 1.0f, false);
        Sleep(20);

        for (int i = 1; i <= N; ++i) {
            const float t = float(i) / float(N);
            const float x = 0.50f;
            const float y = 0.30f + (0.80f - 0.30f) * t;
            chan.SendPointer(1, x, y, 1.0f, false);
            std::cout << "[control] MOVE " << i << "/" << N
                      << " (" << x << ", " << y << ")" << std::endl;
            Sleep(stepMs);
        }

        std::cout << "[control] UP (0.50, 0.80) pressure=0.0" << std::endl;
        chan.SendPointer(2, 0.50f, 0.80f, 0.0f, false);
        Sleep(200);

        std::cout << "[control] DRAG complete - stopping channel" << std::endl;
        chan.Stop();
        std::cout << "[control] === K1a proof done (exit) ===" << std::endl;
        adbMgr.Stop();
        timeEndPeriod(1);
        WSACleanup();
        return 0;
    }

    uint32_t syntheticSeq = 0;
    const auto frameInterval = std::chrono::microseconds(1000000 / config.fps);
    auto nextFrame = std::chrono::steady_clock::now();
    auto lastEncode = std::chrono::steady_clock::now() - frameInterval;
    auto nextEncodeDue = std::chrono::steady_clock::now();
    bool pendingDirty = false;  // a captured change still waiting for the fps gate
    bool sessionWasActive = false;
    uint64_t statFrames = 0, statBytes = 0;
    uint64_t lastRevPresented = 0, lastRevReceived = 0;
    uint64_t statEncodeCalls = 0, statEncodeUs = 0, statSendUs = 0;
    std::vector<uint64_t> statEncodeSamplesUs;
    uint64_t statCaptureAcquires = 0, statCaptureTimeouts = 0, statSourcePresents = 0;
    uint64_t statPacingWaits = 0, statPacingWaitUs = 0, statKeepalives = 0;
    uint64_t statAuAgeSumMs = 0, statAuAgeN = 0, statAuAgeMaxMs = 0;
    uint64_t statEncLagSumMs = 0, statEncLagN = 0, statEncLagMaxMs = 0;
    ULONGLONG frameAcquireTick = 0;
    auto statWindowStart = std::chrono::steady_clock::now();
    uint64_t testStatFrames = 0, testStatBytes = 0, testStatEncodeUs = 0, testStatSendUs = 0;
    uint64_t testStatAgeSumMs = 0, testStatAgeN = 0, testStatAgeMaxMs = 0;
    std::vector<uint64_t> testStatEncodeSamplesUs;
    auto testStatWindowStart = std::chrono::steady_clock::now();
    auto captureRetryAt = std::chrono::steady_clock::now();  // hot-plug re-acquire pacing
    bool reverseSessionWasConnected = false;
    // A mirror request the tablet has not answered by this point is treated as
    // lost. Without it a request that vanished left the window pending forever.
    auto mirrorRequestDeadline = std::chrono::steady_clock::now();
    // Conditional wake state: armed on screen/forward requests, disarmed by
    // any sign of life from the tablet, fired only after true silence.
    auto mirrorWakeArmedAt = std::chrono::steady_clock::now();
    bool mirrorWakeArmed = false;
    bool mirrorRequestAnswered = false;
    // Control-channel start is expensive and can fail repeatedly; these pace it.
    auto controlRetryAt = std::chrono::steady_clock::now();
    int controlFailures = 0;
    // Says the Wi-Fi limitation once per transport change, not once per frame.
    bool controlWifiNoted = false;

    auto revStatWindowStart = std::chrono::steady_clock::now();
    while (g_Running) {
        // Reverse-mirror stats run on their OWN 1s clock at the top of the loop,
        // not inside the forward stats window - that window lives in the forward
        // capture branch, which is skipped while forward video is paused for
        // Tablet->PC mirroring, so the reverse fps was being divided by a stale,
        // multi-second interval and read as ~2 fps while the stream was really 60.
        {
            const auto revNow = std::chrono::steady_clock::now();
            const double revSecs = std::chrono::duration<double>(revNow - revStatWindowStart).count();
            if (revSecs >= 1.0) {
                const ReverseSinkStats revStats = reverseSink.Stats();
                const double revFps = (revStats.presented - lastRevPresented) / revSecs;
                const double revMbits = ((revStats.receivedBytes - lastRevReceived) * 8.0 / revSecs) / 1e6;
                Status().revFps.store(revFps > 0 ? revFps : 0.0);
                Status().revMbits.store(revMbits > 0 ? revMbits : 0.0);
                lastRevPresented = revStats.presented;
                lastRevReceived = revStats.receivedBytes;
                revStatWindowStart = revNow;
            }
        }
        const bool reverseConnected = connectionMgr.HasReverseSession();
        if (reverseConnected != reverseSessionWasConnected) {
            reverseSink.SetSessionConnected(
                reverseConnected,
                reverseConnected ? "" : "Reverse session disconnected");
            reverseSessionWasConnected = reverseConnected;

            // Losing the session invalidates "capturing" no matter what the last
            // status byte said. The tablet cannot tell us it stopped over a link
            // that is gone, and forward encoding is gated on this value - so
            // believing a stale applied mode left the drawing display frozen
            // with no mirror to show for it.
            if (!reverseConnected &&
                Status().appliedMode.exchange(MIRROR_MODE_FORWARD) != MIRROR_MODE_FORWARD) {
                Status().desiredMode.store(MIRROR_MODE_FORWARD);
                Status().mirrorPending.store(false);
                mirrorTracker.hasPending = false;
                Status().SetText(&Status().note, "Mirror ended - tablet disconnected");
                std::cout << "[mirror] session lost while capturing - forward resumes"
                          << std::endl;
            }
        }

        // Progress pulses push the deadline out: the timeout is for a tablet
        // that went SILENT, and a consent dialog someone is reading is not
        // silence. Without this, every transition slower than the original 8s
        // - an activity relaunch, a consent answer, a slow camera - was
        // declared dead on the PC while succeeding on the device, which is
        // exactly the "sometimes it works, sometimes nothing happens" Omar
        // reported: it always worked, and the PC sometimes gave up first.
        if (Status().mirrorPending.load() && mirrorTracker.progressSeen.exchange(false)) {
            mirrorRequestDeadline = std::chrono::steady_clock::now()
                                  + std::chrono::seconds(8);
            // The tablet spoke - it is awake, and a wake now would only
            // clear-task the very dialog it is showing.
            mirrorRequestAnswered = true;
        }
        if (mirrorWakeArmed) {
            if (mirrorTracker.wakeRequested.exchange(false)) {
                // The tablet asked explicitly - skip the silence timer.
                mirrorRequestAnswered = false;
                mirrorWakeArmedAt = std::chrono::steady_clock::now();
            }
            if (mirrorRequestAnswered || !Status().mirrorPending.load()) {
                mirrorWakeArmed = false;
            } else if (std::chrono::steady_clock::now() >= mirrorWakeArmedAt) {
                mirrorWakeArmed = false;
                const std::wstring adbPath = adbMgr.AdbPath();
                if (!adbPath.empty()) {
                    std::thread([adbPath] {
                        // Launcher-intent form - what tapping the icon sends.
                        // The bare component form once spawned a second task
                        // and the consent result got routed to the wrong
                        // instance.
                        RunAdbCommand(adbPath,
                            L"shell am start -a android.intent.action.MAIN "
                            L"-c android.intent.category.LAUNCHER "
                            L"-n com.superclone.client/.MainActivity",
                            5000, /*captureOutput=*/false);
                    }).detach();
                    std::cout << "[mirror] tablet silent for 3s - waking the app"
                              << std::endl;
                }
            }
        }
        // A request the tablet never answered must not leave the window pending.
        if (Status().mirrorPending.load()
            && std::chrono::steady_clock::now() > mirrorRequestDeadline) {
            Status().mirrorPending.store(false);
            mirrorTracker.hasPending = false;
            Status().desiredMode.store(Status().appliedMode.load());
            Status().desiredProfile.store(Status().appliedProfile.load());
            Status().SetText(&Status().note, "The tablet did not answer - mirror unchanged");
            std::cerr << "[mirror] request timed out - rolled back to mode="
                      << Status().appliedMode.load() << std::endl;
        }

        // K1b: lazily bring up the live control channel with the mirror. The
        // reverse window's mouse is already wired to liveControl via the sink
        // above. Stop it the moment the mirror drops so the agent is not left
        // running on the device.
        // Starting the control channel pushes a dex over adb and launches a
        // process on the device - seconds of work, and it can fail for reasons
        // that will still be true a millisecond later. This used to retry on
        // every pass of the loop: one observed session made 576 attempts, each
        // spawning its own adb push, which saturated the USB link and left the
        // tablet unresponsive for two minutes until it was unplugged. The retry
        // now backs off, so a failing device is a slow warning rather than a
        // denial of service against the thing we are trying to talk to.
        // Control rides on adb, and adb rides on USB. When the link falls back
        // to Wi-Fi the mirror keeps working and control cannot, so attempting
        // it is not merely futile - it is what turned a pulled cable into 576
        // failed pushes. Ask the transport before spending anything.
        //
        // This is the architectural limit recorded in the decision document:
        // control over Wi-Fi would need an accessibility service, deliberately
        // deferred. What was missing was saying so instead of trying forever.
        const bool controlPossible = Status().GetText(&Status().transport) == "USB";
        if (reverseConnected && !controlPossible && !controlWifiNoted) {
            controlWifiNoted = true;
            std::cout << "[control] not available over Wi-Fi - connect USB for "
                         "mouse and keyboard" << std::endl;
        }
        if (controlPossible) controlWifiNoted = false;

        if (reverseConnected && controlPossible && !liveControlStarted
            && std::chrono::steady_clock::now() >= controlRetryAt) {
            std::wstring adbPath = adbMgr.AdbPath();
            if (!adbPath.empty()) {
                if (liveControlDex.empty()) liveControlDex = ResolveControlDex();
                if (liveControlDex.empty()) {
                    std::cerr << "[control] no ControlAgent dex found - mouse control disabled"
                              << std::endl;
                    // Nothing about a missing file improves by asking again.
                    controlRetryAt = std::chrono::steady_clock::now() + std::chrono::hours(24);
                } else {
                    const std::string serial = getDeviceSerial();
                    if (liveControl.Start(adbPath, serial, liveControlDex)) {
                        liveControlStarted = true;
                        controlFailures = 0;
                        controlRetryAt = std::chrono::steady_clock::now();
                        std::cout << "[control] live channel started (mirror on)" << std::endl;
                    } else {
                        // 2s, 4s, 8s, 16s, then every 30s. Long enough that adb
                        // is left alone to recover, short enough that plugging
                        // the tablet back in is noticed without a restart.
                        ++controlFailures;
                        const int backoffSeconds =
                            controlFailures >= 5 ? 30 : (1 << controlFailures);
                        controlRetryAt = std::chrono::steady_clock::now()
                                       + std::chrono::seconds(backoffSeconds);
                        std::cerr << "[control] live channel failed to start (attempt "
                                  << controlFailures << ") - retrying in "
                                  << backoffSeconds << "s" << std::endl;
                    }
                }
            }
        }
        if (!reverseConnected && liveControlStarted) {
            liveControl.Stop();
            liveControlStarted = false;
            controlFailures = 0;
            controlRetryAt = std::chrono::steady_clock::now();
            std::cout << "[control] live channel stopped (mirror off)" << std::endl;
        }
        if (testReverseSink && reverseGate.Finished()) {
            g_Running = false;
            continue;
        }
        // ---- Extend-mode hot-plug watchdog (runs even with no client) ----
        // If the captured monitor vanishes (virtual adapter torn down, tablet
        // unplug, topology change) we tear the pipeline down gracefully and
        // poll for it to come back instead of dying.
        // A settings change rebuilds the encoder, which is exactly what the
        // hot-plug path already does well. Rather than write a second teardown,
        // ask for the same one and let the re-acquire pass pick up the new values.
        bool settingsChanged = false;
        if (Status().applyRequested.exchange(false)) {
            // Manual transport selector follows the window within one loop pass.
            // Applied live (no encoder rebuild); the rest of this block persists it.
            const int wantPolicy = Status().transportPolicy.load();
            if (wantPolicy != appliedTransportPolicy) {
                appliedTransportPolicy = wantPolicy;
                connectionMgr.SetTransportPolicy(appliedTransportPolicy);
                std::cout << "[settings] transport policy = "
                          << (appliedTransportPolicy == 1 ? "USB only"
                              : appliedTransportPolicy == 2 ? "Wi-Fi only" : "auto")
                          << std::endl;
            }
            if (Status().modeRequest.load() >= 0) {
                const int wantMode = Status().modeRequest.exchange(-1);
                const unsigned rev = Status().desiredRevision.fetch_add(1) + 1;
                MirrorRequest req{};
                req.revision = rev;
                req.mode = uint8_t(wantMode);
                req.profile = uint8_t(Status().desiredProfile.load());
                if (connectionMgr.SendMirrorRequest(req)) {
                    Status().desiredMode.store(wantMode);
                    Status().mirrorPending.store(true);
                    // pendingRevision before hasPending, always: both are
                    // independently atomic, not a single atomic pair, so a
                    // reader on the socket-reader thread could otherwise
                    // observe hasPending already true against a
                    // not-yet-updated pendingRevision left over from the
                    // previous request. Writing the value first and
                    // publishing the flag second means any thread that
                    // sees hasPending==true is guaranteed (default
                    // sequentially-consistent ordering) to see this
                    // pendingRevision too.
                    mirrorTracker.pendingRevision = rev;
                    mirrorTracker.hasPending = true;
                    mirrorRequestDeadline = std::chrono::steady_clock::now()
                                          + std::chrono::seconds(8);
                    std::cout << "[mirror] #" << rev << " mode=" << wantMode
                              << " profile=" << int(req.profile) << std::endl;
                    // Screen capture needs consent and forward needs the
                    // activity showing - and when the tablet's app process is
                    // frozen in the background, only shell-uid am start can
                    // bring it up. But the wake is ARMED, not fired: an
                    // unconditional wake raced the consent dialog and lost -
                    // the singleTask launch landed ~1s after the dialog
                    // opened and cleared the task stack above the activity,
                    // killing the dialog (HwMagicStackManager: reason=
                    // clear-task-stack, RESULT_CANCELED in ~250ms). A tablet
                    // that is awake answers with progress within a second, so
                    // three seconds of total silence is the real signal that
                    // the app is frozen and the wake is actually needed.
                    if (wantMode == MIRROR_MODE_REVERSE_SCREEN
                        || wantMode == MIRROR_MODE_FORWARD) {
                        mirrorWakeArmedAt = std::chrono::steady_clock::now()
                                          + std::chrono::seconds(3);
                        mirrorWakeArmed = true;
                        mirrorRequestAnswered = false;
                    } else {
                        mirrorWakeArmed = false;
                    }
                } else {
                    Status().mirrorPending.store(false);
                    mirrorTracker.hasPending = false;
                    Status().SetText(&Status().note,
                                     "Could not reach the tablet - nothing changed");
                }
            }
            const int wantQuality = Status().quality.load();
            switch (wantQuality) {
            case 1:  encodeScale = 0.75; break;
            case 2:  encodeScale = 0.60; break;
            default: encodeScale = 1.00; break;
            }
            if (wantQuality != appliedQuality) {
                appliedQuality = wantQuality;
                // Acknowledge the click. The rebuild takes a moment and until
                // it lands the window looks identical, which reads as the
                // radio having done nothing at all. The next status the
                // pipeline writes replaces this, so it clears itself.
                Status().SetText(&Status().note,
                                 wantQuality == 1 ? "Applying Balanced - rebuilding the encoder"
                                 : wantQuality == 2 ? "Applying Smooth - rebuilding the encoder"
                                                    : "Applying Sharp - rebuilding the encoder");
            }
            int want = Status().displayTarget.load();
            if (want > 0) {
                const int resolved = CaptureManager::FindPhysicalDisplayIndex(UINT(want - 1));
                if (resolved >= 0) {
                    displayIndex = UINT(resolved);
                    displayAutoVirtual = false;
                } else {
                    std::cout << "[display] " << DisplayTargetLabel(want)
                              << " is unavailable - using the drawing display" << std::endl;
                    want = 0;
                    Status().displayTarget.store(0);
                    displayAutoVirtual = true;
                }
            } else {
                displayAutoVirtual = true;
            }
            const int wantForwardMode = Status().mode.load();
            settingsChanged = capturePipeline &&
                (wantQuality != pipelineQuality
                 || wantForwardMode != pipelineMode
                 || want != pipelineTarget);
            pipelineQuality = wantQuality;
            pipelineMode = wantForwardMode;
            pipelineTarget = want;
            settings::Save();
            std::cout << "[settings] applying: quality=" << Status().quality.load()
                      << " mode=" << Status().mode.load()
                      << " displayTarget=" << want << std::endl;
        }

        if (!testPattern && capturePipeline && (settingsChanged || captureMgr.OutputLost())) {
            char devName[64]{};
            WideCharToMultiByte(CP_UTF8, 0, captureMgr.DeviceName().c_str(), -1,
                                devName, sizeof(devName) - 1, nullptr, nullptr);
            std::cout << (settingsChanged ? "[settings] rebuilding pipeline for "
                                          : "[extend] captured display ")
                      << devName
                      << (settingsChanged ? "" : " disappeared - waiting for it to return")
                      << std::endl;
            encoder.Cleanup();
            captureMgr.Cleanup();
            capturePipeline = false;
            pendingDirty = false;
            // A user-driven rebuild is immediate; only a genuinely lost display
            // earns the 2s backoff.
            captureRetryAt = std::chrono::steady_clock::now() +
                (settingsChanged ? std::chrono::seconds(0) : std::chrono::seconds(2));
        }
        if (!testPattern && !capturePipeline) {
            auto nowHp = std::chrono::steady_clock::now();
            if (nowHp >= captureRetryAt) {
                captureRetryAt = nowHp + std::chrono::seconds(2);
                // Resolve the logical choice again on every recovery pass.
                // DXGI indices renumber with topology changes; Screen 1/2 are
                // physical ordinals in ListOutputs order, while target 0 finds
                // the virtual drawing output afresh.
                int chosen = Status().displayTarget.load();
                bool back = false;
                if (chosen > 0) {
                    const int physical = CaptureManager::FindPhysicalDisplayIndex(UINT(chosen - 1));
                    if (physical >= 0) {
                        displayIndex = UINT(physical);
                        displayAutoVirtual = false;
                        back = captureMgr.Initialize(displayIndex);
                    } else {
                        std::cout << "[display] " << DisplayTargetLabel(chosen)
                                  << " disappeared - using the drawing display" << std::endl;
                        chosen = 0;
                        Status().displayTarget.store(0);
                        displayAutoVirtual = true;
                        settings::Save();
                    }
                }
                if (!back && chosen == 0) {
                    displayAutoVirtual = true;
                    CaptureManager::RestoreVirtualNativeMode();
                    const int vi = CaptureManager::FindVirtualDisplayIndex(nullptr);
                    if (vi >= 0) {
                        displayIndex = UINT(vi);
                        back = captureMgr.Initialize(displayIndex);
                    }
                }
                if (back) {
                    char devName[64]{};
                    WideCharToMultiByte(CP_UTF8, 0, captureMgr.DeviceName().c_str(), -1,
                                        devName, sizeof(devName) - 1, nullptr, nullptr);
                    // Hot-plug re-init must honour the same quality choice and
                    // the same resolution-scaled bitrate as the initial setup.
                    const UINT rW = encodeScale >= 0.999 ? captureMgr.Width()
                                    : UINT((UINT(captureMgr.Width() * encodeScale) + 8) / 16 * 16);
                    const UINT rH = encodeScale >= 0.999 ? captureMgr.Height()
                                    : UINT((UINT(captureMgr.Height() * encodeScale) + 8) / 16 * 16);
                    if (encoder.Initialize(captureMgr.GetDevice(), captureMgr.Width(), captureMgr.Height(),
                                           rW, rH, 60, VideoBitrateFor(rW, rH), encoderPref)) {
                        capturePipeline = true;
                        injectWidth = captureMgr.Width();
                        injectHeight = captureMgr.Height();
                        injectOriginX = captureMgr.OriginX();
                        injectOriginY = captureMgr.OriginY();
                        compositionPin.PinTo(captureMgr.OriginX(), captureMgr.OriginY(),
                                             captureMgr.Width(), captureMgr.Height());
                        connectionMgr.UpdateStreamSize(uint16_t(captureMgr.Width()),
                                                       uint16_t(captureMgr.Height()));
                        connectionMgr.RequestKeyframe();
                        Status().width.store(captureMgr.Width());
                        Status().height.store(captureMgr.Height());
                        Status().SetText(&Status().displayName, devName);
                        Status().SetText(&Status().showingTarget,
                                         DisplayTargetLabel(Status().displayTarget.load()));
                        reverseSink.SetForbiddenMonitor(
                            Status().displayTarget.load() == 0 ? captureMgr.DeviceName() : L"");
                        std::cout << "[extend] display " << devName << " is back ("
                                  << captureMgr.Width() << "x" << captureMgr.Height()
                                  << " at " << captureMgr.OriginX() << "," << captureMgr.OriginY()
                                  << ") - streaming resumed" << std::endl;
                    } else {
                        captureMgr.Cleanup();   // encoder refused; retry next tick
                    }
                }
            }
        }

        Status().clientConnected.store(connectionMgr.HasActiveSession());
        if (Status().quitRequested.load()) g_Running = false;
        // Paused keeps the session and the tunnel alive and only stops sending,
        // so resuming is instant instead of a full reconnect.
        if (Status().pauseRequested.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            nextFrame = std::chrono::steady_clock::now();
            continue;
        }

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
            statEncodeSamplesUs.clear();
            statCaptureAcquires = statCaptureTimeouts = statSourcePresents = 0;
            statPacingWaits = statPacingWaitUs = statKeepalives = 0;
            statAuAgeSumMs = 0; statAuAgeN = 0; statAuAgeMaxMs = 0;
            statEncLagSumMs = 0; statEncLagN = 0; statEncLagMaxMs = 0;
        }

        if (testPattern) {
            if (testEncoderPipeline) {
                std::vector<uint8_t> encoded;
                bool isKeyframe = false;
                ULONGLONG auAgeAtReturnMs = 0;
                const auto encodeStarted = std::chrono::steady_clock::now();
                const bool accepted = encoder.EncodeFrame(
                    testEncodeTexture, connectionMgr.ConsumeKeyframeRequest(),
                    encoded, isKeyframe, &auAgeAtReturnMs);
                const auto encodeFinished = std::chrono::steady_clock::now();
                const ULONGLONG encodeReturnTick = GetTickCount64();
                const uint64_t encodeUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    encodeFinished - encodeStarted).count());
                testStatEncodeUs += encodeUs;
                testStatEncodeSamplesUs.push_back(encodeUs);
                if (testReverseSink) reverseGate.RecordForwardEncodeSample(encodeUs);
                if (accepted && !encoded.empty()) {
                    const auto sendStarted = std::chrono::steady_clock::now();
                    const bool sent = connectionMgr.SendVideoFrame(
                        encoded.data(), encoded.size(), isKeyframe ? FLAG_VIDEO_CONFIG : 0);
                    const auto sendFinished = std::chrono::steady_clock::now();
                    const ULONGLONG sendCompletionTick = GetTickCount64();
                    testStatSendUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                        sendFinished - sendStarted).count());
                    if (sent) {
                        const ULONGLONG readyTick = encodeReturnTick >= auAgeAtReturnMs
                            ? encodeReturnTick - auAgeAtReturnMs : encodeReturnTick;
                        const ULONGLONG age = sendCompletionTick - readyTick;
                        testStatAgeSumMs += age;
                        ++testStatAgeN;
                        testStatAgeMaxMs = std::max<uint64_t>(testStatAgeMaxMs, age);
                        ++testStatFrames;
                        testStatBytes += encoded.size();
                    }
                }
                const auto now = std::chrono::steady_clock::now();
                if (now - testStatWindowStart >= std::chrono::seconds(5)) {
                    const double secs = std::chrono::duration<double>(now - testStatWindowStart).count();
                    const double encN = testStatEncodeSamplesUs.empty() ? 1.0 : double(testStatEncodeSamplesUs.size());
                    const double sentN = testStatFrames ? double(testStatFrames) : 1.0;
                    std::cout << "[video] " << testStatFrames / secs << " fps, "
                              << testStatBytes * 8.0 / secs / 1e6 << " Mbit/s"
                              << " | capture synthetic=" << testStatEncodeSamplesUs.size() / secs << "/s"
                              << " | encode " << (testStatEncodeUs / encN) / 1000.0 << "ms"
                              << " p50=" << PercentileMs(testStatEncodeSamplesUs, 0.50) << "ms"
                              << " p90=" << PercentileMs(testStatEncodeSamplesUs, 0.90) << "ms"
                              << ", send " << (testStatSendUs / sentN) / 1000.0 << "ms"
                              << " | au-age "
                              << (testStatAgeN ? testStatAgeSumMs / double(testStatAgeN) : 0.0)
                              << "ms avg/" << testStatAgeMaxMs << "ms max (n=" << testStatAgeN << ")"
                              << std::endl;
                    testStatFrames = testStatBytes = testStatEncodeUs = testStatSendUs = 0;
                    testStatAgeSumMs = testStatAgeN = testStatAgeMaxMs = 0;
                    testStatEncodeSamplesUs.clear();
                    testStatWindowStart = now;
                }
            } else {
                // Last-resort transport-validation frames when no encoder can start.
                std::vector<uint8_t> payload(2048, 0);
                std::memcpy(payload.data(), "SCLNTEST", 8);
                uint32_t seq = syntheticSeq++;
                payload[8] = uint8_t(seq >> 24); payload[9] = uint8_t(seq >> 16);
                payload[10] = uint8_t(seq >> 8); payload[11] = uint8_t(seq);
                uint8_t flags = FLAG_VIDEO_SYNTHETIC;
                if (connectionMgr.ConsumeKeyframeRequest()) flags |= FLAG_VIDEO_CONFIG;
                connectionMgr.SendVideoFrame(payload.data(), payload.size(), flags);
            }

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
                frameAcquireTick = GetTickCount64();
            } else {
                ++statCaptureTimeouts;
                // A cursor moving over an otherwise static desktop produces no
                // duplication frame at all - repaint it ourselves so the mirror
                // does not look frozen.
                if (captureMgr.RefreshCursorOnly()) {
                    pendingDirty = true;
                    frameAcquireTick = GetTickCount64();
                }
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
                    // "Tablet -> PC" reverse mode: while the tablet mirrors its own
                    // screen or a camera back (appliedMode != Forward) we must NOT
                    // keep pushing the PC's forward video. Doing so feeds the PC
                    // image back into the mirror (a confusing near-loop) and
                    // saturates the adb tunnel the control agent launches over,
                    // dropping the forward session. Pause only the per-frame
                    // encode+send; the session, heartbeat and MSG_MIRROR_STATUS
                    // keep flowing, so resuming is instant.
                    if (Status().appliedMode.load() == MIRROR_MODE_FORWARD) {
                    bool force = connectionMgr.ConsumeKeyframeRequest();
                    std::vector<uint8_t> encoded;
                    bool isKeyframe = false;
                    ULONGLONG auAgeAtReturnMs = 0;
                    const ULONGLONG encodeStartTick = GetTickCount64();
                    const auto encodeStarted = std::chrono::steady_clock::now();
                    const bool accepted = encoder.EncodeFrame(
                        frame, force, encoded, isKeyframe, &auAgeAtReturnMs);
                    const auto encodeFinished = std::chrono::steady_clock::now();
                    const ULONGLONG encodeReturnTick = GetTickCount64();
                    ++statEncodeCalls;
                    const uint64_t encodeUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                        encodeFinished - encodeStarted).count());
                    statEncodeUs += encodeUs;
                    statEncodeSamplesUs.push_back(encodeUs);
                    if (accepted) {
                        pendingDirty = false;
                        lastEncode = encodeFinished; // only once the frame really entered the encoder
                        // Fixed cadence, not "one interval after we happened to
                        // finish": the old form added the encode time to every
                        // period, which capped a 60fps source at ~50fps once
                        // encoding cost 2ms. Skip forward if we fell behind so
                        // the schedule never accumulates debt.
                        nextEncodeDue += frameInterval;
                        if (nextEncodeDue < encodeFinished) nextEncodeDue = encodeFinished + frameInterval;
                        if (keepalive) ++statKeepalives;
                        if (frameAcquireTick && encodeStartTick >= frameAcquireTick) {
                            const ULONGLONG encLagMs = encodeStartTick - frameAcquireTick;
                            statEncLagSumMs += encLagMs;
                            ++statEncLagN;
                            statEncLagMaxMs = std::max<uint64_t>(statEncLagMaxMs, encLagMs);
                        }
                        if (!encoded.empty()) {
                            const auto sendStarted = std::chrono::steady_clock::now();
                            const bool sent = connectionMgr.SendVideoFrame(
                                encoded.data(), encoded.size(), isKeyframe ? FLAG_VIDEO_CONFIG : 0);
                            const auto sendFinished = std::chrono::steady_clock::now();
                            const ULONGLONG sendCompletionTick = GetTickCount64();
                            statSendUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                sendFinished - sendStarted).count());
                            if (sent) {
                                // EncodeFrame reports age at return. Reconstruct
                                // the MFT-ready tick and measure again only after
                                // the potentially blocking send has completed.
                                const ULONGLONG readyTick = encodeReturnTick >= auAgeAtReturnMs
                                    ? encodeReturnTick - auAgeAtReturnMs : encodeReturnTick;
                                const ULONGLONG auAgeAtSendMs = sendCompletionTick - readyTick;
                                statAuAgeSumMs += auAgeAtSendMs;
                                ++statAuAgeN; // zero-ms samples are legitimate and count
                                statAuAgeMaxMs = std::max<uint64_t>(statAuAgeMaxMs, auAgeAtSendMs);
                                statFrames++;
                                statBytes += encoded.size();
                            }
                        }
                    }
                }  // end forward-video gate (appliedMode == Forward)
                }
            }

            auto now = std::chrono::steady_clock::now();
            if (now - statWindowStart >= std::chrono::seconds(5)) {
                double secs = std::chrono::duration<double>(now - statWindowStart).count();
                const double encodedN = statEncodeCalls ? double(statEncodeCalls) : 1.0;
                const double sentN = statFrames ? double(statFrames) : 1.0;
                const uint64_t coalesced = statSourcePresents > statCaptureAcquires
                    ? statSourcePresents - statCaptureAcquires : 0;
                Status().fps.store(statFrames / secs);
                Status().mbits.store((statBytes * 8.0 / secs) / 1e6);
                Status().encodeMs.store((statEncodeUs / encodedN) / 1000.0);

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
                          << " p50=" << PercentileMs(statEncodeSamplesUs, 0.50) << "ms"
                          << " p90=" << PercentileMs(statEncodeSamplesUs, 0.90) << "ms"
                          << ", send " << (statSendUs / sentN) / 1000.0 << "ms"
                          << " | au-age "
                          << (statAuAgeN ? statAuAgeSumMs / double(statAuAgeN) : 0.0) << "ms avg/"
                          << statAuAgeMaxMs << "ms max (n=" << statAuAgeN << ")"
                          << " | enc-lag "
                          << (statEncLagN ? statEncLagSumMs / double(statEncLagN) : 0.0) << "ms avg/"
                          << statEncLagMaxMs << "ms max" << std::endl;
                statFrames = 0;
                statBytes = 0;
                statEncodeCalls = 0;
                statEncodeUs = 0;
                statEncodeSamplesUs.clear();
                statSendUs = 0;
                statCaptureAcquires = 0;
                statCaptureTimeouts = 0;
                statSourcePresents = 0;
                statPacingWaits = 0;
                statPacingWaitUs = 0;
                statKeepalives = 0;
                statAuAgeSumMs = 0; statAuAgeN = 0; statAuAgeMaxMs = 0;
                statEncLagSumMs = 0; statEncLagN = 0; statEncLagMaxMs = 0;
                statWindowStart = now;
            }
        }
    }

    std::cout << "SuperClone Server stopping..." << std::endl;
    reverseGate.Stop();
    if (liveControlStarted) { liveControl.Stop(); liveControlStarted = false; }
    adbMgr.Stop();          // removes only our own reverse mapping
    timeEndPeriod(1);
    connectionMgr.Stop();
    reverseSink.SetSessionConnected(false, "Tablet disconnected");
    reverseSink.Stop();
    injector.Shutdown();
    encoder.Cleanup();
    if (testEncodeTexture) testEncodeTexture->Release();
    if (testEncodeDevice) testEncodeDevice->Release();
    WSACleanup();
    return testReverseSink && !reverseGate.Passed() ? 2 : 0;
}

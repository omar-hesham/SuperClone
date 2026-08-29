#include "AppUi.h"
#include "StatusBoard.h"
#include "CaptureManager.h"
#include "Protocol.h"
#include "resource.h"

#include <shellapi.h>
#include <string>
#include <cstdio>

#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "User32.lib")
#pragma comment(lib, "Gdi32.lib")

using namespace superclone;

StatusBoard& Status() {
    static StatusBoard board;
    return board;
}

namespace {

const wchar_t kClass[] = L"SuperCloneAppWindow";
constexpr UINT kTrayMsg = WM_APP + 1;
// External launchers post this instead of force-killing the process.
constexpr UINT kQuitMsg = WM_APP + 2;
constexpr UINT kTrayId = 1;
constexpr UINT kTimerId = 1;

constexpr int kIdPause = 101;
constexpr int kIdHide = 102;
constexpr int kIdModeDraw = 110;
constexpr int kIdModeView = 111;
constexpr int kIdQSharp = 120;
constexpr int kIdQBalanced = 121;
constexpr int kIdQSmooth = 122;
constexpr int kIdDisplay = 130;
constexpr int kIdConnAuto = 140;
constexpr int kIdConnUsb = 141;
constexpr int kIdConnWifi = 142;
constexpr int kIdDirToTablet = 150;
constexpr int kIdDirToPc = 151;
// What the tablet sends back: its screen, or one of its cameras. The camera
// options turn the tablet into a webcam over the same pipeline.
constexpr int kIdPreview = 155;
constexpr int kIdSrcScreen = 160;
constexpr int kIdSrcFront = 161;
constexpr int kIdSrcBack = 162;
// Mirror quality. Named for the trade rather than the numbers: this tablet has
// only a software encoder, so 1080p60 does not exist here and 1280x800 is the
// one size it holds at 60.
constexpr int kIdMq60 = 170;
constexpr int kIdMqSharp = 171;
constexpr int kIdMqMax = 172;
constexpr int kMenuShow = 201;
constexpr int kMenuPause = 202;
constexpr int kMenuQuit = 203;

HFONT g_Font = nullptr;
HFONT g_FontBig = nullptr;
HWND  g_Pause = nullptr;
HWND  g_Display = nullptr;
NOTIFYICONDATAW g_Tray{};
// Last applied mode (MIRROR_MODE_*) we painted the direction/source radios
// from, so WM_TIMER only re-syncs when the tablet's actual mode changes (not
// every 500ms tick). -1 is not a valid mode, so the first tick always syncs.
int g_LastMirrorRadio = -1;
// Same idea for the quality radio: only repaint it when the applied profile
// actually changes, so a fallback corrects the button without fighting a click.
int g_LastQualityRadio = -1;
// Whether the previous timer tick saw a mirror request in flight - the
// falling edge is when the radios must resync unconditionally.
bool g_LastMirrorPending = false;
HWND g_Preview = nullptr;

std::wstring Widen(const std::string& s) {
    if (s.empty()) return L"";
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

void AddTray(HWND hwnd) {
    g_Tray = {};
    g_Tray.cbSize = sizeof(g_Tray);
    g_Tray.hWnd = hwnd;
    g_Tray.uID = kTrayId;
    g_Tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_Tray.uCallbackMessage = kTrayMsg;
    HICON appIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APPICON));
    g_Tray.hIcon = appIcon ? appIcon : LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g_Tray.szTip, L"SuperClone");
    Shell_NotifyIconW(NIM_ADD, &g_Tray);
}

void UpdateTrayTip(const std::wstring& tip) {
    g_Tray.uFlags = NIF_TIP;
    wcsncpy_s(g_Tray.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &g_Tray);
}

void ShowTrayMenu(HWND hwnd) {
    POINT pt;
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kMenuShow, L"Show window");
    AppendMenuW(menu, MF_STRING, kMenuPause,
                Status().pauseRequested.load() ? L"Resume streaming" : L"Pause streaming");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuQuit, L"Quit SuperClone");
    // Required, or the menu refuses to close when the user clicks elsewhere.
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

// One brush for the lifetime of the window. The previous code called
// CreateSolidBrush inside the paint handler and never deleted it, leaking a GDI
// object every 500ms for as long as the program ran.
HBRUSH BackgroundBrush() {
    static HBRUSH brush = CreateSolidBrush(RGB(24, 26, 30));
    return brush;
}

// The tablet names why a mode did not apply. The number belongs in the log;
// what reaches the window is a sentence.
static const wchar_t* ReasonText(int reason) {
    switch (reason) {
    case MIRROR_REASON_CAMERA_PERMISSION:   return L"Camera permission was refused";
    case MIRROR_REASON_CAMERA_UNAVAILABLE:  return L"The camera is in use by another app";
    case MIRROR_REASON_PROFILE_UNSUPPORTED: return L"The tablet cannot encode that quality";
    case MIRROR_REASON_ENCODER_FAILED:      return L"The tablet's encoder would not start";
    case MIRROR_REASON_CONSENT_DENIED:      return L"Screen sharing was not allowed";
    case MIRROR_REASON_ACTIVITY_UNAVAILABLE:return L"The tablet app could not come forward";
    case MIRROR_REASON_TABLET_TIMEOUT:      return L"The tablet took too long";
    case MIRROR_REASON_THERMAL:             return L"The tablet is too hot for that mode";
    default:                                return nullptr;
    }
}

void DrawStatus(HWND hwnd, HDC dc) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    FillRect(dc, &rc, BackgroundBrush());
    SetBkMode(dc, TRANSPARENT);

    StatusBoard& s = Status();
    const bool connected = s.clientConnected.load();
    const bool paused = s.pauseRequested.load();
    const int appliedMode = s.appliedMode.load();
    const bool mirroring = appliedMode != MIRROR_MODE_FORWARD;
    const bool mirrorPending = s.mirrorPending.load();

    // Headline: the one thing worth reading from across the room. A request in
    // flight says so - it used to read as though the mirror had already changed,
    // which is how the window ended up claiming a mirror that never started.
    SelectObject(dc, g_FontBig);
    if (mirrorPending) {
        SetTextColor(dc, RGB(230, 180, 60));
    } else if (mirroring) {
        SetTextColor(dc, RGB(90, 210, 120));
    } else {
        SetTextColor(dc, connected ? (paused ? RGB(230, 180, 60) : RGB(90, 210, 120))
                                   : RGB(190, 90, 90));
    }
    // While pending, "starting" vs "stopping" reads off what was ASKED for
    // (desiredMode), not what is applied yet - that is the whole point of
    // "pending".
    const wchar_t* headline =
        mirrorPending ? (s.desiredMode.load() != MIRROR_MODE_FORWARD
                              ? L"Starting the mirror..."
                              : L"Stopping the mirror...")
                      : (mirroring ? L"Mirroring tablet"
                                   : (!connected ? L"Waiting for the tablet"
                                                 : (paused ? L"Paused" : L"Connected")));
    TextOutW(dc, 24, 20, headline, int(wcslen(headline)));

    SelectObject(dc, g_Font);
    SetTextColor(dc, RGB(215, 220, 228));

    int y = 68;
    auto line = [&](const std::wstring& label, const std::wstring& value) {
        SetTextColor(dc, RGB(140, 148, 160));
        TextOutW(dc, 24, y, label.c_str(), int(label.size()));
        SetTextColor(dc, RGB(225, 230, 238));
        TextOutW(dc, 150, y, value.c_str(), int(value.size()));
        y += 26;
    };

    wchar_t buf[160];

    const std::string transport = s.GetText(&s.transport);
    if (mirroring) {
        line(L"Connection", transport.empty() ? L"USB" : Widen(transport));
    } else {
        line(L"Connection", transport.empty() ? L"-" : Widen(transport));
    }

    const std::string disp = s.GetText(&s.displayName);
    swprintf_s(buf, L"%s  %u x %u", disp.empty() ? L"-" : Widen(disp).c_str(),
               s.width.load(), s.height.load());
    line(L"Display", buf);

    if (mirroring) {
        // Source and control availability share one line. They were two, which
        // pushed the Live row down onto the TRANSPORT heading and hid the very
        // numbers this row exists to show - the status block has to fit above
        // the controls, and control availability is a short enough fact to ride
        // along with what it qualifies.
        //
        // Availability, not a setting: a camera image is not the tablet's
        // screen, so a pointer aimed at it has nothing to mean.
        // Two things can withhold control, and they are not the same thing to a
        // user: a camera image has nothing to point at, while Wi-Fi cannot
        // carry control at all because adb needs USB. Saying which one applies
        // is the difference between a limitation and a fault.
        const bool onUsb = transport == "USB";
        const bool controllable = onUsb && appliedMode == MIRROR_MODE_REVERSE_SCREEN;
        std::wstring showing =
            appliedMode == MIRROR_MODE_REVERSE_FRONT_CAMERA ? L"Tablet front camera"
          : appliedMode == MIRROR_MODE_REVERSE_BACK_CAMERA  ? L"Tablet back camera"
                                                            : L"Tablet screen";
        showing += controllable ? L" -> PC  (mouse + keyboard)"
                 : !onUsb       ? L" -> PC  (control needs USB)"
                                : L" -> PC  (no control with a camera)";
        line(L"Showing", showing);
    } else {
        const std::string showing = s.GetText(&s.showingTarget);
        line(L"Showing", showing.empty() ? L"-" : Widen(showing));
    }

    const std::string enc = s.GetText(&s.encoderName);
    line(L"Encoder", enc.empty() ? L"-" : Widen(enc));

    if (mirroring) {
        // The encoded geometry the tablet reported, next to the rate actually
        // arriving. A profile that fell back shows here as the size it really
        // used, which is the whole point of the tablet echoing it.
        const unsigned aw = s.appliedWidth.load(), ah = s.appliedHeight.load();
        if (aw && ah) {
            swprintf_s(buf, L"%.0f fps   %.1f Mbit/s   %u x %u @%u",
                       s.revFps.load(), s.revMbits.load(), aw, ah, s.appliedFps.load());
        } else {
            swprintf_s(buf, L"%.0f fps   %.1f Mbit/s   (reverse)",
                       s.revFps.load(), s.revMbits.load());
        }
    } else if (connected && !paused) {
        // The encoded size belongs here for the same reason it does in the
        // reverse branch: it is the one number that moves when the quality
        // radio moves. Sharp/Balanced/Smooth rebuild the pipeline at 1.00,
        // 0.75 and 0.60 scale, and without the resulting geometry on screen
        // the only evidence of a change is a bitrate - which drifts on its own
        // whenever the picture gets busier, so it proves nothing. Omar
        // reported the three profiles as indistinguishable while they were in
        // fact 40.3, 17.2 and 12.7 Mbit/s apart.
        const unsigned ew = s.encodeWidth.load(), eh = s.encodeHeight.load();
        if (ew && eh) {
            swprintf_s(buf, L"%.0f fps   %.1f Mbit/s   %u x %u   encode %.1f ms",
                       s.fps.load(), s.mbits.load(), ew, eh, s.encodeMs.load());
        } else {
            swprintf_s(buf, L"%.0f fps   %.1f Mbit/s   encode %.1f ms",
                       s.fps.load(), s.mbits.load(), s.encodeMs.load());
        }
    } else {
        swprintf_s(buf, L"-");
    }
    line(L"Live", buf);

    SetTextColor(dc, RGB(120, 128, 140));
    TextOutW(dc, 24, 202, L"TRANSPORT", 9);
    TextOutW(dc, 24, 256, L"DIRECTION", 9);
    TextOutW(dc, 24, 310, L"WHAT THE TABLET SENDS", 21);
    TextOutW(dc, 24, 364, L"MIRROR QUALITY", 14);
    TextOutW(dc, 24, 418, L"MODE", 4);
    TextOutW(dc, 24, 472, L"FORWARD QUALITY", 15);
    TextOutW(dc, 24, 526, L"WHAT THE TABLET SHOWS", 21);

    const wchar_t* reason = ReasonText(s.appliedReason.load());
    if (reason) {
        SetTextColor(dc, RGB(230, 180, 60));
        TextOutW(dc, 24, 644, reason, int(wcslen(reason)));
    } else {
        const std::string note = s.GetText(&s.note);
        if (!note.empty()) {
            SetTextColor(dc, RGB(150, 158, 172));
            const std::wstring w = Widen(note);
            TextOutW(dc, 24, 644, w.c_str(), int(w.size()));
        }
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_Font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                             0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        g_FontBig = CreateFontW(-26, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                                0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                      int x, int y, int w, int h, int id) {
            HWND c = CreateWindowW(cls, text, WS_CHILD | WS_VISIBLE | style,
                                   x, y, w, h, hwnd, HMENU(intptr_t(id)), nullptr, nullptr);
            SendMessageW(c, WM_SETFONT, WPARAM(g_Font), TRUE);
            return c;
        };

        // Manual transport selector. Auto keeps the historical rule (USB
        // outranks Wi-Fi); the two forced modes refuse and evict the other
        // side via ConnectionManager::SetTransportPolicy. Labeled "Transport"
        // (not "Connection") to avoid clashing with the live status line.
        HWND connAuto = mk(L"BUTTON", L"Auto", BS_AUTORADIOBUTTON | WS_GROUP,
                            24, 226, 80, 24, kIdConnAuto);
        mk(L"BUTTON", L"USB", BS_AUTORADIOBUTTON, 108, 226, 70, 24, kIdConnUsb);
        mk(L"BUTTON", L"Wi-Fi", BS_AUTORADIOBUTTON, 182, 226, 90, 24, kIdConnWifi);

        // Direction: which way the mirror flows. PC -> Tablet is the default
        // forward stream (nothing extra to do); Tablet -> PC asks the tablet
        // to start reverse capture, gated by its consent dialog.
        HWND dirToTablet = mk(L"BUTTON", L"PC \u2192 Tablet", BS_AUTORADIOBUTTON | WS_GROUP,
                              24, 280, 150, 24, kIdDirToTablet);
        mk(L"BUTTON", L"Tablet \u2192 PC", BS_AUTORADIOBUTTON, 184, 280, 150, 24, kIdDirToPc);

        // What the tablet sends back. Screen is the mirror; the two cameras
        // make it a webcam. Same transport, same encoder - only the source
        // feeding the encoder surface changes.
        HWND srcScreen = mk(L"BUTTON", L"Screen", BS_AUTORADIOBUTTON | WS_GROUP,
                             24, 334, 90, 24, kIdSrcScreen);
        mk(L"BUTTON", L"Front camera", BS_AUTORADIOBUTTON, 118, 334, 130, 24, kIdSrcFront);
        mk(L"BUTTON", L"Back camera", BS_AUTORADIOBUTTON, 252, 334, 130, 24, kIdSrcBack);

        // Mirror quality. 1080p at 60 is not offered because this tablet's
        // software encoder rejects it outright; "Max fps" asks for whatever it
        // can actually reach at 1080p and the Live line reports the result.
        HWND mq60 = mk(L"BUTTON", L"1280x800 60fps", BS_AUTORADIOBUTTON | WS_GROUP,
                        24, 388, 150, 24, kIdMq60);
        mk(L"BUTTON", L"1080p 30fps", BS_AUTORADIOBUTTON, 178, 388, 130, 24, kIdMqSharp);
        mk(L"BUTTON", L"1080p max fps", BS_AUTORADIOBUTTON, 312, 388, 140, 24, kIdMqMax);

        // Mode: how the FORWARD stream feels while drawing.
        HWND draw = mk(L"BUTTON", L"Drawing", BS_AUTORADIOBUTTON | WS_GROUP,
                        24, 442, 100, 24, kIdModeDraw);
        mk(L"BUTTON", L"Viewing", BS_AUTORADIOBUTTON, 132, 442, 100, 24, kIdModeView);

        HWND sharp = mk(L"BUTTON", L"Sharp", BS_AUTORADIOBUTTON | WS_GROUP,
                         24, 496, 84, 24, kIdQSharp);
        mk(L"BUTTON", L"Balanced", BS_AUTORADIOBUTTON, 112, 496, 100, 24, kIdQBalanced);
        mk(L"BUTTON", L"Smooth", BS_AUTORADIOBUTTON, 216, 496, 90, 24, kIdQSmooth);

        g_Display = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                        24, 550, 400, 200, kIdDisplay);
        SendMessageW(g_Display, CB_ADDSTRING, 0, LPARAM(L"Drawing display"));
        SendMessageW(g_Display, CB_ADDSTRING, 0, LPARAM(L"Screen 1"));
        SendMessageW(g_Display, CB_ADDSTRING, 0, LPARAM(L"Screen 2"));

        // Show what was actually loaded, not the compiled-in default. A window
        // that always opens on "Drawing / Sharp" while the pipeline runs
        // something else is worse than no window at all.
        const int savedMode = Status().mode.load();
        const int savedQuality = Status().quality.load();
        const int savedTarget = Status().displayTarget.load();
        const int savedTransport = Status().transportPolicy.load();
        // The persisted mode drives both rows: direction is just "is it the
        // forward mode or not", and source is whichever reverse mode it is.
        const int savedMirrorMode = Status().desiredMode.load();
        const bool savedMirroring = savedMirrorMode != MIRROR_MODE_FORWARD;
        CheckRadioButton(hwnd, kIdConnAuto, kIdConnWifi,
                          savedTransport == 1 ? kIdConnUsb
                          : (savedTransport == 2 ? kIdConnWifi : kIdConnAuto));
        CheckRadioButton(hwnd, kIdDirToTablet, kIdDirToPc,
                          savedMirroring ? kIdDirToPc : kIdDirToTablet);
        g_LastMirrorRadio = savedMirrorMode;
        CheckRadioButton(hwnd, kIdModeDraw, kIdModeView,
                          savedMode == 1 ? kIdModeView : kIdModeDraw);
        CheckRadioButton(hwnd, kIdQSharp, kIdQSmooth,
                          savedQuality == 1 ? kIdQBalanced
                          : (savedQuality == 2 ? kIdQSmooth : kIdQSharp));
        // Forward sends nothing back, so the row shows nothing. It used to
        // default to Screen on the reasoning that "the row still needs
        // something checked" - it does not, and a checked Screen while the
        // direction reads PC -> Tablet is the window claiming a mirror that
        // is not running. The timer clears this row on every later move to
        // Forward; opening straight into Forward has to clear it too, or the
        // very first thing the window says is untrue.
        if (savedMirroring) {
            CheckRadioButton(hwnd, kIdSrcScreen, kIdSrcBack,
                              savedMirrorMode == MIRROR_MODE_REVERSE_FRONT_CAMERA ? kIdSrcFront
                              : (savedMirrorMode == MIRROR_MODE_REVERSE_BACK_CAMERA ? kIdSrcBack
                                                                                    : kIdSrcScreen));
        }
        const int savedProfile = Status().desiredProfile.load();
        CheckRadioButton(hwnd, kIdMq60, kIdMqMax,
                          savedProfile == MIRROR_PROFILE_SHARP ? kIdMqSharp
                          : (savedProfile == MIRROR_PROFILE_MAX ? kIdMqMax : kIdMq60));
        SendMessageW(g_Display, CB_SETCURSEL, WPARAM(savedTarget), 0);
        (void)draw; (void)sharp; (void)connAuto; (void)dirToTablet;
        (void)srcScreen; (void)mq60;

        g_Pause = mk(L"BUTTON", L"Pause streaming", BS_PUSHBUTTON,
                      24, 600, 160, 32, kIdPause);
        mk(L"BUTTON", L"Hide to tray", BS_PUSHBUTTON, 196, 600, 130, 32, kIdHide);
        // The mirror preview costs real render work per frame, and with a
        // virtual-camera consumer open the two roughly halved the rate
        // between them. This makes the preview a choice instead of a tax.
        g_Preview = mk(L"BUTTON", L"Hide preview", BS_PUSHBUTTON,
                        338, 600, 130, 32, kIdPreview);
        AddTray(hwnd);
        SetTimer(hwnd, kTimerId, 500, nullptr);
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id == kIdPreview) {
            const bool now = !Status().mirrorPreviewVisible.load();
            Status().mirrorPreviewVisible.store(now);
            SetWindowTextW(g_Preview, now ? L"Hide preview" : L"Show preview");
        } else if (id == kIdPause || id == kMenuPause) {
            const bool now = !Status().pauseRequested.load();
            Status().pauseRequested.store(now);
            SetWindowTextW(g_Pause, now ? L"Resume streaming" : L"Pause streaming");
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (id == kIdModeDraw || id == kIdModeView) {
            Status().mode.store(id == kIdModeView ? 1 : 0);
            Status().applyRequested.store(true);
        } else if (id == kIdQSharp || id == kIdQBalanced || id == kIdQSmooth) {
            Status().quality.store(id == kIdQSharp ? 0 : (id == kIdQBalanced ? 1 : 2));
            Status().applyRequested.store(true);
        } else if (id == kIdDisplay && HIWORD(wp) == CBN_SELCHANGE) {
            const LRESULT sel = SendMessageW(g_Display, CB_GETCURSEL, 0, 0);
            Status().displayTarget.store(sel >= 0 && sel <= 2 ? int(sel) : 0);
            Status().applyRequested.store(true);
        } else if (id == kIdConnAuto || id == kIdConnUsb || id == kIdConnWifi) {
            // Applied live by Main.cpp's policy watcher (no encoder rebuild),
            // and persisted like every other choice via applyRequested.
            Status().transportPolicy.store(id == kIdConnAuto ? 0
                                           : (id == kIdConnUsb ? 1 : 2));
            Status().applyRequested.store(true);
        } else if (id == kIdDirToTablet) {
            Status().modeRequest.store(MIRROR_MODE_FORWARD);
            Status().applyRequested.store(true);
        } else if (id == kIdDirToPc) {
            // The direction row picks "reverse"; which reverse is whatever the
            // source row already says, so the two rows never disagree.
            const int src = Status().desiredMode.load();
            Status().modeRequest.store(
                src == MIRROR_MODE_FORWARD ? MIRROR_MODE_REVERSE_SCREEN : src);
            Status().applyRequested.store(true);
        } else if (id == kIdSrcScreen || id == kIdSrcFront || id == kIdSrcBack) {
            // Choosing a source implies the reverse direction: there is no
            // sense in which the tablet sends its camera to itself, so the
            // direction row follows rather than having to be set as well.
            Status().modeRequest.store(
                id == kIdSrcScreen ? MIRROR_MODE_REVERSE_SCREEN
                : id == kIdSrcFront ? MIRROR_MODE_REVERSE_FRONT_CAMERA
                                    : MIRROR_MODE_REVERSE_BACK_CAMERA);
            Status().applyRequested.store(true);
        } else if (id == kIdMq60 || id == kIdMqSharp || id == kIdMqMax) {
            Status().desiredProfile.store(
                id == kIdMq60 ? MIRROR_PROFILE_SMOOTH
                : id == kIdMqSharp ? MIRROR_PROFILE_SHARP : MIRROR_PROFILE_MAX);
            // A profile change is a real transition only while a Reverse*
            // mode is actually running an encoder to rebuild - spec Sec1:
            // while the mode is Forward, Profile "is a stored preference
            // rather than a description of anything." Sending a request
            // unconditionally used to reach the tablet's
            // planTransition(Forward, p1, Forward, p2), which still returns
            // {ENCODER},{ENCODER} - it keys on the (mode, profile) pair on
            // purpose, which is what keeps a same-mode profile change
            // working on every *reverse* mode (do not lose that: it is the
            // original "quality honoured on start, ignored on change" bug)
            // - and the tablet ran a real transition for it: movePlacement
            // to the foreground, stopCapture, stopSelf, all for a setting
            // nothing was doing anything with. Gating the request on the
            // current mode keeps the pair-keyed transition for every
            // reverse mode while exempting Forward, where the new profile
            // is only ever stored below, to be picked up the next time a
            // reverse mode actually starts.
            if (Status().desiredMode.load() != MIRROR_MODE_FORWARD) {
                Status().modeRequest.store(Status().desiredMode.load());
            }
            Status().applyRequested.store(true);
        } else if (id == kIdHide) {
            ShowWindow(hwnd, SW_HIDE);
        } else if (id == kMenuShow) {
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        } else if (id == kMenuQuit) {
            Status().quitRequested.store(true);
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    }
    case kTrayMsg:
        if (LOWORD(lp) == WM_RBUTTONUP) ShowTrayMenu(hwnd);
        else if (LOWORD(lp) == WM_LBUTTONDBLCLK) {
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        }
        return 0;
    case kQuitMsg:
        // The polite shutdown door. Stop-Process -Force never runs
        // DestroySyntheticPointerDevice, and a leaked synthetic pen wedges
        // injection system-wide until a reboot - launchers must come through
        // here, exactly like the tray Quit does.
        Status().quitRequested.store(true);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
    case WM_TIMER: {
        // Just the status block. Invalidating the whole client area repainted
        // the region under every control as well, and the controls then redrew
        // themselves on top - two paints per tick where one was needed.
        RECT live{ 0, 0, 470, 198 };
        InvalidateRect(hwnd, &live, FALSE);
        StatusBoard& s = Status();
        // The mirror window shows itself the moment the first frame decodes,
        // and if the user has ever maximised it, it covers this window whole.
        // Omar lost every control that way and read it as the controls being
        // gone. Raise once, without taking focus: a control panel that cannot
        // be reached is worse than one that is briefly in the way, and doing
        // it once rather than every tick leaves the user free to put this
        // window behind the video deliberately.
        if (s.raiseDashboardOnce.exchange(false) && IsWindowVisible(hwnd)) {
            SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        const int target = s.displayTarget.load();
        if (SendMessageW(g_Display, CB_GETCURSEL, 0, 0) != target) {
            SendMessageW(g_Display, CB_SETCURSEL, WPARAM(target), 0);
        }
        // Keep the direction/source radios in sync with the live mode reported
        // by the tablet, but only when it actually CHANGES. CheckRadioButton
        // does not emit WM_COMMAND, so re-applying the same state every tick is
        // safe, yet doing so while the user's click is still in flight (applied
        // state lags the request) would yank the radio back off their choice.
        // While a request is pending the user's click stands - that is what the
        // pending headline is telling them. Once it resolves, whether by the
        // tablet answering, timing out, or failing to send, the radios follow
        // the applied mode, so a request that did not happen (or that rolled
        // back to a different mode than asked) rolls the radios back with it
        // instead of leaving the window asserting something untrue.
        // Falling edge of a pending request: force the radios to resync even
        // when the applied mode did not change. A click on Back camera that
        // times out leaves applied == the mode already shown, so the
        // change-guard below sees nothing to do - and the dead click stands
        // checked indefinitely, which is how "Back camera" stayed lit for two
        // hours over a screen mirror. Resetting the memo makes the next block
        // re-assert whatever is actually applied.
        const bool pendingNow = s.mirrorPending.load();
        if (g_LastMirrorPending && !pendingNow) {
            g_LastMirrorRadio = -1;
            g_LastQualityRadio = -1;
        }
        g_LastMirrorPending = pendingNow;
        if (!pendingNow) {
            const int applied = s.appliedMode.load();
            if (applied != g_LastMirrorRadio) {
                const bool mirror = applied != MIRROR_MODE_FORWARD;
                CheckRadioButton(hwnd, kIdDirToTablet, kIdDirToPc,
                                  mirror ? kIdDirToPc : kIdDirToTablet);
                if (!mirror) {
                    // Forward: nothing is being sent, so the source row must
                    // say nothing. Leaving the last camera checked had the
                    // window claiming a back camera was streaming while the
                    // direction row said PC -> Tablet - two rows contradicting
                    // each other, which is exactly what spec Sec7 forbids.
                    // There is no "none" in a radio group, so clear all three.
                    CheckDlgButton(hwnd, kIdSrcScreen, BST_UNCHECKED);
                    CheckDlgButton(hwnd, kIdSrcFront, BST_UNCHECKED);
                    CheckDlgButton(hwnd, kIdSrcBack, BST_UNCHECKED);
                }
                if (mirror) {
                    CheckRadioButton(hwnd, kIdSrcScreen, kIdSrcBack,
                                      applied == MIRROR_MODE_REVERSE_FRONT_CAMERA ? kIdSrcFront
                                      : (applied == MIRROR_MODE_REVERSE_BACK_CAMERA ? kIdSrcBack
                                                                                    : kIdSrcScreen));
                }
                g_LastMirrorRadio = applied;
            }
            // Same correction for quality. The encoder falls back when a profile
            // does not fit, and the radio would otherwise keep asserting the one
            // that was asked for - the exact disagreement the tablet reports its
            // applied profile to prevent.
            if (applied != MIRROR_MODE_FORWARD) {
                const int appliedProfile = s.appliedProfile.load();
                if (appliedProfile != g_LastQualityRadio) {
                    CheckRadioButton(hwnd, kIdMq60, kIdMqMax,
                                      appliedProfile == MIRROR_PROFILE_SHARP ? kIdMqSharp
                                      : (appliedProfile == MIRROR_PROFILE_MAX ? kIdMqMax : kIdMq60));
                    s.desiredProfile.store(appliedProfile);
                    g_LastQualityRadio = appliedProfile;
                }
            }
        }
        wchar_t tip[128];
        if (!s.clientConnected.load()) wcscpy_s(tip, L"SuperClone - waiting for the tablet");
        else if (s.pauseRequested.load()) wcscpy_s(tip, L"SuperClone - paused");
        else swprintf_s(tip, L"SuperClone - %.0f fps", s.fps.load());
        UpdateTrayTip(tip);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        // Double buffered. Drawing straight to the window DC meant the client
        // area was visibly cleared and then redrawn twice a second, which is
        // the shimmer Omar was seeing.
        RECT rc;
        GetClientRect(hwnd, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        DrawStatus(hwnd, mem);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        // Radio buttons draw their own label background. Left alone they come
        // out light grey on a dark window.
        SetBkColor(HDC(wp), RGB(24, 26, 30));
        SetTextColor(HDC(wp), RGB(225, 230, 238));
        return LRESULT(BackgroundBrush());
    }
    case WM_ERASEBKGND:
        return 1;   // painted in WM_PAINT; erasing here just flickers
    case WM_CLOSE:
        // Closing the window hides it. Quitting is an explicit choice from the
        // tray menu, so a stray click never kills a running session.
        if (!Status().quitRequested.load()) {
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kTimerId);
        Shell_NotifyIconW(NIM_DELETE, &g_Tray);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

AppUi::~AppUi() { Stop(); }

bool AppUi::Start() {
    m_Thread = std::thread([this]() { ThreadMain(); });
    for (int i = 0; i < 200 && !m_Hwnd.load() && !m_Stop.load(); ++i) Sleep(5);
    return m_Hwnd.load() != nullptr;
}

void AppUi::ThreadMain() {
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(IDI_APPICON));
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0, kClass, L"SuperClone",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 500, 724,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { m_Stop.store(true); return; }

    ShowWindow(hwnd, SW_SHOW);
    m_Hwnd.store(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    m_Hwnd.store(nullptr);
}

void AppUi::Stop() {
    if (HWND hwnd = m_Hwnd.load()) {
        Status().quitRequested.store(true);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    if (m_Thread.joinable()) m_Thread.join();
}

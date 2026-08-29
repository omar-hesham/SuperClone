#include "ReverseRenderer.h"
#include "StatusBoard.h"

#include <algorithm>
#include <iostream>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace superclone {
namespace {

template <typename T> void ReleaseCom(T*& value) {
    if (value) { value->Release(); value = nullptr; }
}

// Current shift/ctrl/alt modifier state, packed into the agent's compact meta
// flags (bit0 shift, bit1 ctrl, bit2 alt).
uint8_t CurrentModState() {
    uint8_t meta = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000)   meta |= 0x01;
    if (GetKeyState(VK_CONTROL) & 0x8000) meta |= 0x02;
    if (GetKeyState(VK_MENU) & 0x8000)    meta |= 0x04;
    return meta;
}

// Map a Windows virtual-key code to its Android keyCode. Letters A-Z map to
// KEYCODE_A..Z (29..54) and digits 0-9 to KEYCODE_0..9 (7..16); the editing and
// navigation keys are mapped too. Returns -1 for keys we do not forward as
// keycodes (they travel as TYPE_TEXT via WM_CHAR, or are simply ignored).
int MapVkToAndroid(WPARAM vk) {
    if (vk >= 'A' && vk <= 'Z') return 29 + (int(vk) - 'A');
    if (vk >= '0' && vk <= '9') return 7 + (int(vk) - '0');
    switch (vk) {
    case VK_SPACE:   return 62;   // KEYCODE_SPACE
    case VK_RETURN:  return 66;   // KEYCODE_ENTER
    case VK_BACK:    return 67;   // KEYCODE_DEL (Backspace)
    case VK_TAB:     return 61;   // KEYCODE_TAB
    case VK_ESCAPE:  return 111;  // KEYCODE_ESCAPE
    case VK_LEFT:    return 21;   // KEYCODE_DPAD_LEFT
    case VK_UP:      return 19;   // KEYCODE_DPAD_UP
    case VK_RIGHT:   return 22;   // KEYCODE_DPAD_RIGHT
    case VK_DOWN:    return 20;   // KEYCODE_DPAD_DOWN
    case VK_DELETE:  return 112;  // KEYCODE_FORWARD_DEL
    case VK_HOME:    return 122;  // KEYCODE_MOVE_HOME
    case VK_END:     return 123;  // KEYCODE_MOVE_END
    default:         return -1;
    }
}

// Keys that are ALWAYS sent as keycodes and never via the WM_CHAR text path:
// the non-printable editing/navigation keys.
bool IsAlwaysKeycode(WPARAM vk) {
    switch (vk) {
    case VK_RETURN: case VK_BACK: case VK_TAB: case VK_ESCAPE:
    case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN:
    case VK_DELETE: case VK_HOME: case VK_END:
        return true;
    default:
        return false;
    }
}

} // namespace

ReverseRenderer::~ReverseRenderer() {
    Shutdown();
}

LRESULT CALLBACK ReverseRenderer::WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    ReverseRenderer* self = reinterpret_cast<ReverseRenderer*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        auto create = reinterpret_cast<CREATESTRUCT*>(lParam);
        self = reinterpret_cast<ReverseRenderer*>(create->lpCreateParams);
        SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) self->m_Window = hwnd;
    }
    return self ? self->HandleMessage(message, wParam, lParam)
                : DefWindowProc(hwnd, message, wParam, lParam);
}

LRESULT ReverseRenderer::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) Resize(LOWORD(lParam), HIWORD(lParam));
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(m_Window);
        EmitPointer(0, int((short)LOWORD(lParam)), int((short)HIWORD(lParam)));
        return 0;
    case WM_MOUSEMOVE:
        EmitPointer((wParam & MK_LBUTTON) ? 1 : 3,
                    int((short)LOWORD(lParam)), int((short)HIWORD(lParam)));
        return 0;
    case WM_LBUTTONUP:
        EmitPointer(2, int((short)LOWORD(lParam)), int((short)HIWORD(lParam)));
        ReleaseCapture();
        return 0;
    case WM_KEYDOWN: {
        // Routing choice (documented in the task report):
        //  - Non-printable keys (Enter, Backspace, Tab, Esc, arrows, Del, Home,
        //    End) are ALWAYS sent as keyCodes via m_OnKey (TYPE_KEY).
        //  - Letters/digits are sent as keyCodes ONLY when Ctrl or Alt is held,
        //    so combos like Ctrl+C / Ctrl+V work. Plain letters/digits fall through
        //    to WM_CHAR and are typed as text (TYPE_TEXT), avoiding double input.
        //  - Space with no modifier is typed as text (covers the common case);
        //    with a Ctrl/Alt modifier it becomes a keyCode (TYPE_KEY) too.
        const uint8_t meta = CurrentModState();
        const int kc = MapVkToAndroid(wParam);
        const bool combo = (meta & 0x02) != 0 || (meta & 0x04) != 0;
        if (kc >= 0 && (IsAlwaysKeycode(wParam) || combo)) {
            if (m_OnKey) m_OnKey(static_cast<uint16_t>(kc), 0, meta);
        }
        return 0;
    }
    case WM_KEYUP: {
        const uint8_t meta = CurrentModState();
        const int kc = MapVkToAndroid(wParam);
        const bool combo = (meta & 0x02) != 0 || (meta & 0x04) != 0;
        if (kc >= 0 && (IsAlwaysKeycode(wParam) || combo)) {
            if (m_OnKey) m_OnKey(static_cast<uint16_t>(kc), 1, meta);
        }
        return 0;
    }
    case WM_CHAR: {
        // Printable text path. Skip control characters (< 0x20 and 0x7F): they are
        // produced by the keyCode-path keys above (Enter->\r, Backspace->\b, Tab->
        // \t) and by Ctrl+letter combos (already sent as keyCodes), so dropping
        // them avoids double input. Everything else - letters, digits, space,
        // punctuation and Unicode - is typed as a TYPE_TEXT run.
        const wchar_t ch = static_cast<wchar_t>(wParam);
        if (ch < 0x20 || ch == 0x7F) return 0;
        if (m_OnText) m_OnText(std::wstring(1, ch));
        return 0;
    }
    case WM_MOVE:
    case WM_CHECK_MONITOR:
        MoveOffForbiddenMonitor();
        return 0;
    case WM_CLOSE:
        ShowWindow(m_Window, SW_HIDE);
        m_Visible = false;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(m_Window, &paint);
        if (m_Disconnected) {
            RECT client{};
            GetClientRect(m_Window, &client);
            HBRUSH background = CreateSolidBrush(RGB(18, 20, 24));
            FillRect(dc, &client, background);
            DeleteObject(background);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(224, 228, 235));
            std::wstring messageText = L"Tablet disconnected";
            if (!m_DisconnectReason.empty()) {
                const int size = MultiByteToWideChar(CP_UTF8, 0, m_DisconnectReason.c_str(), -1, nullptr, 0);
                if (size > 1) {
                    std::wstring detail(size, L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, m_DisconnectReason.c_str(), -1, detail.data(), size);
                    detail.resize(size - 1);
                    messageText += L"\n" + detail;
                }
            }
            DrawTextW(dc, messageText.c_str(), -1, &client,
                      DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
        }
        EndPaint(m_Window, &paint);
        return 0;
    }
    case WM_DESTROY:
        m_Window = nullptr;
        return 0;
    default:
        return DefWindowProc(m_Window, message, wParam, lParam);
    }
}

bool ReverseRenderer::Initialize(HINSTANCE instance, const std::wstring& forbiddenMonitor) {
    m_Instance = instance;
    m_ForbiddenMonitor = forbiddenMonitor;
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.style = CS_HREDRAW | CS_VREDRAW;
    cls.lpfnWndProc = WndProc;
    cls.hInstance = instance;
    cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
    cls.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    cls.lpszClassName = L"SuperCloneReverseTabletWindow";
    if (!RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    RECT initial{ 0, 0, 960, 600 };
    AdjustWindowRect(&initial, WS_OVERLAPPEDWINDOW, FALSE);
    m_Window = CreateWindowExW(
        0,
        cls.lpszClassName,
        L"SuperClone - Tablet",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        initial.right - initial.left,
        initial.bottom - initial.top,
        nullptr,
        nullptr,
        instance,
        this);
    if (!m_Window) return false;
    MoveOffForbiddenMonitor();
    if (!CreateDeviceAndSwapChain()) {
        Shutdown();
        return false;
    }
    std::cout << "[reverse-render] window/device ready (dedicated D3D11 device)" << std::endl;
    return true;
}

bool ReverseRenderer::CreateDeviceAndSwapChain() {
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL actual{};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                   &m_Device, &actual, &m_Context);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                               levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                               &m_Device, &actual, &m_Context);
    }
    if (FAILED(hr)) return false;

    ID3D11Multithread* multithread = nullptr;
    if (SUCCEEDED(m_Context->QueryInterface(__uuidof(ID3D11Multithread),
                                            reinterpret_cast<void**>(&multithread)))) {
        multithread->SetMultithreadProtected(TRUE);
        multithread->Release();
    }
    if (FAILED(m_Device->QueryInterface(__uuidof(ID3D11VideoDevice),
                                        reinterpret_cast<void**>(&m_VideoDevice))) ||
        FAILED(m_Context->QueryInterface(__uuidof(ID3D11VideoContext),
                                         reinterpret_cast<void**>(&m_VideoContext)))) {
        return false;
    }

    IDXGIDevice* dxgiDevice = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory* factory = nullptr;
    if (SUCCEEDED(m_Device->QueryInterface(__uuidof(IDXGIDevice),
                                           reinterpret_cast<void**>(&dxgiDevice)))) {
        dxgiDevice->GetAdapter(&adapter);
        if (adapter) adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory));
    }
    ReleaseCom(adapter);
    ReleaseCom(dxgiDevice);
    if (!factory) return false;

    RECT client{};
    GetClientRect(m_Window, &client);
    m_ClientWidth = std::max<LONG>(1, client.right - client.left);
    m_ClientHeight = std::max<LONG>(1, client.bottom - client.top);
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 2;
    desc.BufferDesc.Width = m_ClientWidth;
    desc.BufferDesc.Height = m_ClientHeight;
    desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = m_Window;
    desc.SampleDesc.Count = 1;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    desc.Windowed = TRUE;
    hr = factory->CreateSwapChain(m_Device, &desc, &m_SwapChain);
    factory->Release();
    return SUCCEEDED(hr) && RecreateBackBuffer();
}

bool ReverseRenderer::RecreateBackBuffer() {
    ReleaseCom(m_RenderTarget);
    ReleaseCom(m_BackBuffer);
    if (!m_SwapChain || FAILED(m_SwapChain->GetBuffer(
            0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&m_BackBuffer)))) return false;
    return SUCCEEDED(m_Device->CreateRenderTargetView(m_BackBuffer, nullptr, &m_RenderTarget));
}

void ReverseRenderer::Resize(UINT width, UINT height) {
    if (!m_SwapChain || width == 0 || height == 0 ||
        (width == m_ClientWidth && height == m_ClientHeight)) return;
    ReleaseCom(m_VideoProcessor);
    ReleaseCom(m_VideoEnum);
    ReleaseCom(m_RenderTarget);
    ReleaseCom(m_BackBuffer);
    if (SUCCEEDED(m_SwapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) {
        m_ClientWidth = width;
        m_ClientHeight = height;
        RecreateBackBuffer();
    }
}

bool ReverseRenderer::EnsureVideoProcessor(UINT sourceWidth, UINT sourceHeight) {
    if (m_VideoProcessor && m_SourceWidth == sourceWidth && m_SourceHeight == sourceHeight) return true;
    ReleaseCom(m_VideoProcessor);
    ReleaseCom(m_VideoEnum);
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = sourceWidth;
    desc.InputHeight = sourceHeight;
    desc.OutputWidth = m_ClientWidth;
    desc.OutputHeight = m_ClientHeight;
    // Input and output rate must match: we present each decoded frame once and
    // never convert cadence, so any difference would invite the driver to
    // interpolate or drop. The figure itself is only a hint - it was 30 here
    // while the decoder declared 60, which is the kind of disagreement that
    // makes a pipeline stutter for reasons nothing in it admits to.
    desc.InputFrameRate.Numerator = 60;
    desc.InputFrameRate.Denominator = 1;
    desc.OutputFrameRate.Numerator = 60;
    desc.OutputFrameRate.Denominator = 1;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(m_VideoDevice->CreateVideoProcessorEnumerator(&desc, &m_VideoEnum)) ||
        FAILED(m_VideoDevice->CreateVideoProcessor(m_VideoEnum, 0, &m_VideoProcessor))) return false;
    m_SourceWidth = sourceWidth;
    m_SourceHeight = sourceHeight;
    return true;
}


// A rotated stream swaps what "wide" means, so the letterbox has to be worked
// out against the turned picture rather than the one that arrived.
static D3D11_VIDEO_PROCESSOR_ROTATION RotationFor(unsigned quarterTurns) {
    switch (quarterTurns & 3) {
    case 1:  return D3D11_VIDEO_PROCESSOR_ROTATION_90;
    case 2:  return D3D11_VIDEO_PROCESSOR_ROTATION_180;
    case 3:  return D3D11_VIDEO_PROCESSOR_ROTATION_270;
    default: return D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
    }
}

bool ReverseRenderer::EnsureCameraTargets(UINT sourceWidth, UINT sourceHeight) {
    if (m_CamProcessor && m_CamWidth == sourceWidth && m_CamHeight == sourceHeight) return true;
    ReleaseCom(m_CamProcessor);
    ReleaseCom(m_CamEnum);
    ReleaseCom(m_CamTarget);
    ReleaseCom(m_CamStaging);
    m_CamWidth = m_CamHeight = 0;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = sourceWidth;
    desc.InputHeight = sourceHeight;
    desc.OutputWidth = sourceWidth;
    desc.OutputHeight = sourceHeight;
    desc.InputFrameRate.Numerator = 60;
    desc.InputFrameRate.Denominator = 1;
    desc.OutputFrameRate.Numerator = 60;
    desc.OutputFrameRate.Denominator = 1;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(m_VideoDevice->CreateVideoProcessorEnumerator(&desc, &m_CamEnum)) ||
        FAILED(m_VideoDevice->CreateVideoProcessor(m_CamEnum, 0, &m_CamProcessor))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC tex{};
    tex.Width = sourceWidth;
    tex.Height = sourceHeight;
    tex.MipLevels = 1;
    tex.ArraySize = 1;
    tex.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    tex.SampleDesc.Count = 1;
    tex.Usage = D3D11_USAGE_DEFAULT;
    tex.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(m_Device->CreateTexture2D(&tex, nullptr, &m_CamTarget))) return false;

    tex.Usage = D3D11_USAGE_STAGING;
    tex.BindFlags = 0;
    tex.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(m_Device->CreateTexture2D(&tex, nullptr, &m_CamStaging))) return false;

    m_CamWidth = sourceWidth;
    m_CamHeight = sourceHeight;
    return true;
}

void ReverseRenderer::PublishToCamera(ID3D11Texture2D* texture, UINT subresource,
                                       UINT sourceWidth, UINT sourceHeight) {
    if (!m_VirtualCamera) return;
    // Sizing the device to the stream means a profile change resizes the camera
    // too; softcam handles that by recreating, and consumers reopen. The frame
    // rate is the tablet's real applied rate, not a hardcoded 30: DirectShow
    // consumers pace their reads by the declared rate, so declaring 30 against
    // a 60fps stream had Zoom sampling half the frames that arrived.
    const unsigned appliedFps = Status().appliedFps.load();
    if (!m_VirtualCamera->Start(sourceWidth, sourceHeight,
                                 appliedFps >= 20 ? double(appliedFps) : 30.0)) return;
    // Nothing has the camera open, so skip the conversion entirely - this is
    // what keeps the feature free when it is not being used.
    if (!m_VirtualCamera->HasConsumer()) return;
    if (!EnsureCameraTargets(sourceWidth, sourceHeight)) return;

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc{};
    inputDesc.FourCC = 0;
    inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputDesc.Texture2D.MipSlice = 0;
    inputDesc.Texture2D.ArraySlice = subresource;
    ID3D11VideoProcessorInputView* inputView = nullptr;
    if (FAILED(m_VideoDevice->CreateVideoProcessorInputView(
            texture, m_CamEnum, &inputDesc, &inputView))) {
        return;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
    outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outputDesc.Texture2D.MipSlice = 0;
    ID3D11VideoProcessorOutputView* outputView = nullptr;
    if (FAILED(m_VideoDevice->CreateVideoProcessorOutputView(
            m_CamTarget, m_CamEnum, &outputDesc, &outputView))) {
        inputView->Release();
        return;
    }
    const unsigned turns = m_QuarterTurns.load();
    m_VideoContext->VideoProcessorSetStreamRotation(
        m_CamProcessor, 0, turns != 0, RotationFor(turns));
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView;
    const HRESULT hr = m_VideoContext->VideoProcessorBlt(m_CamProcessor, outputView, 0, 1, &stream);
    outputView->Release();
    inputView->Release();
    if (FAILED(hr)) return;

    m_Context->CopyResource(m_CamStaging, m_CamTarget);
    m_VirtualCamera->Publish(m_Context, m_CamStaging);
}

bool ReverseRenderer::PresentNv12(
        ID3D11Texture2D* texture, UINT subresource, UINT sourceWidth, UINT sourceHeight) {
    if (!texture || !m_Window || !m_BackBuffer || sourceWidth == 0 || sourceHeight == 0 ||
        !EnsureVideoProcessor(sourceWidth, sourceHeight)) return false;

    // Preview off: the frame is still fully consumed - decoded upstream and
    // published to the virtual camera here - but the window's entire render
    // path is skipped. With both running, this loop did two video-processor
    // blits, a present and a DRM scan per frame on top of the camera publish,
    // and on this machine the two consumers split the rate roughly in half:
    // Omar measured Zoom slow WITH the preview and excellent without it. One
    // path or the other must not tax the one being watched.
    if (!Status().mirrorPreviewVisible.load()) {
        if (m_Visible) {
            ShowWindow(m_Window, SW_HIDE);
            m_Visible = false;
        }
        PublishToCamera(texture, subresource, sourceWidth, sourceHeight);
        return true;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc{};
    inputDesc.FourCC = 0;
    inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputDesc.Texture2D.MipSlice = 0;
    inputDesc.Texture2D.ArraySlice = subresource;
    ID3D11VideoProcessorInputView* inputView = nullptr;
    HRESULT hr = m_VideoDevice->CreateVideoProcessorInputView(
        texture, m_VideoEnum, &inputDesc, &inputView);
    if (FAILED(hr)) return false;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
    outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outputDesc.Texture2D.MipSlice = 0;
    ID3D11VideoProcessorOutputView* outputView = nullptr;
    hr = m_VideoDevice->CreateVideoProcessorOutputView(
        m_BackBuffer, m_VideoEnum, &outputDesc, &outputView);
    if (FAILED(hr)) {
        inputView->Release();
        return false;
    }

    const unsigned turns = m_QuarterTurns.load();
    m_VideoContext->VideoProcessorSetStreamRotation(
        m_VideoProcessor, 0, turns != 0, RotationFor(turns));
    // A quarter or three-quarter turn puts the picture on its side, so the fit
    // has to be computed from the dimensions the viewer will actually see.
    const float visibleW = (turns & 1) ? float(sourceHeight) : float(sourceWidth);
    const float visibleH = (turns & 1) ? float(sourceWidth) : float(sourceHeight);
    const float sourceAspect = visibleW / visibleH;
    const float targetAspect = float(m_ClientWidth) / float(m_ClientHeight);
    RECT destination{};
    if (sourceAspect > targetAspect) {
        const LONG height = LONG(float(m_ClientWidth) / sourceAspect + 0.5f);
        destination = { 0, (LONG(m_ClientHeight) - height) / 2,
                        LONG(m_ClientWidth), (LONG(m_ClientHeight) + height) / 2 };
    } else {
        const LONG width = LONG(float(m_ClientHeight) * sourceAspect + 0.5f);
        destination = { (LONG(m_ClientWidth) - width) / 2, 0,
                        (LONG(m_ClientWidth) + width) / 2, LONG(m_ClientHeight) };
    }
    const RECT source{ 0, 0, LONG(sourceWidth), LONG(sourceHeight) };
    const RECT target{ 0, 0, LONG(m_ClientWidth), LONG(m_ClientHeight) };
    // Cache the letterbox rect so WndProc maps mouse events into it.
    m_DestX = destination.left;
    m_DestY = destination.top;
    m_DestW = destination.right - destination.left;
    m_DestH = destination.bottom - destination.top;
    D3D11_VIDEO_COLOR background{};
    background.RGBA.A = 1.0f;
    m_VideoContext->VideoProcessorSetOutputBackgroundColor(m_VideoProcessor, FALSE, &background);
    m_VideoContext->VideoProcessorSetOutputTargetRect(m_VideoProcessor, TRUE, &target);
    m_VideoContext->VideoProcessorSetStreamSourceRect(m_VideoProcessor, 0, TRUE, &source);
    m_VideoContext->VideoProcessorSetStreamDestRect(m_VideoProcessor, 0, TRUE, &destination);
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView;
    hr = m_VideoContext->VideoProcessorBlt(m_VideoProcessor, outputView, 0, 1, &stream);
    outputView->Release();
    inputView->Release();
    // Offer the same frame to Windows as a camera. Costs nothing until some
    // application actually opens the device.
    PublishToCamera(texture, subresource, sourceWidth, sourceHeight);
    // Present without waiting for vsync. SyncInterval=0 lets the worker thread
    // decode and present at the source rate instead of blocking ~one refresh
    // per frame behind the monitor. Tearing is irrelevant for a mirror, and the
    // swapchain (DISCARD, no ALLOW_TEARING) still accepts Present(0,...) - it
    // just does not tear-optimize, which is fine here.
    if (FAILED(hr) || FAILED(m_SwapChain->Present(0, 0))) return false;

    m_Disconnected = false;
    if (!m_Visible) {
        ShowWindow(m_Window, SW_SHOWNORMAL);
        UpdateWindow(m_Window);
        MoveOffForbiddenMonitor();
        m_Visible = true;
        // Windows restores this window at whatever size it was last left, and
        // maximised is a size a user reaches for on a mirror. Maximised on the
        // display the dashboard sits on, it hides the dashboard completely -
        // and an outside process cannot raise that window past the foreground
        // lock, so the dashboard has to raise itself. Ask it to.
        Status().raiseDashboardOnce.store(true);
    }

    // Honest DRM notice: MediaProjection delivers protected content as pure
    // black (by design; no secure flag exists). If near-total black persists
    // while frames keep arriving, overlay a notice instead of a confusing
    // black rectangle. Conservative (>= 98% of a coarse luma grid below 16) to
    // avoid false positives on merely dark scenes. Notice only - no bypass.
    const auto now = std::chrono::steady_clock::now();
    if (now - m_LastDrmCheck >= std::chrono::milliseconds(150)) {
        m_LastDrmCheck = now;
        m_DrmNearBlack = SampleNearBlack(texture, subresource, sourceWidth, sourceHeight);
        if (m_DrmNearBlack) {
            if (m_BlackSince.time_since_epoch().count() == 0) m_BlackSince = now;
            if (!m_DrmBlack && now - m_BlackSince >= std::chrono::milliseconds(1000)) {
                m_DrmBlack = true;
            }
        } else {
            m_BlackSince = {};
            if (m_DrmBlack) m_DrmBlack = false;
        }
    }
    if (m_DrmBlack) DrawDrmNotice();

    ++m_Presented;
    return true;
}

bool ReverseRenderer::SampleNearBlack(
        ID3D11Texture2D* texture, UINT subresource, UINT width, UINT height) {
    if (!texture || width == 0 || height == 0) return false;
    if (!m_DrmStaging || m_DrmStagingW != width || m_DrmStagingH != height) {
        ReleaseCom(m_DrmStaging);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(m_Device->CreateTexture2D(&desc, nullptr, &m_DrmStaging))) return false;
        m_DrmStagingW = width;
        m_DrmStagingH = height;
    }
    m_Context->CopySubresourceRegion(m_DrmStaging, 0, 0, 0, 0, texture, subresource, nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(m_Context->Map(m_DrmStaging, 0, D3D11_MAP_READ, 0, &mapped))) return false;
    const uint8_t* y = static_cast<const uint8_t*>(mapped.pData);
    const UINT stride = mapped.RowPitch;
    const UINT step = 16;
    UINT total = 0;
    UINT dark = 0;
    for (UINT yy = 0; yy < height; yy += step) {
        const uint8_t* row = y + size_t(yy) * stride;
        for (UINT xx = 0; xx < width; xx += step) {
            ++total;
            if (row[xx] < 16) ++dark;
        }
    }
    m_Context->Unmap(m_DrmStaging, 0);
    if (total == 0) return false;
    return (dark * 100) >= (total * 98);
}

void ReverseRenderer::DrawDrmNotice() {
    if (!m_Window) return;
    HDC dc = GetDC(m_Window);
    if (!dc) return;
    RECT client{};
    GetClientRect(m_Window, &client);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(224, 228, 235));
    const std::wstring text = L"Protected content (DRM) cannot be mirrored";
    DrawTextW(dc, text.c_str(), -1, &client,
              DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
    ReleaseDC(m_Window, dc);
}

void ReverseRenderer::ShowDisconnected(const std::string& reason) {
    if (!m_Window || !m_Visible) return;
    m_Disconnected = true;
    m_DrmBlack = false;
    m_DrmNearBlack = false;
    m_BlackSince = {};
    m_DisconnectReason = reason.empty() ? "Tablet disconnected" : reason;
    InvalidateRect(m_Window, nullptr, TRUE);
    UpdateWindow(m_Window);
}

void ReverseRenderer::PumpMessages() {
    MSG message{};
    while (PeekMessage(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessage(&message);
    }
}

void ReverseRenderer::SetPointerSink(
        std::function<void(uint8_t type, float nx, float ny, float pressure, bool stylus)> fn) {
    m_OnPointer = std::move(fn);
}

void ReverseRenderer::SetKeySink(
        std::function<void(uint16_t keyCode, uint8_t action, uint8_t meta)> fn) {
    m_OnKey = std::move(fn);
}

void ReverseRenderer::SetTextSink(std::function<void(const std::wstring&)> fn) {
    m_OnText = std::move(fn);
}

void ReverseRenderer::EmitPointer(uint8_t type, int x, int y) {
    // Gate: only when a sink is wired and the mirror is alive (not disconnected
    // or hidden behind the DRM notice). Pen/stylus pressure is later (K1b = mouse).
    if (!m_OnPointer || m_Disconnected || m_DrmBlack) return;
    float nx = 0.0f, ny = 0.0f;
    if (m_DestW > 0 && m_DestH > 0) {
        nx = float(x - m_DestX) / float(m_DestW);
        ny = float(y - m_DestY) / float(m_DestH);
    }
    // Clamp: a drag that leaves the letterbox still ends cleanly at the edge.
    nx = std::max(0.0f, std::min(1.0f, nx));
    ny = std::max(0.0f, std::min(1.0f, ny));
    m_OnPointer(type, nx, ny, 1.0f, false);
}

void ReverseRenderer::SetForbiddenMonitor(const std::wstring& deviceName) {
    {
        std::lock_guard<std::mutex> lock(m_MonitorMutex);
        m_ForbiddenMonitor = deviceName;
    }
    if (m_Window) PostMessage(m_Window, WM_CHECK_MONITOR, 0, 0);
}

void ReverseRenderer::MoveOffForbiddenMonitor() {
    if (!m_Window || m_Moving) return;
    std::wstring forbidden;
    {
        std::lock_guard<std::mutex> lock(m_MonitorMutex);
        forbidden = m_ForbiddenMonitor;
    }
    if (forbidden.empty()) return;
    HMONITOR current = MonitorFromWindow(m_Window, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(current, &info) || _wcsicmp(info.szDevice, forbidden.c_str()) != 0) return;

    POINT origin{ 0, 0 };
    HMONITOR primary = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO primaryInfo{};
    primaryInfo.cbSize = sizeof(primaryInfo);
    if (!GetMonitorInfoW(primary, &primaryInfo)) return;
    RECT windowRect{};
    GetWindowRect(m_Window, &windowRect);
    const int width = windowRect.right - windowRect.left;
    const int height = windowRect.bottom - windowRect.top;
    const int x = primaryInfo.rcWork.left +
        std::max(0L, (primaryInfo.rcWork.right - primaryInfo.rcWork.left - width) / 2);
    const int y = primaryInfo.rcWork.top +
        std::max(0L, (primaryInfo.rcWork.bottom - primaryInfo.rcWork.top - height) / 2);
    m_Moving = true;
    SetWindowPos(m_Window, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    m_Moving = false;
    std::cout << "[reverse-render] feedback guard moved the tablet window to the primary monitor"
              << std::endl;
}

void ReverseRenderer::Shutdown() {
    ReleaseCom(m_VideoProcessor);
    ReleaseCom(m_VideoEnum);
    ReleaseCom(m_VideoContext);
    ReleaseCom(m_VideoDevice);
    ReleaseCom(m_RenderTarget);
    ReleaseCom(m_BackBuffer);
    ReleaseCom(m_DrmStaging);
    ReleaseCom(m_CamProcessor);
    ReleaseCom(m_CamEnum);
    ReleaseCom(m_CamTarget);
    ReleaseCom(m_CamStaging);
    ReleaseCom(m_SwapChain);
    ReleaseCom(m_Context);
    ReleaseCom(m_Device);
    if (m_Window) {
        DestroyWindow(m_Window);
        m_Window = nullptr;
    }
    m_Visible = false;
}

} // namespace superclone

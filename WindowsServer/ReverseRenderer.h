#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>

#include "VirtualCamera.h"

namespace superclone {

// Owned and called only by the reverse worker thread. It intentionally owns a
// dedicated D3D11 device so reverse decode/present cannot contend with Desktop
// Duplication or the latency-sensitive forward encoder context.
class ReverseRenderer {
public:
    ReverseRenderer() = default;
    ~ReverseRenderer();

    bool Initialize(HINSTANCE instance, const std::wstring& forbiddenMonitor);
    void Shutdown();
    void PumpMessages();
    bool PresentNv12(ID3D11Texture2D* texture, UINT subresource, UINT sourceWidth, UINT sourceHeight);

    // Mouse -> tablet control. The sink is invoked with normalized 0..1
    // coordinates mapped into the letterboxed video rect.
    void SetPointerSink(std::function<void(uint8_t type, float nx, float ny,
                                           float pressure, bool stylus)> fn);

    // K2 keyboard -> tablet. m_OnKey carries non-character keys (Enter, Backspace,
    // arrows, Tab, Esc, Del, Home, End) and any key pressed with Ctrl/Alt held
    // (so combos like Ctrl+C work), as Android keyCodes with down/up + meta.
    // m_OnText carries plain printable text (letters, digits, space, and Unicode)
    // which the PC sends as a TYPE_TEXT run to the agent.
    void SetKeySink(std::function<void(uint16_t keyCode, uint8_t action, uint8_t meta)> fn);
    void SetTextSink(std::function<void(const std::wstring&)> fn);

    void ShowDisconnected(const std::string& reason);
    void SetForbiddenMonitor(const std::wstring& deviceName);

    ID3D11Device* Device() const { return m_Device; }
    ID3D11DeviceContext* Context() const { return m_Context; }
    uint64_t PresentedFrames() const { return m_Presented.load(); }

private:
    static constexpr UINT WM_CHECK_MONITOR = WM_APP + 0x51;
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);
    void EmitPointer(uint8_t type, int x, int y);
    bool CreateDeviceAndSwapChain();
    bool RecreateBackBuffer();
    bool EnsureVideoProcessor(UINT sourceWidth, UINT sourceHeight);
    void Resize(UINT width, UINT height);
    void MoveOffForbiddenMonitor();
    bool SampleNearBlack(ID3D11Texture2D* texture, UINT subresource, UINT width, UINT height);
    void DrawDrmNotice();

    HINSTANCE m_Instance = nullptr;
    HWND m_Window = nullptr;
    ID3D11Device* m_Device = nullptr;
    ID3D11DeviceContext* m_Context = nullptr;
    IDXGISwapChain* m_SwapChain = nullptr;
    ID3D11Texture2D* m_BackBuffer = nullptr;

public:
    // Wires the stream out to Windows as a camera device. Optional: null simply
    // means the picture stays in this window. The renderer owns the conversion
    // because it already has the device, the context and the frame.
    void SetVirtualCamera(VirtualCamera* camera) { m_VirtualCamera = camera; }

    // Quarter turns to apply to the incoming picture. A camera sensor sits at a
    // fixed angle to the tablet and its frames reach the encoder uncorrected,
    // so the turn happens here - which fixes the window and the virtual camera
    // together, and costs nothing because the video processor does it anyway.
    void SetRotation(unsigned quarterTurns) { m_QuarterTurns.store(quarterTurns & 3); }

private:
    // A second processor, because the on-screen one is sized to the window and
    // letterboxes; a camera wants the picture at its own size with no bars.
    bool EnsureCameraTargets(UINT sourceWidth, UINT sourceHeight);
    void PublishToCamera(ID3D11Texture2D* texture, UINT subresource,
                         UINT sourceWidth, UINT sourceHeight);

    VirtualCamera* m_VirtualCamera = nullptr;
    std::atomic<unsigned> m_QuarterTurns{ 0 };
    ID3D11VideoProcessor* m_CamProcessor = nullptr;
    ID3D11VideoProcessorEnumerator* m_CamEnum = nullptr;
    ID3D11Texture2D* m_CamTarget = nullptr;    // BGRA, source size
    ID3D11Texture2D* m_CamStaging = nullptr;   // CPU-readable copy of the above
    UINT m_CamWidth = 0;
    UINT m_CamHeight = 0;
    ID3D11RenderTargetView* m_RenderTarget = nullptr;
    ID3D11VideoDevice* m_VideoDevice = nullptr;
    ID3D11VideoContext* m_VideoContext = nullptr;
    ID3D11VideoProcessorEnumerator* m_VideoEnum = nullptr;
    ID3D11VideoProcessor* m_VideoProcessor = nullptr;
    UINT m_ClientWidth = 0;
    UINT m_ClientHeight = 0;
    UINT m_SourceWidth = 0;
    UINT m_SourceHeight = 0;
    bool m_Visible = false;
    bool m_Disconnected = false;
    bool m_Moving = false;
    bool m_DrmBlack = false;
    bool m_DrmNearBlack = false;
    std::string m_DisconnectReason = "Tablet disconnected";
    std::mutex m_MonitorMutex;
    std::wstring m_ForbiddenMonitor;
    std::atomic<uint64_t> m_Presented{ 0 };

    // Letterboxed video destination rect (client coords), refreshed each
    // PresentNv12 so WndProc can map mouse points into it.
    int m_DestX = 0;
    int m_DestY = 0;
    int m_DestW = 0;
    int m_DestH = 0;
    std::function<void(uint8_t type, float nx, float ny, float pressure, bool stylus)> m_OnPointer;
    std::function<void(uint16_t keyCode, uint8_t action, uint8_t meta)> m_OnKey;
    std::function<void(const std::wstring&)> m_OnText;

    ID3D11Texture2D* m_DrmStaging = nullptr;
    UINT m_DrmStagingW = 0;
    UINT m_DrmStagingH = 0;
    std::chrono::steady_clock::time_point m_BlackSince{};
    std::chrono::steady_clock::time_point m_LastDrmCheck{};
};

} // namespace superclone

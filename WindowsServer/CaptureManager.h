#pragma once
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <iostream>
#include <string>
#include <vector>
#include "CursorCompositor.h"

class CaptureManager {
public:
    CaptureManager();
    ~CaptureManager();

    // outputIndex selects which DXGI output to duplicate (0 = first adapter
    // output). Extend mode points this at the virtual display.
    bool Initialize(UINT outputIndex = 0);

    // Hot-plug recovery: re-acquire a monitor by its \\.\DISPLAYn device name
    // (indices renumber when the topology changes, names are stable).
    bool InitializeByName(const std::wstring& deviceName);

    // Device name of the currently targeted monitor ("\\.\DISPLAY3"), or empty.
    std::wstring DeviceName() const { return m_DeviceName; }

    // True when duplication is down AND the monitor no longer exists on any
    // adapter - i.e. it was unplugged / torn down while we were capturing it.
    // A mere mode change (duplication recreated) does NOT count as lost.
    bool OutputLost() const;

    // Prints every duplicable output with its virtual-desktop rectangle.
    static void ListOutputs();

    // Returns the global --display index (same numbering as ListOutputs) of
    // the first output that lives on a VIRTUAL / indirect-display adapter
    // (Amyuni usbmmIdd, spacedesk, SuperDisplay, IddCx-class, ...), or -1 when
    // only physical monitors are attached. Optionally reports the adapter name.
    static int FindVirtualDisplayIndex(std::wstring* adapterNameOut = nullptr);
    // Topology changes knock the virtual display down to a lesser mode (seen
    // live: 2456x1600 -> 1640x1068, which the tablet then upscales). Put it
    // back on its largest advertised mode; a no-op when already there.
    static bool RestoreVirtualNativeMode();
    // Returns the global display index of physical screen ordinal (0 = Screen
    // 1), using the exact ListOutputs enumeration and skipping virtual outputs.
    static int FindPhysicalDisplayIndex(UINT physicalOrdinal);
    // Same enumeration and the same indices ListOutputs prints, as strings the
    // settings UI can put in a dropdown. One source of truth for what index N is.
    static std::vector<std::string> DescribeOutputs();

    // Returns the manager-owned BGRA copy of the newest desktop frame, or
    // nullptr when no new frame arrived within the wait window. The texture
    // is copied BEFORE ReleaseFrame, so it stays stable while the encoder
    // reads it. Caller must NOT Release the returned pointer.
    ID3D11Texture2D* AcquireLatestFrame(UINT timeoutMs = 100);

    // Last successfully captured frame (duplication only reports changes, so
    // a static desktop needs re-encoding of this). Null until a frame arrived.
    ID3D11Texture2D* LatestFrame() const { return m_HasFrame ? m_ComposedTex : nullptr; }

    // DXGI reports how many desktop presents accumulated since the previous
    // acquisition. Values above one prove the consumer missed source frames.
    UINT LastAccumulatedFrames() const { return m_LastAccumulatedFrames; }

    // Re-draws the cursor onto the last frame when it moved over an otherwise
    // static desktop (which produces no duplication frame at all). Returns
    // true when the picture changed and should be re-encoded.
    bool RefreshCursorOnly();

    void Cleanup();

    ID3D11Device* GetDevice() const { return m_Device; }
    UINT Width() const { return m_Width; }
    UINT Height() const { return m_Height; }

    // Top-left of the captured output in VIRTUAL DESKTOP coordinates. Pen
    // injection must add this: a monitor placed left of / above the primary
    // has negative origins, and injecting raw 0..W coords would land on the
    // wrong screen.
    LONG OriginX() const { return m_OriginX; }
    LONG OriginY() const { return m_OriginY; }

private:
    // Recreates only the duplication + copy texture; the D3D device (which the
    // encoder shares) is left untouched.
    bool CreateDuplication();
    // Shared body of Initialize / InitializeByName: opens the output whose
    // DXGI DeviceName matches, binds a duplicating D3D device, starts capture.
    bool OpenTarget(const WCHAR* targetName);
    static bool OutputExists(const WCHAR* targetName);

    ID3D11Device* m_Device;
    ID3D11DeviceContext* m_DeviceContext;
    IDXGIOutputDuplication* m_DeskDupl;
    // The adapter that actually owns the captured output. On Optimus laptops
    // the desktop lives on the iGPU while the default D3D adapter may be the
    // dGPU, and duplication only works on the owning adapter.
    IDXGIAdapter1* m_Adapter = nullptr;
    UINT m_AdapterOutput = 0;   // output index within m_Adapter
    ID3D11Texture2D* m_CopyTex = nullptr;      // pristine desktop, no cursor
    ID3D11Texture2D* m_ComposedTex = nullptr;  // pristine + cursor: what we encode
    bool m_ModeChanged = false;   // output mode changed under a live duplication
    UINT m_Width = 0;
    UINT m_Height = 0;
    UINT m_OutputIndex = 0;
    std::wstring m_DeviceName;   // \\.\DISPLAYn of the captured output
    LONG m_OriginX = 0;
    LONG m_OriginY = 0;
    bool m_HasFrame = false;
    UINT m_LastAccumulatedFrames = 0;

    // Composites the duplication mouse pointer into m_CopyTex (additive).
    CursorCompositor m_Cursor;
};

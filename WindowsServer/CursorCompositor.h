#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdint>
#include <vector>

// Draws the mouse pointer into the captured BGRA frame.
//
// Desktop duplication is supposed to deliver pointer metadata in
// DXGI_OUTDUPL_FRAME_INFO, but on this machine (and on plenty of others -
// hybrid graphics, indirect-display drivers present) it reports nothing at
// all, so the mirror would show no cursor. This uses the Win32 cursor API
// instead: GetCursorInfo for position/visibility and DrawIconEx to rasterize
// the shape, which handles colour, monochrome and masked cursors for us and
// works regardless of the duplication driver's behaviour.
//
// Blending is CPU-side over ONLY the cursor rectangle: that region is copied
// into a small staging texture, blended, and copied back - never the whole frame.
class CursorCompositor {
public:
    void Init(ID3D11Device* device, ID3D11DeviceContext* context);
    void Release();

    // Screen origin of the captured output in virtual-desktop coordinates.
    void SetOutputOrigin(LONG x, LONG y) { m_OriginX = x; m_OriginY = y; }

    // True when the pointer moved or changed shape since the last call, so the
    // capture loop can treat a cursor-only move as a reason to send a frame.
    bool PollCursorChanged();

    // Alpha-blends the current pointer into `target` (full-frame BGRA texture).
    bool Composite(ID3D11Texture2D* target);

private:
    bool EnsureStaging(UINT width, UINT height);
    bool RasterizeCursor(HCURSOR cursor, int& outW, int& outH, int& hotX, int& hotY);

    ID3D11Device* m_Device = nullptr;
    ID3D11DeviceContext* m_Context = nullptr;
    ID3D11Texture2D* m_Staging = nullptr;
    UINT m_StagingW = 0, m_StagingH = 0;

    LONG m_OriginX = 0, m_OriginY = 0;

    // Rasterized cursor cache (BGRA, premultiplied-alpha-free straight alpha).
    HCURSOR m_CachedCursor = nullptr;
    std::vector<uint8_t> m_Pixels;
    int m_CurW = 0, m_CurH = 0, m_HotX = 0, m_HotY = 0;

    POINT m_LastPos = { -1, -1 };
    bool m_LastVisible = false;
};

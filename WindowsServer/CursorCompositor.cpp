#include "CursorCompositor.h"
#include <cstring>
#include <iostream>

void CursorCompositor::Init(ID3D11Device* device, ID3D11DeviceContext* context) {
    m_Device = device;
    m_Context = context;
}

void CursorCompositor::Release() {
    if (m_Staging) { m_Staging->Release(); m_Staging = nullptr; }
    m_StagingW = m_StagingH = 0;
    m_Pixels.clear();
    m_Pixels.shrink_to_fit();
    m_CachedCursor = nullptr;
    m_CurW = m_CurH = 0;
    m_Device = nullptr;
    m_Context = nullptr;
}

bool CursorCompositor::PollCursorChanged() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci)) return false;

    const bool visible = (ci.flags & CURSOR_SHOWING) != 0;
    const bool changed = visible != m_LastVisible ||
                         ci.ptScreenPos.x != m_LastPos.x ||
                         ci.ptScreenPos.y != m_LastPos.y ||
                         ci.hCursor != m_CachedCursor;
    m_LastVisible = visible;
    m_LastPos = ci.ptScreenPos;
    return changed;
}

// Renders the cursor into a 32-bit BGRA DIB. DrawIconEx resolves colour,
// monochrome and masked cursors, so we do not parse mask formats ourselves.
bool CursorCompositor::RasterizeCursor(HCURSOR cursor, int& outW, int& outH, int& hotX, int& hotY) {
    if (cursor == m_CachedCursor && m_CurW > 0) {
        outW = m_CurW; outH = m_CurH; hotX = m_HotX; hotY = m_HotY;
        return true;
    }

    ICONINFO info{};
    if (!GetIconInfo(cursor, &info)) return false;

    int w = 0, h = 0;
    BITMAP bm{};
    if (info.hbmColor && GetObject(info.hbmColor, sizeof(bm), &bm)) {
        w = bm.bmWidth; h = bm.bmHeight;
    } else if (info.hbmMask && GetObject(info.hbmMask, sizeof(bm), &bm)) {
        w = bm.bmWidth; h = bm.bmHeight / 2; // AND+XOR stacked vertically
    }
    hotX = int(info.xHotspot);
    hotY = int(info.yHotspot);
    if (info.hbmColor) DeleteObject(info.hbmColor);
    if (info.hbmMask) DeleteObject(info.hbmMask);
    if (w <= 0 || h <= 0 || w > 256 || h > 256) return false;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;

    if (dib && bits) {
        HGDIOBJ old = SelectObject(memDc, dib);
        std::memset(bits, 0, size_t(w) * h * 4);
        // DI_NORMAL applies the mask then the colour, giving us straight alpha
        // for ARGB cursors and opaque pixels for legacy ones.
        if (DrawIconEx(memDc, 0, 0, cursor, w, h, 0, nullptr, DI_NORMAL)) {
            m_Pixels.assign(static_cast<uint8_t*>(bits),
                            static_cast<uint8_t*>(bits) + size_t(w) * h * 4);

            // Legacy (non-alpha) cursors come back with alpha == 0 everywhere.
            // Detect that and rebuild alpha from the AND mask semantics: any
            // pixel DrawIconEx actually wrote is opaque, black background is not.
            bool anyAlpha = false;
            for (size_t i = 3; i < m_Pixels.size(); i += 4) {
                if (m_Pixels[i] != 0) { anyAlpha = true; break; }
            }
            if (!anyAlpha) {
                // Redraw over white and over black; pixels that differ are
                // transparent, pixels that match are solid cursor content.
                std::vector<uint8_t> onWhite;
                std::memset(bits, 0xFF, size_t(w) * h * 4);
                DrawIconEx(memDc, 0, 0, cursor, w, h, 0, nullptr, DI_NORMAL);
                onWhite.assign(static_cast<uint8_t*>(bits),
                               static_cast<uint8_t*>(bits) + size_t(w) * h * 4);
                for (size_t p = 0; p < m_Pixels.size(); p += 4) {
                    const bool same = m_Pixels[p] == onWhite[p] &&
                                      m_Pixels[p + 1] == onWhite[p + 1] &&
                                      m_Pixels[p + 2] == onWhite[p + 2];
                    m_Pixels[p + 3] = same ? 255 : 0;
                }
            }
            ok = true;
        }
        SelectObject(memDc, old);
    }

    if (dib) DeleteObject(dib);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);

    if (!ok) return false;
    m_CachedCursor = cursor;
    m_CurW = w; m_CurH = h; m_HotX = hotX; m_HotY = hotY;
    outW = w; outH = h;
    return true;
}

bool CursorCompositor::EnsureStaging(UINT width, UINT height) {
    if (m_Staging && m_StagingW == width && m_StagingH == height) return true;
    if (m_Staging) { m_Staging->Release(); m_Staging = nullptr; }
    m_StagingW = m_StagingH = 0;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_Device->CreateTexture2D(&desc, nullptr, &m_Staging))) {
        m_Staging = nullptr;
        return false;
    }
    m_StagingW = width;
    m_StagingH = height;
    return true;
}

bool CursorCompositor::Composite(ID3D11Texture2D* target) {
    if (!target || !m_Context || !m_Device) return false;

    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return false;

    int w = 0, h = 0, hotX = 0, hotY = 0;
    if (!RasterizeCursor(ci.hCursor, w, h, hotX, hotY)) return false;

    D3D11_TEXTURE2D_DESC targetDesc;
    target->GetDesc(&targetDesc);
    const LONG screenW = LONG(targetDesc.Width);
    const LONG screenH = LONG(targetDesc.Height);

    // Virtual-desktop position -> this output's local pixels, minus the hotspot.
    LONG left = ci.ptScreenPos.x - m_OriginX - hotX;
    LONG top = ci.ptScreenPos.y - m_OriginY - hotY;

    LONG srcLeft = 0, srcTop = 0;
    if (left < 0) { srcLeft = -left; left = 0; }
    if (top < 0) { srcTop = -top; top = 0; }
    LONG drawW = w - srcLeft;
    LONG drawH = h - srcTop;
    if (left + drawW > screenW) drawW = screenW - left;
    if (top + drawH > screenH) drawH = screenH - top;
    if (drawW <= 0 || drawH <= 0) return false; // off this monitor

    if (!EnsureStaging(UINT(drawW), UINT(drawH))) return false;

    D3D11_BOX box{};
    box.left = UINT(left);
    box.top = UINT(top);
    box.front = 0;
    box.right = UINT(left + drawW);
    box.bottom = UINT(top + drawH);
    box.back = 1;
    m_Context->CopySubresourceRegion(m_Staging, 0, 0, 0, 0, target, 0, &box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(m_Context->Map(m_Staging, 0, D3D11_MAP_READ_WRITE, 0, &mapped))) return false;

    for (LONG y = 0; y < drawH; ++y) {
        uint8_t* dst = static_cast<uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
        const uint8_t* src = m_Pixels.data() + (size_t(y + srcTop) * w + srcLeft) * 4;
        for (LONG x = 0; x < drawW; ++x) {
            const uint8_t a = src[3];
            if (a == 255) {
                dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
            } else if (a != 0) {
                dst[0] = uint8_t((src[0] * a + dst[0] * (255 - a)) / 255);
                dst[1] = uint8_t((src[1] * a + dst[1] * (255 - a)) / 255);
                dst[2] = uint8_t((src[2] * a + dst[2] * (255 - a)) / 255);
            }
            dst[3] = 255;
            dst += 4;
            src += 4;
        }
    }
    m_Context->Unmap(m_Staging, 0);

    m_Context->CopySubresourceRegion(target, 0, UINT(left), UINT(top), 0, m_Staging, 0, nullptr);
    return true;
}

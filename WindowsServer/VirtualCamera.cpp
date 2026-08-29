#include "VirtualCamera.h"

#include <windows.h>
#include <iostream>

namespace superclone {

namespace {

// The registry knows where the filter lives, because whoever registered it put
// the path there. Asking is better than guessing: the DLL is not installed to a
// fixed location, and on this machine it sits wherever it was built.
std::wstring SoftcamPathFromRegistry() {
    // CLSID_VideoInputDeviceCategory - the list Windows shows as "cameras".
    const wchar_t* kInstances =
        L"SOFTWARE\\Classes\\CLSID\\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\\Instance";
    HKEY instances = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kInstances, 0, KEY_READ, &instances) != ERROR_SUCCESS) {
        return L"";
    }
    std::wstring found;
    for (DWORD i = 0;; ++i) {
        wchar_t name[256]{};
        DWORD nameLen = 256;
        if (RegEnumKeyExW(instances, i, name, &nameLen, nullptr, nullptr, nullptr, nullptr)
            != ERROR_SUCCESS) {
            break;
        }
        HKEY entry = nullptr;
        if (RegOpenKeyExW(instances, name, 0, KEY_READ, &entry) != ERROR_SUCCESS) continue;

        wchar_t friendly[256]{};
        DWORD size = sizeof(friendly);
        const bool isSoftcam =
            RegQueryValueExW(entry, L"FriendlyName", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(friendly), &size) == ERROR_SUCCESS
            && wcsstr(friendly, L"Softcam") != nullptr;
        RegCloseKey(entry);
        if (!isSoftcam) continue;

        // The instance key is named after the filter's CLSID, so its
        // InprocServer32 default value is the DLL we want to load.
        std::wstring server = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + name
                            + L"\\InprocServer32";
        HKEY inproc = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, server.c_str(), 0, KEY_READ, &inproc)
            == ERROR_SUCCESS) {
            wchar_t path[MAX_PATH]{};
            DWORD pathSize = sizeof(path);
            if (RegQueryValueExW(inproc, nullptr, nullptr, nullptr,
                                 reinterpret_cast<LPBYTE>(path), &pathSize) == ERROR_SUCCESS) {
                found = path;
            }
            RegCloseKey(inproc);
        }
        if (!found.empty()) break;
    }
    RegCloseKey(instances);
    return found;
}

} // namespace

VirtualCamera::~VirtualCamera() { Stop(); }

bool VirtualCamera::LoadModule() {
    if (m_Module) return true;

    // Beside the exe first: a copy we control cannot be swept away the way a
    // build directory can. The registered path is the fallback.
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring beside(exePath);
    const size_t slash = beside.find_last_of(L"\\/");
    if (slash != std::wstring::npos) beside = beside.substr(0, slash) + L"\\softcam.dll";

    for (const std::wstring& candidate : { beside, SoftcamPathFromRegistry() }) {
        if (candidate.empty()) continue;
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        m_Module = LoadLibraryW(candidate.c_str());
        if (m_Module) { m_ModulePath = candidate; break; }
    }
    if (!m_Module) return false;

    m_Create = reinterpret_cast<PfnCreate>(GetProcAddress(m_Module, "scCreateCamera"));
    m_Delete = reinterpret_cast<PfnDelete>(GetProcAddress(m_Module, "scDeleteCamera"));
    m_Send   = reinterpret_cast<PfnSend>(GetProcAddress(m_Module, "scSendFrame"));
    m_IsConnected = reinterpret_cast<PfnIsConn>(GetProcAddress(m_Module, "scIsConnected"));
    if (!m_Create || !m_Delete || !m_Send) {
        FreeLibrary(m_Module);
        m_Module = nullptr;
        return false;
    }
    return true;
}

bool VirtualCamera::Start(UINT width, UINT height, double fps) {
    // The rate is part of the camera's identity, same as the size: consumers
    // pace their reads by what was declared at creation. A 5fps tolerance
    // keeps the tablet's minor rate wobble (52 vs 55) from recreating the
    // device - and dropping every consumer - once per status report.
    if (m_Camera && width == m_Width && height == m_Height &&
        m_Fps > 0.0 && fps > m_Fps - 5.0 && fps < m_Fps + 5.0) return true;
    if (width == 0 || height == 0) return false;
    // Creation already failed at this size; do not hammer it once per frame.
    // A different size is a genuinely new attempt and clears this.
    if (m_CreateFailedAt.first == width && m_CreateFailedAt.second == height) return false;

    // Release the camera but NOT the module. Start() runs per presented frame,
    // and unloading here meant a failing create produced a LoadLibrary and a
    // FreeLibrary sixty times a second. The DLL is small and stays until we do.
    ReleaseCamera();
    if (!LoadModule()) {
        // Start() is called for every presented frame, so this has to be said
        // once and then dropped - otherwise a machine without softcam gets the
        // same line sixty times a second.
        if (!m_ReportedMissing) {
            m_ReportedMissing = true;
            std::cout << "[vcam] softcam is not installed - the tablet will not appear "
                         "as a camera to other applications" << std::endl;
        }
        return false;
    }
    m_Camera = m_Create(int(width), int(height), float(fps));
    if (!m_Camera) {
        // Same reasoning as the missing-DLL notice: per-frame caller.
        m_CreateFailedAt = { width, height };
        std::cerr << "[vcam] scCreateCamera failed for " << width << "x" << height
                  << " - not offering a camera" << std::endl;
        return false;
    }
    m_CreateFailedAt = { 0, 0 };
    m_Width = width;
    m_Height = height;
    m_Fps = fps;
    m_Rgb.assign(size_t(width) * height * 3, 0);
    std::wcout << L"[vcam] publishing " << width << L"x" << height << L" via "
               << m_ModulePath << std::endl;
    return true;
}

void VirtualCamera::ReleaseCamera() {
    if (m_Camera && m_Delete) m_Delete(m_Camera);
    m_Camera = nullptr;
    m_Width = m_Height = 0;
    m_Fps = 0.0;
    m_Rgb.clear();
}

void VirtualCamera::Stop() {
    ReleaseCamera();
    if (m_Module) {
        FreeLibrary(m_Module);
        m_Module = nullptr;
        m_Create = nullptr;
        m_Delete = nullptr;
        m_Send = nullptr;
        m_IsConnected = nullptr;
    }
}

bool VirtualCamera::HasConsumer() const {
    if (!m_Camera || !m_IsConnected) return false;
    return m_IsConnected(m_Camera);
}

bool VirtualCamera::Publish(ID3D11DeviceContext* context, ID3D11Texture2D* stagingBgra) {
    if (!m_Camera || !context || !stagingBgra) return false;
    // Nobody is watching, so there is nothing to pay for. The map below is the
    // expensive part of this function and it would be pure waste here.
    if (!HasConsumer()) return true;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(stagingBgra, 0, D3D11_MAP_READ, 0, &mapped))) return false;

    // Rows go across top-down, exactly as the texture stores them. This loop
    // used to write bottom-up on the theory that softcam wants a Windows DIB -
    // it does not: softcam performs the DIB inversion itself, so pre-flipping
    // here double-flipped, and every consumer (ffmpeg, and so Zoom and the
    // rest) saw the picture vertically mirrored against the mirror window.
    // Proven side by side on 2026-08-29: the window and an ffmpeg capture of
    // the DirectShow filter showed the same scene inverted relative to each
    // other. Byte order needs no work: DirectShow's "RGB24" is B, G, R per
    // pixel, which is what a BGRA source already gives us.
    const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < m_Height; ++y) {
        const uint8_t* srcRow = src + size_t(y) * mapped.RowPitch;
        uint8_t* dstRow = m_Rgb.data() + size_t(y) * m_Width * 3;
        for (UINT x = 0; x < m_Width; ++x) {
            dstRow[x * 3 + 0] = srcRow[x * 4 + 0];   // B
            dstRow[x * 3 + 1] = srcRow[x * 4 + 1];   // G
            dstRow[x * 3 + 2] = srcRow[x * 4 + 2];   // R
        }
    }
    context->Unmap(stagingBgra, 0);
    m_Send(m_Camera, m_Rgb.data());
    return true;
}

} // namespace superclone

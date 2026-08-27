#include "CaptureManager.h"
#include <vector>
#include <string>
#include <algorithm>
#include <cwctype>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

// Hybrid-graphics hint: 0 asks NVIDIA Optimus / AMD PowerXpress to leave this
// process on the integrated GPU. Desktop Duplication only works on the adapter
// that composites the desktop; on this Precision 7720 that is the Intel iGPU,
// and running on the Quadro makes DuplicateOutput return DXGI_ERROR_UNSUPPORTED.
extern "C" {
    __declspec(dllexport) DWORD NvOptimusEnablement = 0;
    __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 0;
}

CaptureManager::CaptureManager() : m_Device(nullptr), m_DeviceContext(nullptr), m_DeskDupl(nullptr) {}

CaptureManager::~CaptureManager() {
    Cleanup();
}

namespace {

// Adapter-description substrings that identify indirect / virtual display
// adapters. Matched case-insensitively against DXGI_ADAPTER_DESC1::Description.
const wchar_t* const kVirtualAdapterMarkers[] = {
    L"virtual",       // "USB Mobile Monitor Virtual Display", "SuperDisplay Virtual Adapter",
                      // "Parsec Virtual Display Adapter", ...
    L"indirect",      // generic IddCx-class adapters
    L"idd",           // usbmmIdd and friends
    L"spacedesk",
    L"superdisplay",
    L"screen clone",  // our own IddCx driver
    L"amyuni",
    L"parsec-vdd",
    L"mirroring",     // legacy Miracast/remote mirrors
};

// An IddCx display is presented THROUGH the render adapter, so DXGI reports it
// on "Intel(R) HD Graphics 530" exactly like a physical monitor - no adapter
// name can identify it. Windows does record the OUTPUT TECHNOLOGY per target,
// and indirect displays are flagged there, which is the definitive signal.
bool OutputIsVirtualMonitor(const wchar_t* gdiDeviceName) {
    if (!gdiDeviceName) return false;

    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                           &modeCount, modes.data(), nullptr) != ERROR_SUCCESS) return false;

    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (wcscmp(src.viewGdiDeviceName, gdiDeviceName) != 0) continue;

        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
        tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgt.header.size = sizeof(tgt);
        tgt.header.adapterId = paths[i].targetInfo.adapterId;
        tgt.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tgt.header) != ERROR_SUCCESS) continue;

        switch (tgt.outputTechnology) {
        case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED:
        case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL:
        case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_USB_TUNNEL:
            return true;
        default:
            break;
        }
        // Fall back to the monitor's friendly name for adapters that report a
        // conventional technology (some third-party IddCx drivers do).
        std::wstring name = tgt.monitorFriendlyDeviceName;
        std::transform(name.begin(), name.end(), name.begin(), ::towlower);
        for (const wchar_t* marker : kVirtualAdapterMarkers) {
            if (name.find(marker) != std::wstring::npos) return true;
        }
        return false;
    }
    return false;
}

bool AdapterIsVirtual(const wchar_t* description) {
    if (!description) return false;
    std::wstring desc = description;
    std::transform(desc.begin(), desc.end(), desc.begin(), ::towlower);
    // Software rasterizers are not displays we want to stream.
    if (desc.find(L"basic render") != std::wstring::npos ||
        desc.find(L"warp") != std::wstring::npos) return false;
    for (const wchar_t* marker : kVirtualAdapterMarkers) {
        if (desc.find(marker) != std::wstring::npos) return true;
    }
    return false;
}

} // namespace

int CaptureManager::FindVirtualDisplayIndex(std::wstring* adapterNameOut) {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return -1;

    int result = -1;
    std::vector<std::wstring> seenNames;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        // Do NOT exclude DXGI_ADAPTER_FLAG_SOFTWARE here: indirect-display
        // adapters (ours included) are commonly reported as software, and
        // filtering on it rejected the very display we were looking for.
        // AdapterIsVirtual already refuses the WARP/Basic Render fallbacks.
        const bool virtualAdapter = AdapterIsVirtual(ad.Description);
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            output->GetDesc(&desc);
            output->Release();
            if (!desc.AttachedToDesktop) continue;
            if (std::find(seenNames.begin(), seenNames.end(), desc.DeviceName) != seenNames.end()) continue;
            seenNames.emplace_back(desc.DeviceName);
            if ((virtualAdapter || OutputIsVirtualMonitor(desc.DeviceName)) && result < 0) {
                result = int(seenNames.size()) - 1;
                if (adapterNameOut) *adapterNameOut = ad.Description;
            }
        }
        adapter->Release();
    }
    factory->Release();
    return result;
}

bool CaptureManager::RestoreVirtualNativeMode() {
    // Locate the virtual output's \\.\DISPLAYn name with the same enumeration
    // FindVirtualDisplayIndex uses, so both always agree on which display
    // "the virtual one" is.
    WCHAR name[32]{};
    {
        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return false;
        IDXGIAdapter1* adapter = nullptr;
        for (UINT a = 0; !name[0] && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
            DXGI_ADAPTER_DESC1 ad{};
            adapter->GetDesc1(&ad);
            const bool virtualAdapter = AdapterIsVirtual(ad.Description);
            IDXGIOutput* output = nullptr;
            for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
                DXGI_OUTPUT_DESC desc{};
                output->GetDesc(&desc);
                output->Release();
                if (!desc.AttachedToDesktop) continue;
                if (virtualAdapter || OutputIsVirtualMonitor(desc.DeviceName)) {
                    wcsncpy_s(name, desc.DeviceName, _TRUNCATE);
                    break;
                }
            }
            adapter->Release();
        }
        factory->Release();
    }
    if (!name[0]) return false;

    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsW(name, ENUM_CURRENT_SETTINGS, &current)) return false;

    DEVMODEW best{};
    best.dmSize = sizeof(best);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    for (DWORD i = 0; EnumDisplaySettingsW(name, i, &mode); ++i) {
        const DWORD area = mode.dmPelsWidth * mode.dmPelsHeight;
        const DWORD bestArea = best.dmPelsWidth * best.dmPelsHeight;
        if (area > bestArea ||
            (area == bestArea && mode.dmDisplayFrequency > best.dmDisplayFrequency)) {
            best = mode;
        }
    }
    if (best.dmPelsWidth == 0) return false;
    if (current.dmPelsWidth == best.dmPelsWidth &&
        current.dmPelsHeight == best.dmPelsHeight) {
        return true;   // already native
    }

    best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    if (ChangeDisplaySettingsExW(name, &best, nullptr, 0, nullptr) != DISP_CHANGE_SUCCESSFUL) {
        return false;
    }
    char n[32]{};
    WideCharToMultiByte(CP_UTF8, 0, name, -1, n, sizeof(n) - 1, nullptr, nullptr);
    std::cout << "[display] " << n << " was at " << current.dmPelsWidth << "x"
              << current.dmPelsHeight << " - restored native "
              << best.dmPelsWidth << "x" << best.dmPelsHeight
              << " @" << best.dmDisplayFrequency << "Hz" << std::endl;
    return true;
}

int CaptureManager::FindPhysicalDisplayIndex(UINT physicalOrdinal) {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return -1;

    int result = -1;
    UINT physicalSeen = 0;
    std::vector<std::wstring> seenNames;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; result < 0 && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        DXGI_ADAPTER_DESC1 ad{};
        const bool virtualAdapter = SUCCEEDED(adapter->GetDesc1(&ad)) &&
                                    AdapterIsVirtual(ad.Description);
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            output->GetDesc(&desc);
            output->Release();
            if (!desc.AttachedToDesktop) continue;
            if (std::find(seenNames.begin(), seenNames.end(), desc.DeviceName) != seenNames.end()) continue;
            seenNames.emplace_back(desc.DeviceName);

            const bool isVirtual = virtualAdapter || OutputIsVirtualMonitor(desc.DeviceName);
            if (!isVirtual && physicalSeen++ == physicalOrdinal) {
                result = int(seenNames.size()) - 1;
                break;
            }
        }
        adapter->Release();
    }
    factory->Release();
    return result;
}

bool CaptureManager::OutputExists(const WCHAR* targetName) {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return false;
    bool found = false;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; !found && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* out = nullptr;
        for (UINT o = 0; !found && adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC d{};
            out->GetDesc(&d);
            out->Release();
            if (d.AttachedToDesktop && wcscmp(d.DeviceName, targetName) == 0) found = true;
        }
        adapter->Release();
    }
    factory->Release();
    return found;
}

bool CaptureManager::OutputLost() const {
    if (m_DeskDupl || m_DeviceName.empty()) return false;
    return m_ModeChanged || !OutputExists(m_DeviceName.c_str());
}

std::vector<std::string> CaptureManager::DescribeOutputs() {
    std::vector<std::string> out;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return out;

    std::vector<std::wstring> seenNames;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        DXGI_ADAPTER_DESC1 ad{};
        const bool virtualAdapter = SUCCEEDED(adapter->GetDesc1(&ad)) &&
                                    AdapterIsVirtual(ad.Description);
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            output->GetDesc(&desc);
            output->Release();
            if (!desc.AttachedToDesktop) continue;
            if (std::find(seenNames.begin(), seenNames.end(), desc.DeviceName) != seenNames.end()) continue;
            seenNames.emplace_back(desc.DeviceName);

            const RECT& r = desc.DesktopCoordinates;
            char name[64]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, name, sizeof(name) - 1, nullptr, nullptr);
            const bool isVirtual = virtualAdapter || OutputIsVirtualMonitor(desc.DeviceName);
            char line[192]{};
            sprintf_s(line, "%s  %ldx%ld%s", name,
                      long(r.right - r.left), long(r.bottom - r.top),
                      isVirtual ? "  (virtual)" : "");
            out.emplace_back(line);
        }
        adapter->Release();
    }
    factory->Release();
    return out;
}

void CaptureManager::ListOutputs() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return;

    // Index globally and de-duplicate: on hybrid graphics the SAME monitor is
    // exposed by both adapters, and the index printed here must be the one
    // --display expects.
    std::vector<std::wstring> seenNames;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        DXGI_ADAPTER_DESC1 ad{};
        const bool virtualAdapter = SUCCEEDED(adapter->GetDesc1(&ad)) &&
                                    AdapterIsVirtual(ad.Description);
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            output->GetDesc(&desc);
            output->Release();
            if (!desc.AttachedToDesktop) continue;   // keep indices consistent with Initialize()
            if (std::find(seenNames.begin(), seenNames.end(), desc.DeviceName) != seenNames.end()) continue;
            seenNames.emplace_back(desc.DeviceName);

            const RECT& r = desc.DesktopCoordinates;
            char name[64]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, name, sizeof(name) - 1, nullptr, nullptr);
            char adapterName[128]{};
            WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, adapterName, sizeof(adapterName) - 1, nullptr, nullptr);
            std::cout << "  [display " << (seenNames.size() - 1) << "] " << name << "  "
                      << (r.right - r.left) << "x" << (r.bottom - r.top)
                      << " at (" << r.left << "," << r.top << ")"
                      << "  on \"" << adapterName << "\""
                      << ((virtualAdapter || OutputIsVirtualMonitor(desc.DeviceName))
                          ? "  <== virtual display" : "") << std::endl;
        }
        adapter->Release();
    }
    factory->Release();
}

bool CaptureManager::Initialize(UINT outputIndex) {
    HRESULT hr;
    m_OutputIndex = outputIndex;

    // 1. Find WHICH adapter owns the requested output, and bind the D3D device
    // to it. Passing nullptr here would take the system default adapter, which
    // on this Optimus laptop can be the Quadro while the desktop composites on
    // the Intel iGPU - DuplicateOutput then fails with "wrong GPU".
    IDXGIFactory1* factory = nullptr;
    hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory);
    if (FAILED(hr)) {
        std::cerr << "CreateDXGIFactory1 failed" << std::endl;
        return false;
    }

    // Resolve the requested global index to a monitor DEVICE NAME first.
    WCHAR targetName[32] = {};
    {
        std::vector<std::wstring> seenNames;
        IDXGIAdapter1* a1 = nullptr;
        for (UINT a = 0; !targetName[0] && factory->EnumAdapters1(a, &a1) != DXGI_ERROR_NOT_FOUND; ++a) {
            IDXGIOutput* out = nullptr;
            for (UINT o = 0; a1->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
                DXGI_OUTPUT_DESC d{};
                out->GetDesc(&d);
                out->Release();
                if (!d.AttachedToDesktop) continue;
                if (std::find(seenNames.begin(), seenNames.end(), d.DeviceName) != seenNames.end()) continue;
                seenNames.emplace_back(d.DeviceName);
                if (seenNames.size() - 1 == outputIndex) { wcscpy_s(targetName, d.DeviceName); break; }
            }
            a1->Release();
        }
    }
    factory->Release();
    if (!targetName[0]) {
        std::cerr << "Display index " << outputIndex << " not found (use --list-displays)" << std::endl;
        return false;
    }
    return OpenTarget(targetName);
}

bool CaptureManager::InitializeByName(const std::wstring& deviceName) {
    if (deviceName.empty()) return false;
    if (!OpenTarget(deviceName.c_str())) return false;
    m_OutputIndex = 0;   // index is meaningless after topology changes; name is authoritative
    return true;
}

// Shared body: targetName is the DXGI DeviceName ("\\.\DISPLAYn") of the
// monitor to capture.
bool CaptureManager::OpenTarget(const WCHAR* targetName) {
    HRESULT hr;
    IDXGIFactory1* factory = nullptr;
    hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory);
    if (FAILED(hr)) {
        std::cerr << "CreateDXGIFactory1 failed" << std::endl;
        return false;
    }

    // Grab the output object for the target monitor (any adapter that lists it).
    IDXGIOutput1* targetOutput = nullptr;
    UINT targetLocalIndex = 0;
    {
        IDXGIAdapter1* a1 = nullptr;
        for (UINT a = 0; !targetOutput && factory->EnumAdapters1(a, &a1) != DXGI_ERROR_NOT_FOUND; ++a) {
            IDXGIOutput* out = nullptr;
            for (UINT o = 0; !targetOutput && a1->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
                DXGI_OUTPUT_DESC d{};
                out->GetDesc(&d);
                if (wcscmp(d.DeviceName, targetName) == 0) {
                    out->QueryInterface(__uuidof(IDXGIOutput1), (void**)&targetOutput);
                    targetLocalIndex = o;
                }
                out->Release();
            }
            a1->Release();
        }
    }
    if (!targetOutput) {
        factory->Release();
        std::wcerr << L"Could not open output for display " << targetName << std::endl;
        return false;
    }

    // DXGI_ERROR_UNSUPPORTED means "this device's adapter does not composite the
    // desktop" - so try a device from each adapter in turn until one is accepted.
    IDXGIAdapter1* candidate = nullptr;
    for (UINT a = 0; !m_DeskDupl && factory->EnumAdapters1(a, &candidate) != DXGI_ERROR_NOT_FOUND; ++a) {
        DXGI_ADAPTER_DESC1 ad{};
        candidate->GetDesc1(&ad);
        char adapterName[128]{};
        WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, adapterName, sizeof(adapterName) - 1, nullptr, nullptr);
        if (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { candidate->Release(); continue; }

        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_0 };
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        hr = D3D11CreateDevice(candidate, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, fl, 1,
                               D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (FAILED(hr)) {
            std::cerr << "[capture] " << adapterName << ": device creation failed" << std::endl;
            candidate->Release();
            continue;
        }

        IDXGIOutputDuplication* dupl = nullptr;
        hr = targetOutput->DuplicateOutput(dev, &dupl);
        if (SUCCEEDED(hr) && dupl) {
            dupl->Release();   // CreateDuplication makes the real one
            m_Device = dev;
            m_DeviceContext = ctx;
            m_Adapter = candidate;          // reference transferred
            m_AdapterOutput = targetLocalIndex;
            m_Cursor.Init(m_Device, m_DeviceContext);
            ID3D11Multithread* mt = nullptr;
            if (SUCCEEDED(m_Device->QueryInterface(__uuidof(ID3D11Multithread), (void**)&mt))) {
                mt->SetMultithreadProtected(TRUE);
                mt->Release();
            }
            if (CreateDuplication()) {
                std::cout << "[capture] Duplicating via " << adapterName << std::endl;
                break;
            }
            m_Adapter = nullptr;
            m_Device = nullptr; m_DeviceContext = nullptr;
        } else {
            std::cerr << "[capture] " << adapterName << " cannot duplicate (0x"
                      << std::hex << hr << std::dec << "), trying next" << std::endl;
        }
        if (!m_DeskDupl) {
            if (ctx) ctx->Release();
            if (dev) dev->Release();
            candidate->Release();
        }
    }
    targetOutput->Release();
    factory->Release();

    if (!m_DeskDupl) {
        std::wcerr << L"No adapter could duplicate display " << targetName << std::endl;
        Cleanup();
        return false;
    }

    char devName[64]{};
    WideCharToMultiByte(CP_UTF8, 0, m_DeviceName.c_str(), -1, devName, sizeof(devName) - 1, nullptr, nullptr);
    std::cout << "[capture] Duplicating " << devName << " - "
              << m_Width << "x" << m_Height
              << " at (" << m_OriginX << "," << m_OriginY << ")" << std::endl;
    return true;
}

bool CaptureManager::CreateDuplication() {
    HRESULT hr;
    if (m_DeskDupl) { m_DeskDupl->Release(); m_DeskDupl = nullptr; }
    if (m_CopyTex) { m_CopyTex->Release(); m_CopyTex = nullptr; }

    // Use the adapter resolved in Initialize, and its LOCAL output index.
    if (!m_Adapter) return false;

    IDXGIOutput* dxgiOutput = nullptr;
    hr = m_Adapter->EnumOutputs(m_AdapterOutput, &dxgiOutput);
    if (FAILED(hr) || !dxgiOutput) {
        std::cerr << "Captured output no longer on its adapter "
                  << "(monitor detached, or topology changed)" << std::endl;
        return false;
    }

    // Remember where this monitor sits on the virtual desktop - pen injection
    // needs it, and it is non-zero for any non-primary display. Also remember
    // WHICH monitor this is: the device name survives topology changes that
    // renumber --display indices.
    DXGI_OUTPUT_DESC outDesc{};
    dxgiOutput->GetDesc(&outDesc);
    m_OriginX = outDesc.DesktopCoordinates.left;
    m_OriginY = outDesc.DesktopCoordinates.top;
    m_DeviceName = outDesc.DeviceName;
    m_Cursor.SetOutputOrigin(m_OriginX, m_OriginY);

    IDXGIOutput1* dxgiOutput1 = nullptr;
    hr = dxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&dxgiOutput1);
    dxgiOutput->Release();
    if (FAILED(hr) || !dxgiOutput1) {
        return false;
    }

    hr = dxgiOutput1->DuplicateOutput(m_Device, &m_DeskDupl);
    dxgiOutput1->Release();

    if (FAILED(hr)) {
        std::cerr << "DuplicateOutput failed: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }

    DXGI_OUTDUPL_DESC duplDesc{};
    m_DeskDupl->GetDesc(&duplDesc);
    m_Width = duplDesc.ModeDesc.Width;
    m_Height = duplDesc.ModeDesc.Height;

    // 4. Private BGRA copy target: the duplication surface must be released
    // quickly (ReleaseFrame) and may be overwritten by the next frame, so the
    // encoder always reads from this stable copy instead.
    D3D11_TEXTURE2D_DESC copyDesc{};
    copyDesc.Width = m_Width;
    copyDesc.Height = m_Height;
    copyDesc.MipLevels = 1;
    copyDesc.ArraySize = 1;
    copyDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    copyDesc.SampleDesc.Count = 1;
    copyDesc.Usage = D3D11_USAGE_DEFAULT;
    copyDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    hr = m_Device->CreateTexture2D(&copyDesc, nullptr, &m_CopyTex);
    if (FAILED(hr)) {
        std::cerr << "Failed to create capture copy texture" << std::endl;
        return false;
    }
    // Second target: the cursor is drawn here so the pristine copy stays clean
    // and a cursor-only move can be repainted without leaving a trail.
    hr = m_Device->CreateTexture2D(&copyDesc, nullptr, &m_ComposedTex);
    if (FAILED(hr)) {
        std::cerr << "Failed to create compose texture" << std::endl;
        return false;
    }

    return true;
}

ID3D11Texture2D* CaptureManager::AcquireLatestFrame(UINT timeoutMs) {
    if (!m_DeskDupl) return nullptr;

    m_LastAccumulatedFrames = 0;

    IDXGIResource* desktopResource = nullptr;
    DXGI_OUTDUPL_FRAME_INFO frameInfo;

    HRESULT hr = m_DeskDupl->AcquireNextFrame(timeoutMs, &frameInfo, &desktopResource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return nullptr; // no new frame
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        // Secure desktop and friends: recreate only the duplication - the
        // D3D device is shared with the encoder and must survive. But when
        // the output's MODE changed, recreating would acquire frames at the
        // new size into textures sized for the old one (CopyResource then
        // silently does nothing - measured as capture collapsing to ~0/s).
        // Drop the duplication and report the output lost so the owner runs
        // the full rebuild, which also restores the native mode.
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (!m_DeviceName.empty() &&
            EnumDisplaySettingsW(m_DeviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
            (dm.dmPelsWidth != m_Width || dm.dmPelsHeight != m_Height)) {
            std::cerr << "[capture] output mode changed to " << dm.dmPelsWidth
                      << "x" << dm.dmPelsHeight << " (was " << m_Width << "x"
                      << m_Height << ") - requesting full rebuild" << std::endl;
            m_DeskDupl->Release();
            m_DeskDupl = nullptr;
            m_ModeChanged = true;
            return nullptr;
        }
        std::cerr << "[capture] duplication access lost, recreating" << std::endl;
        CreateDuplication();
        return nullptr;
    }
    if (FAILED(hr)) {
        return nullptr;
    }

    ID3D11Texture2D* acquired = nullptr;
    hr = desktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&acquired);
    desktopResource->Release();

    if (SUCCEEDED(hr) && acquired) {
        m_LastAccumulatedFrames = frameInfo.AccumulatedFrames;
        // Copy BEFORE ReleaseFrame - afterwards the surface may be reused.
        m_DeviceContext->CopyResource(m_CopyTex, acquired);
        acquired->Release();
        m_DeskDupl->ReleaseFrame();
        m_HasFrame = true;
        m_Cursor.PollCursorChanged();   // keep the change detector in sync
        m_DeviceContext->CopyResource(m_ComposedTex, m_CopyTex);
        m_Cursor.Composite(m_ComposedTex);
        return m_ComposedTex;
    }

    m_DeskDupl->ReleaseFrame();
    return nullptr;
}

bool CaptureManager::RefreshCursorOnly() {
    if (!m_HasFrame || !m_Cursor.PollCursorChanged()) return false;
    // Restore the pristine desktop first, so the old cursor disappears instead
    // of leaving a trail, then draw the pointer at its new position.
    m_DeviceContext->CopyResource(m_ComposedTex, m_CopyTex);
    m_Cursor.Composite(m_ComposedTex);
    return true;
}

void CaptureManager::Cleanup() {
    m_ModeChanged = false;
    m_Cursor.Release();
    if (m_ComposedTex) { m_ComposedTex->Release(); m_ComposedTex = nullptr; }
    if (m_CopyTex) { m_CopyTex->Release(); m_CopyTex = nullptr; }
    if (m_Adapter) { m_Adapter->Release(); m_Adapter = nullptr; }
    if (m_DeskDupl) { m_DeskDupl->Release(); m_DeskDupl = nullptr; }
    if (m_DeviceContext) { m_DeviceContext->Release(); m_DeviceContext = nullptr; }
    if (m_Device) { m_Device->Release(); m_Device = nullptr; }
}

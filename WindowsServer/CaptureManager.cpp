#include "CaptureManager.h"
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

CaptureManager::CaptureManager() : m_Device(nullptr), m_DeviceContext(nullptr), m_DeskDupl(nullptr) {}

CaptureManager::~CaptureManager() {
    Cleanup();
}

void CaptureManager::ListOutputs() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return;

    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            output->GetDesc(&desc);
            const RECT& r = desc.DesktopCoordinates;
            char name[64]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, name, sizeof(name) - 1, nullptr, nullptr);
            std::cout << "  [display " << o << "] " << name << "  "
                      << (r.right - r.left) << "x" << (r.bottom - r.top)
                      << " at (" << r.left << "," << r.top << ")"
                      << (desc.AttachedToDesktop ? "" : " (detached)") << std::endl;
            output->Release();
        }
        adapter->Release();
    }
    factory->Release();
}

bool CaptureManager::Initialize(UINT outputIndex) {
    HRESULT hr;
    m_OutputIndex = outputIndex;

    // 1. Create D3D11 Device
    D3D_FEATURE_LEVEL featureLevels[] = { D3D_FEATURE_LEVEL_11_0 };
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, featureLevels, 1,
        D3D11_SDK_VERSION, &m_Device, nullptr, &m_DeviceContext);

    if (FAILED(hr)) {
        std::cerr << "Failed to create D3D11 device" << std::endl;
        return false;
    }
    m_Cursor.Init(m_Device, m_DeviceContext);

    // Media Foundation and the video processor touch the device from their own
    // threads; multithread protection is required for a shared device.
    ID3D11Multithread* multithread = nullptr;
    if (SUCCEEDED(m_Device->QueryInterface(__uuidof(ID3D11Multithread), (void**)&multithread))) {
        multithread->SetMultithreadProtected(TRUE);
        multithread->Release();
    }

    if (!CreateDuplication()) {
        Cleanup();
        return false;
    }

    std::cout << "[capture] Duplicating display " << m_OutputIndex << " - "
              << m_Width << "x" << m_Height
              << " at (" << m_OriginX << "," << m_OriginY << ")" << std::endl;
    return true;
}

bool CaptureManager::CreateDuplication() {
    HRESULT hr;
    if (m_DeskDupl) { m_DeskDupl->Release(); m_DeskDupl = nullptr; }
    if (m_CopyTex) { m_CopyTex->Release(); m_CopyTex = nullptr; }

    // Get DXGI Device (every step checked: EnumOutputs(0) legitimately fails
    // on headless/RDP sessions and must fall back gracefully, not crash)
    IDXGIDevice* dxgiDevice = nullptr;
    hr = m_Device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
    if (FAILED(hr) || !dxgiDevice) {
        return false;
    }

    IDXGIAdapter* dxgiAdapter = nullptr;
    hr = dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&dxgiAdapter);
    dxgiDevice->Release();
    if (FAILED(hr) || !dxgiAdapter) {
        return false;
    }

    IDXGIOutput* dxgiOutput = nullptr;
    hr = dxgiAdapter->EnumOutputs(m_OutputIndex, &dxgiOutput);
    dxgiAdapter->Release();
    if (FAILED(hr) || !dxgiOutput) {
        std::cerr << "Display index " << m_OutputIndex
                  << " not available (headless/RDP, or wrong --display index)" << std::endl;
        return false;
    }

    // Remember where this monitor sits on the virtual desktop - pen injection
    // needs it, and it is non-zero for any non-primary display.
    DXGI_OUTPUT_DESC outDesc{};
    dxgiOutput->GetDesc(&outDesc);
    m_OriginX = outDesc.DesktopCoordinates.left;
    m_OriginY = outDesc.DesktopCoordinates.top;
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
        std::cerr << "Failed to duplicate output. Is running on proper GPU?" << std::endl;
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

    IDXGIResource* desktopResource = nullptr;
    DXGI_OUTDUPL_FRAME_INFO frameInfo;

    HRESULT hr = m_DeskDupl->AcquireNextFrame(timeoutMs, &frameInfo, &desktopResource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return nullptr; // no new frame
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        // Mode change / secure desktop: recreate only the duplication - the
        // D3D device is shared with the encoder and must survive.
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
    m_Cursor.Release();
    if (m_ComposedTex) { m_ComposedTex->Release(); m_ComposedTex = nullptr; }
    if (m_CopyTex) { m_CopyTex->Release(); m_CopyTex = nullptr; }
    if (m_DeskDupl) { m_DeskDupl->Release(); m_DeskDupl = nullptr; }
    if (m_DeviceContext) { m_DeviceContext->Release(); m_DeviceContext = nullptr; }
    if (m_Device) { m_Device->Release(); m_Device = nullptr; }
}

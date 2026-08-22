#include "CaptureManager.h"
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

CaptureManager::CaptureManager() : m_Device(nullptr), m_DeviceContext(nullptr), m_DeskDupl(nullptr) {}

CaptureManager::~CaptureManager() {
    Cleanup();
}

bool CaptureManager::Initialize() {
    HRESULT hr;

    // 1. Create D3D11 Device
    D3D_FEATURE_LEVEL featureLevels[] = { D3D_FEATURE_LEVEL_11_0 };
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, featureLevels, 1,
        D3D11_SDK_VERSION, &m_Device, nullptr, &m_DeviceContext);

    if (FAILED(hr)) {
        std::cerr << "Failed to create D3D11 device" << std::endl;
        return false;
    }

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

    std::cout << "[capture] Desktop duplication at " << m_Width << "x" << m_Height << std::endl;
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
    hr = dxgiAdapter->EnumOutputs(0, &dxgiOutput);
    dxgiAdapter->Release();
    if (FAILED(hr) || !dxgiOutput) {
        std::cerr << "No active display output (headless/RDP session?)" << std::endl;
        return false;
    }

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
        return m_CopyTex;
    }

    m_DeskDupl->ReleaseFrame();
    return nullptr;
}

void CaptureManager::Cleanup() {
    if (m_CopyTex) { m_CopyTex->Release(); m_CopyTex = nullptr; }
    if (m_DeskDupl) { m_DeskDupl->Release(); m_DeskDupl = nullptr; }
    if (m_DeviceContext) { m_DeviceContext->Release(); m_DeviceContext = nullptr; }
    if (m_Device) { m_Device->Release(); m_Device = nullptr; }
}

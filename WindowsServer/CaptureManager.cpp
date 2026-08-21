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
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, featureLevels, 1,
        D3D11_SDK_VERSION, &m_Device, nullptr, &m_DeviceContext);
    
    if (FAILED(hr)) {
        std::cerr << "Failed to create D3D11 device" << std::endl;
        return false;
    }

    // 2. Get DXGI Device
    IDXGIDevice* dxgiDevice = nullptr;
    hr = m_Device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
    
    IDXGIAdapter* dxgiAdapter = nullptr;
    dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&dxgiAdapter);

    IDXGIOutput* dxgiOutput = nullptr;
    dxgiAdapter->EnumOutputs(0, &dxgiOutput);

    IDXGIOutput1* dxgiOutput1 = nullptr;
    dxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&dxgiOutput1);

    // 3. Duplicate Output
    hr = dxgiOutput1->DuplicateOutput(m_Device, &m_DeskDupl);

    dxgiOutput1->Release();
    dxgiOutput->Release();
    dxgiAdapter->Release();
    dxgiDevice->Release();

    if (FAILED(hr)) {
        std::cerr << "Failed to duplicate output. Is running on proper GPU?" << std::endl;
        return false;
    }

    return true;
}

bool CaptureManager::CaptureFrame(ID3D11Texture2D** ppFrame) {
    if (!m_DeskDupl) return false;

    IDXGIResource* desktopResource = nullptr;
    DXGI_OUTDUPL_FRAME_INFO frameInfo;
    
    HRESULT hr = m_DeskDupl->AcquireNextFrame(500, &frameInfo, &desktopResource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return true; // No new frame yet
    }
    if (FAILED(hr)) {
        return false;
    }

    hr = desktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)ppFrame);
    
    desktopResource->Release();
    m_DeskDupl->ReleaseFrame();

    return SUCCEEDED(hr);
}

void CaptureManager::Cleanup() {
    if (m_DeskDupl) m_DeskDupl->Release();
    if (m_DeviceContext) m_DeviceContext->Release();
    if (m_Device) m_Device->Release();
    
    m_DeskDupl = nullptr;
    m_DeviceContext = nullptr;
    m_Device = nullptr;
}

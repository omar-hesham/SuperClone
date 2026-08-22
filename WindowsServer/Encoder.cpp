#include "Encoder.h"
#include <iostream>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

Encoder::Encoder() : m_pEncoder(nullptr), m_pDeviceManager(nullptr), m_ResetToken(0), m_Width(0), m_Height(0), m_Fps(60), m_FrameCount(0) {
    m_MFStarted = SUCCEEDED(MFStartup(MF_VERSION));
}

Encoder::~Encoder() {
    Cleanup();
    if (m_MFStarted) MFShutdown();
}

bool Encoder::Initialize(ID3D11Device* pDevice, UINT width, UINT height, UINT fps) {
    m_Width = width;
    m_Height = height;
    m_Fps = fps;
    
    HRESULT hr = MFCreateDXGIDeviceManager(&m_ResetToken, &m_pDeviceManager);
    if (FAILED(hr)) return false;

    hr = m_pDeviceManager->ResetDevice(pDevice, m_ResetToken);
    if (FAILED(hr)) return false;

    // TODO: Create H.264 Encoder MFT (IMFTransform)
    // hr = CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_pEncoder));
    // Set Input/Output Types (NV12/ARGB to H.264)
    // Process messages (MFT_MESSAGE_COMMAND_FLUSH, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING)
    
    std::cout << "Encoder Initialized (Stub) for " << width << "x" << height << " at " << fps << "fps." << std::endl;
    return true;
}

bool Encoder::EncodeFrame(ID3D11Texture2D* pTexture, std::vector<uint8_t>& outEncodedData) {
    if (!m_pEncoder) {
        // Fallback or uninitialized state (Stub behavior)
        outEncodedData.clear();
        return false;
    }

    // TODO: 
    // 1. Create IMFSample from ID3D11Texture2D
    // 2. Pass to m_pEncoder->ProcessInput
    // 3. Retrieve encoded NAL units via m_pEncoder->ProcessOutput
    // 4. Append to outEncodedData

    m_FrameCount++;
    return true;
}

void Encoder::Cleanup() {
    if (m_pEncoder) {
        m_pEncoder->Release();
        m_pEncoder = nullptr;
    }
    if (m_pDeviceManager) {
        m_pDeviceManager->Release();
        m_pDeviceManager = nullptr;
    }
}

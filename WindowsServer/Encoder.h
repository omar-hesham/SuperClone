#pragma once
#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <vector>

class Encoder {
public:
    Encoder();
    ~Encoder();

    bool Initialize(ID3D11Device* pDevice, UINT width, UINT height, UINT fps);
    bool EncodeFrame(ID3D11Texture2D* pTexture, std::vector<uint8_t>& outEncodedData);
    void Cleanup();

private:
    IMFTransform* m_pEncoder;
    IMFDXGIDeviceManager* m_pDeviceManager;
    UINT m_ResetToken;
    UINT m_Width;
    UINT m_Height;
    UINT m_Fps;
    UINT64 m_FrameCount;
    bool m_MFStarted = false;
};

#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <iostream>

class CaptureManager {
public:
    CaptureManager();
    ~CaptureManager();

    bool Initialize();
    bool CaptureFrame(ID3D11Texture2D** ppFrame);
    void Cleanup();

    ID3D11Device* GetDevice() const { return m_Device; }

private:
    ID3D11Device* m_Device;
    ID3D11DeviceContext* m_DeviceContext;
    IDXGIOutputDuplication* m_DeskDupl;
};

#pragma once

#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>

namespace superclone {

class ReverseVideoReceiver {
public:
    using FrameCallback = std::function<bool(ID3D11Texture2D*, UINT subresource,
                                              UINT width, UINT height)>;

    ReverseVideoReceiver() = default;
    ~ReverseVideoReceiver();

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, FrameCallback callback);
    bool FeedAccessUnit(const uint8_t* data, size_t len, bool configAndIdr, uint32_t sequence);
    void Pump();
    void Flush();
    void Cleanup();

    uint64_t DecoderErrors() const { return m_Errors.load(); }
    uint64_t DecodedFrames() const { return m_Decoded.load(); }

private:
    bool CreateDecoder();
    bool CreateSoftwareDecoder();
    bool ConfigureDecoder();
    bool ConfigureInput();
    bool RenegotiateOutputType();
    bool WaitForInputCredit(DWORD timeoutMs);
    void PumpAsyncEvents(DWORD waitMs);
    void DrainOutput();
    bool DeliverSample(IMFSample* sample);
    bool UploadCpuNv12(IMFMediaBuffer* buffer);
    void RestartStream();
    void DecoderError(const char* operation, HRESULT hr);

    ID3D11Device* m_Device = nullptr;             // not owned
    ID3D11DeviceContext* m_Context = nullptr;     // not owned
    FrameCallback m_OnFrame;
    IMFTransform* m_Decoder = nullptr;
    // Same MF contract as the encoder: the decoder is shut down through the
    // activate that created it, or its session leaks per reverse connection.
    IMFActivate* m_DecoderActivate = nullptr;
    IMFMediaEventGenerator* m_EventGenerator = nullptr;
    IMFDXGIDeviceManager* m_DeviceManager = nullptr;
    UINT m_DeviceResetToken = 0;
    ID3D11Texture2D* m_UploadNv12 = nullptr;
    UINT m_Width = 0;
    UINT m_Height = 0;
    bool m_MfStarted = false;
    bool m_HardwareDecoder = false;
    bool m_Async = false;
    bool m_HaveOutputType = false;
    bool m_HaveConfig = false;
    // Sample times are measured from the first access unit of the stream, so the
    // timeline reflects real arrival rather than an assumed frame rate.
    bool m_HaveFirstArrival = false;
    std::chrono::steady_clock::time_point m_FirstArrival{};
    int m_InputCredits = 0;
    std::atomic<uint64_t> m_Errors{ 0 };
    std::atomic<uint64_t> m_Decoded{ 0 };
};

} // namespace superclone

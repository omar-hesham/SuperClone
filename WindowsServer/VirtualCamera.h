#pragma once

#include <d3d11.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace superclone {

// Publishes the tablet's stream to Windows as a normal camera, so Zoom, OBS and
// anything else that lists capture devices can select it.
//
// The device itself is softcam, a DirectShow source filter: the filter is
// already registered on this machine and reads frames from shared memory, and
// this class is the writing end. We load its DLL at run time rather than link
// against it, because the whole feature is optional - a PC without softcam
// registered still mirrors and still controls the tablet, it just cannot offer
// the picture to other applications.
//
// One caveat worth knowing before relying on it: a DirectShow-only device is
// invisible to applications that enumerate through Media Foundation, and
// Chromium only falls back to DirectShow when Media Foundation finds no camera
// at all. With a real webcam attached, Chrome is expected not to list this.
// Zoom and OBS enumerate DirectShow directly and should.
class VirtualCamera {
public:
    ~VirtualCamera();

    // Loads softcam and creates the device. False means the feature is
    // unavailable (DLL missing, or the camera could not be created) - the
    // caller carries on without it.
    bool Start(UINT width, UINT height, double fps);
    void Stop();

    // True once a consumer has opened the camera. Frames written before that
    // go nowhere, which is fine and costs almost nothing.
    bool HasConsumer() const;

    // Publishes one frame. Expects the BGRA texture the renderer already
    // produced; the conversion to the bottom-up RGB24 softcam wants happens
    // here so no other stage has to know about it.
    bool Publish(ID3D11DeviceContext* context, ID3D11Texture2D* stagingBgra);

    // Where the DLL was found, for the log. Empty when it was not.
    const std::wstring& ModulePath() const { return m_ModulePath; }

private:
    bool LoadModule();
    // Drops the camera and keeps the module: Start() is a per-frame caller.
    void ReleaseCamera();

    using ScCamera = void*;
    using PfnCreate  = ScCamera (*)(int, int, float);
    using PfnDelete  = void (*)(ScCamera);
    using PfnSend    = void (*)(ScCamera, const void*);
    using PfnIsConn  = bool (*)(ScCamera);

    HMODULE   m_Module = nullptr;
    ScCamera  m_Camera = nullptr;
    PfnCreate m_Create = nullptr;
    PfnDelete m_Delete = nullptr;
    PfnSend   m_Send = nullptr;
    PfnIsConn m_IsConnected = nullptr;

    UINT m_Width = 0;
    UINT m_Height = 0;
    // Start() runs per frame, so the "not installed" notice is said once.
    bool m_ReportedMissing = false;
    // Size whose creation already failed, so it is not retried every frame.
    std::pair<UINT, UINT> m_CreateFailedAt{ 0, 0 };
    std::wstring m_ModulePath;
    std::vector<uint8_t> m_Rgb;   // reused every frame; no per-frame allocation
};

} // namespace superclone

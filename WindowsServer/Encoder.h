#pragma once
#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <vector>
#include <mutex>
#include <deque>
#include <utility>
#include <cstdint>

// Hardware H.264 encoder (async MFT, e.g. NVENC) fed from BGRA desktop
// textures. Internally converts BGRA -> NV12 with the D3D11 video processor.
// Output is an Annex-B access unit per frame; keyframes carry SPS/PPS
// (prepended from the cached sequence header when the MFT omits them).
class Encoder {
public:
    Encoder();
    ~Encoder();

    // Which hardware encoder to bind. Auto takes the first that activates.
    // Omar's Quadro is known to crash under some workloads, so QSV must stay
    // reachable with a single flag while sensitive work is on screen.
    enum class Pref { Auto, QuickSync, Nvenc };
    // H.265 exists on this iGPU and goes unused. Selectable so the question
    // "would it be faster" can be answered by measuring instead of arguing.
    enum class Codec { H264, Hevc };
    static Codec s_Codec;

    // srcWidth/srcHeight are the captured desktop size; width/height are what
    // we actually ENCODE. Encoding smaller than we capture is free (the D3D11
    // video processor scales during the BGRA->NV12 blit) and is the difference
    // between a smooth third monitor and a slideshow on a Skylake iGPU.
    bool Initialize(ID3D11Device* pDevice, UINT srcWidth, UINT srcHeight,
                    UINT width, UINT height, UINT fps, UINT bitrateBps,
                    Pref pref = Pref::Auto);

    // Feeds one BGRA texture (must match Initialize dimensions). May return
    // true with empty output while a frame is still in the encoder pipeline.
    // outAuAgeMs, when non-null, receives the age in ms of the access unit
    // being returned (0 when none was returned) - measured from the moment
    // the MFT produced it to now.
    bool EncodeFrame(ID3D11Texture2D* pBgraTexture, bool forceKeyframe,
                     std::vector<uint8_t>& outAccessUnit, bool& outIsKeyframe,
                     ULONGLONG* outAuAgeMs = nullptr);

    void Cleanup();

    // Diagnostic: what encoders does this machine really have, and which of
    // them can actually be activated? Answers "are we using the fastest one".
    static void ListHardwareEncoders();

private:
    bool CreateVideoProcessor(ID3D11Device* pDevice);
    bool ConvertToNv12(ID3D11Texture2D* pBgraTexture, ID3D11Texture2D** ppNv12);
    // Pumps MFT events for up to timeoutMs: every HaveOutput is processed
    // IMMEDIATELY into m_Ready (QSV grants new NeedInput only after its output
    // is consumed), NeedInput events become credits. Returns when an input
    // credit exists (if waitForInputCredit) or the timeout expires.
    void PumpEvents(DWORD timeoutMs, bool waitForInputCredit);
    void OnAsyncEvent(DWORD type);      // called from an MF worker thread
    bool BeginEventListen();
    void HandleOutputEvent();
    void CacheSequenceHeader();

    IMFTransform* m_pEncoder = nullptr;
    // The activation object that created m_pEncoder. MF's contract: an object
    // created through IMFActivate::ActivateObject is shut down through that
    // same activate's ShutdownObject - releasing the MFT pointer alone leaves
    // the driver-side encode session (Quick Sync surface pools, tens of MB)
    // alive. This was the 60-90MB retained per pipeline rebuild.
    IMFActivate* m_pActivate = nullptr;
    IMFMediaEventGenerator* m_pEventGen = nullptr;
    struct ICodecAPI* m_CodecApi = nullptr;   // cached; re-querying per keyframe was waste

    // Event delivery. The MFT signals asynchronously, so waiting used to mean
    // GetEvent(NO_WAIT) + Sleep(1) in a loop - and Sleep(1) really sleeps 1-2ms,
    // burning that much off every frame even when the event lands immediately.
    // Now an async callback pushes event types here and sets m_EventSignal, so
    // the pump blocks in the kernel and wakes the moment the encoder speaks.
    class EventCallback;
    EventCallback* m_EventCallback = nullptr;
    HANDLE m_EventSignal = nullptr;
    std::mutex m_EventMutex;
    std::vector<DWORD> m_EventQueue;
    IMFDXGIDeviceManager* m_pDeviceManager = nullptr;
    UINT m_ResetToken = 0;

    ID3D11Device* m_pDevice = nullptr;               // not owned
    ID3D11DeviceContext* m_pContext = nullptr;
    ID3D11VideoDevice* m_pVideoDevice = nullptr;
    ID3D11VideoContext* m_pVideoContext = nullptr;
    ID3D11VideoProcessor* m_pVideoProcessor = nullptr;
    ID3D11VideoProcessorEnumerator* m_pVpEnum = nullptr;

    static constexpr int NV12_POOL = 3;
    ID3D11Texture2D* m_Nv12Pool[NV12_POOL] = {};
    ID3D11VideoProcessorOutputView* m_Nv12Views[NV12_POOL] = {};
    int m_PoolIndex = 0;

    UINT m_Width = 0;      // encoded size
    UINT m_Height = 0;
    UINT m_SrcWidth = 0;   // captured size fed to the video processor
    UINT m_SrcHeight = 0;
    UINT m_Fps = 60;
    LONGLONG m_NextTimestamp = 0;    // 100ns units
    int m_NeedInputCredits = 0;      // pending METransformNeedInput events
    struct ReadyAu {
        std::vector<uint8_t> data;
        bool keyframe = false;
        ULONGLONG readyTick = 0;
    };
    std::deque<ReadyAu> m_Ready;
    bool m_ForceIdrNext = false;     // backlog recovery: next input must be an IDR
    std::vector<uint8_t> m_SequenceHeader;
    bool m_MFStarted = false;
    bool m_Streaming = false;
};

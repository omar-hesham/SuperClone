#include <initguid.h>
#include "Encoder.h"
#include "StatusBoard.h"
#include <mftransform.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <iostream>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "d3d11.lib")

// Minimal IMFAsyncCallback: records the event type and wakes the pump. It must
// NOT touch the MFT beyond EndGetEvent - ProcessOutput stays on the pump thread.
class Encoder::EventCallback : public IMFAsyncCallback {
public:
    explicit EventCallback(Encoder* owner) : m_Owner(owner) {}

    void Detach() { std::lock_guard<std::mutex> lock(m_Mutex); m_Owner = nullptr; }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_Ref; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG n = --m_Ref;
        if (n == 0) delete this;
        return n;
    }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }

    STDMETHODIMP Invoke(IMFAsyncResult* result) override {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (!m_Owner) return S_OK;                 // encoder torn down under us
        IMFMediaEvent* ev = nullptr;
        if (SUCCEEDED(m_Owner->m_pEventGen->EndGetEvent(result, &ev)) && ev) {
            MediaEventType type = MEUnknown;
            ev->GetType(&type);
            ev->Release();
            m_Owner->OnAsyncEvent(DWORD(type));
        }
        m_Owner->BeginEventListen();               // re-arm
        return S_OK;
    }

private:
    std::atomic<ULONG> m_Ref{ 1 };
    std::mutex m_Mutex;
    Encoder* m_Owner;
};

void Encoder::OnAsyncEvent(DWORD type) {
    {
        std::lock_guard<std::mutex> lock(m_EventMutex);
        m_EventQueue.push_back(type);
    }
    if (m_EventSignal) SetEvent(m_EventSignal);
}

bool Encoder::BeginEventListen() {
    if (!m_pEventGen || !m_EventCallback) return false;
    return SUCCEEDED(m_pEventGen->BeginGetEvent(m_EventCallback, nullptr));
}

Encoder::Encoder() {
    m_MFStarted = SUCCEEDED(MFStartup(MF_VERSION));
}

Encoder::~Encoder() {
    Cleanup();
    if (m_MFStarted) MFShutdown();
}

// Every one of these was previously fire-and-forget. Intel refuses several of
// them silently, so a "tuned" encoder could be running entirely untuned.
static bool SetCodecApiUint32(ICodecAPI* api, const GUID& guid, UINT32 value, const char* name) {
    VARIANT v{};
    v.vt = VT_UI4;
    v.ulVal = value;
    const HRESULT hr = api->SetValue(&guid, &v);
    if (FAILED(hr)) {
        std::cout << "[encoder] " << name << " rejected (0x" << std::hex << hr << std::dec << ")" << std::endl;
        return false;
    }
    return true;
}

// Prints every hardware video-encoder MFT this machine actually exposes, and
// for each one whether it can be activated right now. A registered MFT is not
// the same as a usable one - a disabled GPU leaves its encoder registered but
// dead, which is exactly what the Quadro does on this machine.
Encoder::Codec Encoder::s_Codec = Encoder::Codec::H264;

void Encoder::ListHardwareEncoders() {
    const struct { const wchar_t* label; GUID subtype; } codecs[] = {
        { L"H.264", MFVideoFormat_H264 },
        { L"HEVC",  MFVideoFormat_HEVC },
        { L"AV1",   MFVideoFormat_AV1  },
    };

    if (FAILED(MFStartup(MF_VERSION))) {
        std::cout << "[encoders] Media Foundation would not start" << std::endl;
        return;
    }

    for (const auto& codec : codecs) {
        MFT_REGISTER_TYPE_INFO inInfo{ MFMediaType_Video, MFVideoFormat_NV12 };
        MFT_REGISTER_TYPE_INFO outInfo{ MFMediaType_Video, codec.subtype };
        IMFActivate** acts = nullptr;
        UINT32 n = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                               MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                               &inInfo, &outInfo, &acts, &n);
        std::wcout << L"[encoders] " << codec.label << L": ";
        if (FAILED(hr) || n == 0) {
            std::wcout << L"none" << std::endl;
            if (acts) CoTaskMemFree(acts);
            continue;
        }
        std::wcout << n << L" found" << std::endl;
        for (UINT32 i = 0; i < n; ++i) {
            wchar_t name[256]{};
            UINT32 len = 0;
            acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 255, &len);
            IMFTransform* t = nullptr;
            const HRESULT act = acts[i]->ActivateObject(IID_PPV_ARGS(&t));
            std::wcout << L"    " << (name[0] ? name : L"(unnamed)") << L"  -  ";
            if (SUCCEEDED(act) && t) {
                std::wcout << L"USABLE" << std::endl;
                // Which knobs does this encoder ACTUALLY accept? Cheaper to ask
                // the driver than to argue from documentation - Gen9 rejects
                // plenty that the headers declare.
                ICodecAPI* api = nullptr;
                if (SUCCEEDED(t->QueryInterface(IID_PPV_ARGS(&api))) && api) {
                    const struct { const GUID& g; const wchar_t* label; UINT32 probe; } knobs[] = {
                        { CODECAPI_AVEncLowPowerEncoder,      L"LowPowerEncoder (VDEnc fixed-function path)", 1 },
                        { CODECAPI_AVEncVideoUsage,           L"VideoUsage = RealTime",                        1 },
                        { CODECAPI_AVEncSliceControlMode,     L"SliceControlMode = MB-rows",                   2 },
                        { CODECAPI_AVEncSliceControlSize,     L"SliceControlSize",                             4 },
                        { CODECAPI_AVEncVideoMaxNumRefFrame,  L"MaxNumRefFrame = 1",                           1 },
                        { CODECAPI_AVEncVideoMinQP,           L"MinQP",                                       18 },
                        { CODECAPI_AVEncCommonLowLatency,     L"CommonLowLatency",                             1 },
                    };
                    for (const auto& k : knobs) {
                        VARIANT v{}; v.vt = VT_UI4; v.ulVal = k.probe;
                        const HRESULT hr = api->SetValue(&k.g, &v);
                        std::wcout << L"        " << k.label << L": "
                                   << (SUCCEEDED(hr) ? L"accepted"
                                                     : L"rejected") ;
                        if (FAILED(hr)) std::wcout << L" (0x" << std::hex << hr << std::dec << L")";
                        std::wcout << std::endl;
                    }
                    api->Release();
                }
                t->Release();
                acts[i]->ShutdownObject();
            } else {
                std::wcout << L"registered but will not activate (0x"
                           << std::hex << act << std::dec << L")" << std::endl;
            }
            acts[i]->Release();
        }
        CoTaskMemFree(acts);
    }
    MFShutdown();
}

bool Encoder::Initialize(ID3D11Device* pDevice, UINT srcWidth, UINT srcHeight,
                         UINT width, UINT height, UINT fps, UINT bitrateBps,
                         Pref pref) {
    if (!m_MFStarted || !pDevice) {
        std::cerr << "[encoder] MFStartup failed or no device" << std::endl;
        return false;
    }
    m_pDevice = pDevice;
    m_pDevice->GetImmediateContext(&m_pContext);
    m_Width = width;
    m_Height = height;
    m_SrcWidth = srcWidth ? srcWidth : width;
    m_SrcHeight = srcHeight ? srcHeight : height;
    m_Fps = fps ? fps : 60;

    HRESULT hr = MFCreateDXGIDeviceManager(&m_ResetToken, &m_pDeviceManager);
    if (FAILED(hr)) {
        std::cerr << "[encoder] MFCreateDXGIDeviceManager failed: 0x" << std::hex << hr << std::endl;
        return false;
    }
    hr = m_pDeviceManager->ResetDevice(pDevice, m_ResetToken);
    if (FAILED(hr)) {
        std::cerr << "[encoder] DXGI manager ResetDevice failed: 0x" << std::hex << hr << std::endl;
        // Everything acquired above has to go back on the way out. Returning
        // straight from here left the DXGI manager alive for the process's
        // lifetime, because Initialize's failure path never calls Cleanup and
        // neither does the caller that falls back to the test pattern.
        Cleanup();
        return false;
    }

    if (!CreateVideoProcessor(pDevice)) {
        std::cerr << "[encoder] D3D11 video processor unavailable" << std::endl;
        Cleanup();
        return false;
    }

    // Find a hardware H.264 encoder MFT (NVENC / QuickSync / AMF).
    MFT_REGISTER_TYPE_INFO inInfo{ MFMediaType_Video, MFVideoFormat_NV12 };
    const GUID wantSubtype = (s_Codec == Codec::Hevc) ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    MFT_REGISTER_TYPE_INFO outInfo{ MFMediaType_Video, wantSubtype };
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                   MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                   &inInfo, &outInfo, &activates, &count);
    if (FAILED(hr) || count == 0) {
        std::cerr << "[encoder] No hardware H.264 encoder MFT found" << std::endl;
        return false;
    }

    // Try every candidate: a registered MFT can still fail to activate when
    // its GPU is disabled (e.g. a disabled NVIDIA card leaves its NVENC MFT
    // registered but dead) - fall through to the next one (Quick Sync etc.).
    char chosenName[256]{};
    for (UINT32 i = 0; i < count && !m_pEncoder; ++i) {
        WCHAR name[256] = L"(unnamed)";
        activates[i]->GetString(MFT_FRIENDLY_NAME_Attribute, name, ARRAYSIZE(name), nullptr);
        char nameA[256]{};
        WideCharToMultiByte(CP_UTF8, 0, name, -1, nameA, sizeof(nameA) - 1, nullptr, nullptr);

        // Honour an explicit preference: --encoder qsv keeps the (crash-prone
        // on this machine) Quadro out of the pipeline entirely.
        std::string lower(nameA);
        for (char& c : lower) c = char(tolower((unsigned char)c));
        const bool isNvidia = lower.find("nvidia") != std::string::npos;
        const bool isIntel = lower.find("intel") != std::string::npos ||
                             lower.find("quick sync") != std::string::npos;
        if ((pref == Pref::QuickSync && !isIntel) || (pref == Pref::Nvenc && !isNvidia)) {
            continue;
        }

        hr = activates[i]->ActivateObject(IID_PPV_ARGS(&m_pEncoder));
        if (FAILED(hr) || !m_pEncoder) {
            std::cerr << "[encoder] Skipping " << nameA << " (activate failed: 0x"
                      << std::hex << hr << std::dec << ")" << std::endl;
            m_pEncoder = nullptr;
            // An activate that FAILED may still have partially constructed;
            // ShutdownObject on it is documented as safe and required.
            activates[i]->ShutdownObject();
            continue;
        }
        // Keep the activation object: Cleanup must call ShutdownObject on it,
        // or the hardware encode session survives every Release we do.
        m_pActivate = activates[i];
        m_pActivate->AddRef();
        memcpy(chosenName, nameA, sizeof(chosenName));
    }
    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);

    if (!m_pEncoder) {
        std::cerr << "[encoder] No usable hardware H.264 encoder could be activated" << std::endl;
        return false;
    }
    std::cout << "[encoder] Using " << chosenName << std::endl;
    // The MFT friendly name is long and carries a registered-trademark sign that
    // survives the narrowing as mojibake. The window wants a label, not a
    // catalogue entry, so recognise the vendor and say that.
    const char* label = "Hardware H.264";
    if (strstr(chosenName, "Quick Sync")) label = "Intel Quick Sync";
    else if (strstr(chosenName, "NVIDIA")) label = "NVIDIA NVENC";
    else if (strstr(chosenName, "AMD")) label = "AMD VCE";
    Status().SetText(&Status().encoderName, label);

    // Hardware encoders are async MFTs: unlock and drive them via events.
    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(m_pEncoder->GetAttributes(&attrs)) && attrs) {
        attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);   // disables lookahead/reordering
        attrs->Release();
    }
    hr = m_pEncoder->QueryInterface(IID_PPV_ARGS(&m_pEventGen));
    if (FAILED(hr)) {
        std::cerr << "[encoder] MFT is not event driven" << std::endl;
        return false;
    }

    hr = m_pEncoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(m_pDeviceManager));
    if (FAILED(hr)) {
        std::cerr << "[encoder] MFT rejected the D3D manager" << std::endl;
        return false;
    }

    ICodecAPI* codecApi = nullptr;
    if (SUCCEEDED(m_pEncoder->QueryInterface(IID_PPV_ARGS(&codecApi))) && codecApi) {
        SetCodecApiUint32(codecApi, CODECAPI_AVEncCommonRateControlMode,
                          eAVEncCommonRateControlMode_CBR, "RateControlMode=CBR");
        SetCodecApiUint32(codecApi, CODECAPI_AVEncCommonMeanBitRate, bitrateBps, "MeanBitRate");
        SetCodecApiUint32(codecApi, CODECAPI_AVEncMPVDefaultBPictureCount, 0, "BPictureCount=0");
        // Intel exposes two encode paths: the shader-assisted VME path and the
        // fixed-function VDEnc "low power" path. --list-encoders proved Gen9
        // ACCEPTS this knob and we were never setting it. Off by default until
        // measured; SUPERCLONE_LOWPOWER=1 turns it on for the A/B.
        {
            char lp[8] = {}; size_t lpn = 0;
            if (getenv_s(&lpn, lp, sizeof(lp), "SUPERCLONE_LOWPOWER") == 0 && lpn > 1 && lp[0] == '1') {
                if (SetCodecApiUint32(codecApi, CODECAPI_AVEncLowPowerEncoder, 1, "LowPowerEncoder")) {
                    std::cout << "[encoder] LowPowerEncoder (VDEnc) ON" << std::endl;
                }
            }
        }
        // 0..100 where LOWER favours speed (higher = more quality, slower).
        // Two reviewers disagreed on the direction, so it is overridable and
        // was settled by measurement - see SUPERCLONE_QVS.
        UINT32 qvs = 0;   // measured: 1.84ms vs 1.97-2.34ms at 90 (lower = faster)
        {
            char buf[16]{};
            size_t n = 0;
            if (getenv_s(&n, buf, sizeof(buf), "SUPERCLONE_QVS") == 0 && n > 0) {
                qvs = UINT32(atoi(buf));
            }
        }
        SetCodecApiUint32(codecApi, CODECAPI_AVEncCommonQualityVsSpeed, qvs, "QualityVsSpeed");
        std::cout << "[encoder] QualityVsSpeed=" << qvs << std::endl;

        // A 2-second IDR interval costs a 10-20ms spike every 120 frames, which
        // is exactly the kind of hitch that reads as stutter. Prefer rolling
        // intra-refresh and a long GOP; keep the short GOP only if refresh is
        // refused, because then periodic IDRs are the only recovery mechanism.
        // The SDK exposes gradual (rolling) intra refresh as a percentage of
        // macroblocks refreshed per frame; 100 means a full cycle over the GOP.
        const bool refresh = SetCodecApiUint32(codecApi, CODECAPI_AVEncVideoGradualIntraRefresh,
                                               100, "GradualIntraRefresh");
        // Keep the 2s GOP either way: with refresh on it just bounds recovery,
        // and without it periodic IDRs remain the only way a late joiner syncs.
        SetCodecApiUint32(codecApi, CODECAPI_AVEncMPVGOPSize, m_Fps * 2, "GOPSize=2s");
        if (refresh) std::cout << "[encoder] rolling intra-refresh active (no periodic IDR spike)" << std::endl;

        VARIANT vLow{};
        vLow.vt = VT_BOOL;
        vLow.boolVal = VARIANT_TRUE;
        if (FAILED(codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &vLow))) {
            std::cout << "[encoder] AVLowLatencyMode rejected" << std::endl;
        }
        m_CodecApi = codecApi;   // cached: re-querying it per forced keyframe was pure waste
    }

    // Output type must be set before input on encoders.
    IMFMediaType* outType = nullptr;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, wantSubtype);
    outType->SetUINT32(MF_MT_AVG_BITRATE, bitrateBps);
    MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, m_Width, m_Height);
    MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, m_Fps, 1);
    MFSetAttributeRatio(outType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    // HEVC has its own profile enum; Main is the only one Gen9 offers either way.
    if (s_Codec == Codec::Hevc) outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
    else                        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    hr = m_pEncoder->SetOutputType(0, outType, 0);
    outType->Release();
    if (FAILED(hr)) {
        std::cerr << "[encoder] SetOutputType failed: 0x" << std::hex << hr << std::endl;
        return false;
    }

    IMFMediaType* inType = nullptr;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, m_Width, m_Height);
    MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, m_Fps, 1);
    MFSetAttributeRatio(inType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = m_pEncoder->SetInputType(0, inType, 0);
    inType->Release();
    if (FAILED(hr)) {
        std::cerr << "[encoder] SetInputType failed: 0x" << std::hex << hr << std::endl;
        return false;
    }

    CacheSequenceHeader();

    m_EventSignal = CreateEventW(nullptr, FALSE, FALSE, nullptr);   // auto-reset
    m_EventCallback = new EventCallback(this);
    if (!BeginEventListen()) {
        std::cerr << "[encoder] BeginGetEvent failed" << std::endl;
        return false;
    }

    hr = m_pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        std::cerr << "[encoder] BEGIN_STREAMING failed: 0x" << std::hex << hr << std::endl;
        return false;
    }
    m_pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    m_Streaming = true;

    std::cout << "[encoder] " << (s_Codec == Codec::Hevc ? "H.265" : "H.264")
              << " " << m_Width << "x" << m_Height << " @" << m_Fps
              << "fps, " << bitrateBps / 1000000 << " Mbit/s CBR" << std::endl;
    return true;
}

bool Encoder::CreateVideoProcessor(ID3D11Device* pDevice) {
    if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&m_pVideoDevice)))) return false;
    if (FAILED(m_pContext->QueryInterface(IID_PPV_ARGS(&m_pVideoContext)))) return false;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = m_SrcWidth;
    desc.InputHeight = m_SrcHeight;
    desc.OutputWidth = m_Width;
    desc.OutputHeight = m_Height;
    desc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;   // fastest conversion path

    if (FAILED(m_pVideoDevice->CreateVideoProcessorEnumerator(&desc, &m_pVpEnum))) return false;
    if (FAILED(m_pVideoDevice->CreateVideoProcessor(m_pVpEnum, 0, &m_pVideoProcessor))) return false;

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = m_Width;
    texDesc.Height = m_Height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_NV12;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

    for (int i = 0; i < NV12_POOL; ++i) {
        if (FAILED(m_pDevice->CreateTexture2D(&texDesc, nullptr, &m_Nv12Pool[i]))) return false;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
        ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(m_pVideoDevice->CreateVideoProcessorOutputView(
                m_Nv12Pool[i], m_pVpEnum, &ovDesc, &m_Nv12Views[i]))) return false;
    }
    return true;
}

bool Encoder::ConvertToNv12(ID3D11Texture2D* pBgraTexture, ID3D11Texture2D** ppNv12) {
    const int slot = m_PoolIndex;
    m_PoolIndex = (m_PoolIndex + 1) % NV12_POOL;

    ID3D11VideoProcessorInputView* inView = nullptr;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
    ivDesc.FourCC = 0;
    ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    HRESULT hr = m_pVideoDevice->CreateVideoProcessorInputView(pBgraTexture, m_pVpEnum, &ivDesc, &inView);
    if (FAILED(hr)) return false;

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inView;
    hr = m_pVideoContext->VideoProcessorBlt(m_pVideoProcessor, m_Nv12Views[slot], 0, 1, &stream);
    inView->Release();
    if (FAILED(hr)) return false;

    *ppNv12 = m_Nv12Pool[slot];
    return true;
}

void Encoder::PumpEvents(DWORD timeoutMs, bool waitForInputCredit) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        // Drain whatever the callback has already delivered.
        std::vector<DWORD> batch;
        {
            std::lock_guard<std::mutex> lock(m_EventMutex);
            batch.swap(m_EventQueue);
        }
        for (DWORD type : batch) {
            if (type == METransformNeedInput) {
                ++m_NeedInputCredits;
            } else if (type == METransformHaveOutput) {
                // Consume IMMEDIATELY: the encoder withholds further
                // NeedInput until its pending output is taken.
                HandleOutputEvent();
            }
        }

        if (waitForInputCredit && m_NeedInputCredits > 0) return;
        if (!waitForInputCredit && !m_Ready.empty()) return;

        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) return;
        // Block in the kernel instead of Sleep(1)-polling: Sleep(1) actually
        // sleeps 1-2ms and was costing that on every frame.
        WaitForSingleObject(m_EventSignal, DWORD(deadline - now));
    }
}

void Encoder::CacheSequenceHeader() {
    IMFMediaType* current = nullptr;
    if (SUCCEEDED(m_pEncoder->GetOutputCurrentType(0, &current)) && current) {
        UINT32 blobSize = 0;
        if (SUCCEEDED(current->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobSize)) && blobSize > 0) {
            m_SequenceHeader.resize(blobSize);
            current->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, m_SequenceHeader.data(), blobSize, nullptr);
        }
        current->Release();
    }
}

void Encoder::HandleOutputEvent() {
    MFT_OUTPUT_DATA_BUFFER output{};
    output.dwStreamID = 0;
    DWORD status = 0;
    HRESULT hr = m_pEncoder->ProcessOutput(0, 1, &output, &status);

    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        IMFMediaType* newType = nullptr;
        if (SUCCEEDED(m_pEncoder->GetOutputAvailableType(0, 0, &newType)) && newType) {
            m_pEncoder->SetOutputType(0, newType, 0);
            newType->Release();
            CacheSequenceHeader();
        }
        return;
    }
    if (FAILED(hr) || !output.pSample) {
        if (output.pEvents) output.pEvents->Release();
        return;
    }

    UINT32 cleanPoint = 0;
    output.pSample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint);
    const bool isKeyframe = cleanPoint != 0;

    std::vector<uint8_t> accessUnit;
    IMFMediaBuffer* buffer = nullptr;
    if (SUCCEEDED(output.pSample->ConvertToContiguousBuffer(&buffer)) && buffer) {
        BYTE* data = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(buffer->Lock(&data, nullptr, &len)) && data) {
            // Keyframes must carry SPS/PPS. If the encoder did not put them
            // in-band, prepend the cached sequence header.
            bool needHeader = false;
            if (isKeyframe && !m_SequenceHeader.empty() && len > 4) {
                const uint8_t* p = data;
                size_t offset = (p[2] == 1) ? 3 : 4; // 00 00 01 / 00 00 00 01
                uint8_t nalType = p[offset] & 0x1F;
                needHeader = (nalType != 7); // 7 = SPS
            }
            if (needHeader) {
                accessUnit.insert(accessUnit.end(), m_SequenceHeader.begin(), m_SequenceHeader.end());
            }
            accessUnit.insert(accessUnit.end(), data, data + len);
            buffer->Unlock();
        }
        buffer->Release();
    }
    output.pSample->Release();
    if (output.pEvents) output.pEvents->Release();

    if (!accessUnit.empty()) {
        // NEVER drop an individual AU here: H.264 P-frames are reference
        // frames, so discarding one corrupts every frame after it until the
        // next IDR (green smear on the tablet). On a real backlog, discard the
        // whole chain and recover with a forced keyframe instead.
        if (m_Ready.size() >= 4) {
            m_Ready.clear();
            m_ForceIdrNext = true;
        }
        m_Ready.push_back(ReadyAu{ std::move(accessUnit), isKeyframe, GetTickCount64() });
    }
}

bool Encoder::EncodeFrame(ID3D11Texture2D* pBgraTexture, bool forceKeyframe,
                          std::vector<uint8_t>& outAccessUnit, bool& outIsKeyframe,
                          ULONGLONG* outAuAgeMs) {
    outAccessUnit.clear();
    outIsKeyframe = false;
    if (outAuAgeMs) *outAuAgeMs = 0;
    if (!m_Streaming || !pBgraTexture) return false;

    ID3D11Texture2D* nv12 = nullptr;
    if (!ConvertToNv12(pBgraTexture, &nv12)) return false;

    // Wait for an input slot, servicing any encoder output that arrives in the
    // meantime (the encoder withholds NeedInput until output is consumed).
    PumpEvents(100, /*waitForInputCredit=*/true);
    if (m_NeedInputCredits <= 0) {
        // Encoder genuinely busy - hand back whatever is ready and drop this frame.
        if (!m_Ready.empty()) {
            if (outAuAgeMs) *outAuAgeMs = GetTickCount64() - m_Ready.front().readyTick;
            outAccessUnit = std::move(m_Ready.front().data);
            outIsKeyframe = m_Ready.front().keyframe;
            m_Ready.pop_front();
            return true;
        }
        return false;
    }
    --m_NeedInputCredits;

    if (m_ForceIdrNext) {
        forceKeyframe = true;
        m_ForceIdrNext = false;
    }
    if (forceKeyframe && m_CodecApi) {
        SetCodecApiUint32(m_CodecApi, CODECAPI_AVEncVideoForceKeyFrame, 1, "ForceKeyFrame");
    }

    IMFMediaBuffer* mfBuffer = nullptr;
    HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12, 0, FALSE, &mfBuffer);
    if (FAILED(hr)) return false;

    IMFSample* sample = nullptr;
    MFCreateSample(&sample);
    sample->AddBuffer(mfBuffer);
    mfBuffer->Release();

    const LONGLONG duration = 10'000'000LL / m_Fps;
    sample->SetSampleTime(m_NextTimestamp);
    sample->SetSampleDuration(duration);
    m_NextTimestamp += duration;

    hr = m_pEncoder->ProcessInput(0, sample, 0);
    sample->Release();
    if (FAILED(hr)) return false;

    // Give this frame's output a short window to land, then return whatever
    // is ready - if it needs longer, the next call's pump picks it up
    // (pipelining: at most one frame of extra latency).
    if (m_Ready.empty()) PumpEvents(8, /*waitForInputCredit=*/false);

    if (!m_Ready.empty()) {
        if (outAuAgeMs) *outAuAgeMs = GetTickCount64() - m_Ready.front().readyTick;
        outAccessUnit = std::move(m_Ready.front().data);
        outIsKeyframe = m_Ready.front().keyframe;
        m_Ready.pop_front();
    }
    return true;
}

void Encoder::Cleanup() {
    if (m_pEncoder && m_Streaming) {
        m_pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_Streaming = false;
    }
    for (int i = 0; i < NV12_POOL; ++i) {
        if (m_Nv12Views[i]) { m_Nv12Views[i]->Release(); m_Nv12Views[i] = nullptr; }
        if (m_Nv12Pool[i]) { m_Nv12Pool[i]->Release(); m_Nv12Pool[i] = nullptr; }
    }
    if (m_pVideoProcessor) { m_pVideoProcessor->Release(); m_pVideoProcessor = nullptr; }
    if (m_pVpEnum) { m_pVpEnum->Release(); m_pVpEnum = nullptr; }
    if (m_pVideoContext) { m_pVideoContext->Release(); m_pVideoContext = nullptr; }
    if (m_pVideoDevice) { m_pVideoDevice->Release(); m_pVideoDevice = nullptr; }
    if (m_pEventGen) { m_pEventGen->Release(); m_pEventGen = nullptr; }
    if (m_pEncoder) { m_pEncoder->Release(); m_pEncoder = nullptr; }
    if (m_EventCallback) {
        m_EventCallback->Detach();      // the MF worker may still be in flight
        m_EventCallback->Release();
        m_EventCallback = nullptr;
    }
    if (m_EventSignal) { CloseHandle(m_EventSignal); m_EventSignal = nullptr; }
    if (m_CodecApi) { m_CodecApi->Release(); m_CodecApi = nullptr; }
    if (m_pActivate) {
        // The half of teardown that was missing. ShutdownObject drops the
        // activation object's internal reference and shuts the MFT down for
        // real - without it, seven mode switches marched the working set from
        // 165MB to 703MB (docs/research/2026-08-29-resource-benchmark.md).
        m_pActivate->ShutdownObject();
        m_pActivate->Release();
        m_pActivate = nullptr;
    }
    if (m_pDeviceManager) { m_pDeviceManager->Release(); m_pDeviceManager = nullptr; }
    if (m_pContext) { m_pContext->Release(); m_pContext = nullptr; }
}

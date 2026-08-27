#include "ReverseVideoReceiver.h"

#include <mferror.h>
#include <mfobjects.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mf.lib")

namespace superclone {
namespace {

template <typename T> void ReleaseCom(T*& value) {
    if (value) { value->Release(); value = nullptr; }
}

} // namespace

ReverseVideoReceiver::~ReverseVideoReceiver() {
    Cleanup();
}

bool ReverseVideoReceiver::Initialize(
        ID3D11Device* device, ID3D11DeviceContext* context, FrameCallback callback) {
    if (!device || !context || !callback) return false;
    m_Device = device;
    m_Context = context;
    m_OnFrame = std::move(callback);
    if (FAILED(MFStartup(MF_VERSION))) return false;
    m_MfStarted = true;
    return CreateDecoder();
}

bool ReverseVideoReceiver::CreateDecoder() {
    MFT_REGISTER_TYPE_INFO input{ MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** activates = nullptr;
    UINT count = 0;
    // Prefer the synchronous software decoder. On this Gen9 Intel machine the
    // hardware decoder shares Quick Sync with the latency-sensitive forward
    // encoder and raises its p90 sharply during a long reverse session.
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                           MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                           &input, nullptr, &activates, &count);
    if (FAILED(hr) || count == 0) {
        if (activates) CoTaskMemFree(activates);
        activates = nullptr;
        count = 0;
        hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                       MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                       &input, nullptr, &activates, &count);
        m_HardwareDecoder = SUCCEEDED(hr) && count > 0;
    }
    if (FAILED(hr) || count == 0) {
        DecoderError("MFTEnumEx", FAILED(hr) ? hr : MF_E_TOPO_CODEC_NOT_FOUND);
        return false;
    }
    WCHAR* friendlyName = nullptr;
    UINT32 friendlyLength = 0;
    activates[0]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendlyName, &friendlyLength);
    hr = activates[0]->ActivateObject(__uuidof(IMFTransform),
                                      reinterpret_cast<void**>(&m_Decoder));
    for (UINT i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);
    if (FAILED(hr) || !m_Decoder) {
        if (friendlyName) CoTaskMemFree(friendlyName);
        DecoderError("ActivateObject", hr);
        return false;
    }
    if (friendlyName) {
        std::wcout << L"[reverse-decoder] using " << friendlyName
                   << (m_HardwareDecoder ? L" (hardware fallback)" : L" (software)") << std::endl;
        CoTaskMemFree(friendlyName);
    }

    IMFAttributes* attributes = nullptr;
    if (SUCCEEDED(m_Decoder->GetAttributes(&attributes))) {
        UINT32 async = FALSE;
        attributes->GetUINT32(MF_TRANSFORM_ASYNC, &async);
        m_Async = async != FALSE;
        if (m_Async) attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
        attributes->Release();
    }
    if (m_Async && FAILED(m_Decoder->QueryInterface(
            __uuidof(IMFMediaEventGenerator), reinterpret_cast<void**>(&m_EventGenerator)))) {
        DecoderError("IMFMediaEventGenerator", E_NOINTERFACE);
        return false;
    }

    if (m_HardwareDecoder) {
        hr = MFCreateDXGIDeviceManager(&m_DeviceResetToken, &m_DeviceManager);
        if (SUCCEEDED(hr)) {
            hr = m_DeviceManager->ResetDevice(m_Device, m_DeviceResetToken);
            if (SUCCEEDED(hr)) {
                hr = m_Decoder->ProcessMessage(
                    MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(m_DeviceManager));
            }
        }
        if (FAILED(hr)) ReleaseCom(m_DeviceManager);
    }
    if (!ConfigureInput()) return false;
    RenegotiateOutputType(); // Some MFTs expose it now; others signal STREAM_CHANGE later.
    m_Decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    m_Decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (m_Async) PumpAsyncEvents(250);
    std::cout << "[reverse-decoder] ready contract=" << (m_Async ? "async" : "sync") << std::endl;
    return true;
}

bool ReverseVideoReceiver::ConfigureInput() {
    IMFMediaType* type = nullptr;
    HRESULT hr = MFCreateMediaType(&type);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(type, MF_MT_FRAME_RATE, 30, 1);
    if (SUCCEEDED(hr)) hr = m_Decoder->SetInputType(0, type, 0);
    ReleaseCom(type);
    if (FAILED(hr)) DecoderError("SetInputType(H264)", hr);
    return SUCCEEDED(hr);
}

bool ReverseVideoReceiver::RenegotiateOutputType() {
    for (DWORD index = 0;; ++index) {
        IMFMediaType* type = nullptr;
        HRESULT hr = m_Decoder->GetOutputAvailableType(0, index, &type);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr)) {
            ReleaseCom(type);
            return false;
        }
        GUID subtype{};
        type->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (subtype == MFVideoFormat_NV12) {
            hr = m_Decoder->SetOutputType(0, type, 0);
            if (SUCCEEDED(hr)) {
                UINT32 width = 0, height = 0;
                MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width, &height);
                if (width && height && (width != m_Width || height != m_Height)) {
                    m_Width = width;
                    m_Height = height;
                    ReleaseCom(m_UploadNv12);
                    std::cout << "[reverse-decoder] output NV12 " << width << "x" << height << std::endl;
                }
                m_HaveOutputType = true;
                type->Release();
                return true;
            }
        }
        type->Release();
    }
    return false;
}

void ReverseVideoReceiver::RestartStream() {
    if (!m_Decoder) return;
    m_Decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    m_InputCredits = 0;
    m_Decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (m_Async) PumpAsyncEvents(100);
}

void ReverseVideoReceiver::Flush() {
    RestartStream();
}

bool ReverseVideoReceiver::FeedAccessUnit(
        const uint8_t* data, size_t len, bool configAndIdr, uint32_t sequence) {
    if (!m_Decoder || !data || len == 0 || len > UINT32_MAX) return false;
    if (!m_HaveConfig && !configAndIdr) return true;
    if (configAndIdr) {
        if (m_HaveConfig) RestartStream();
        m_HaveConfig = true;
    }

    if (m_Async && !WaitForInputCredit(100)) {
        DecoderError("METransformNeedInput timeout", MF_E_NOTACCEPTING);
        return false;
    }
    IMFSample* sample = nullptr;
    IMFMediaBuffer* buffer = nullptr;
    HRESULT hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(DWORD(len), &buffer);
    BYTE* destination = nullptr;
    if (SUCCEEDED(hr)) hr = buffer->Lock(&destination, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        std::memcpy(destination, data, len);
        buffer->Unlock();
        destination = nullptr;
        hr = buffer->SetCurrentLength(DWORD(len));
    }
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer);
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(LONGLONG(sequence) * 333333LL);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(333333LL);
    if (SUCCEEDED(hr) && configAndIdr) hr = sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    if (SUCCEEDED(hr)) hr = m_Decoder->ProcessInput(0, sample, 0);
    if (hr == MF_E_NOTACCEPTING && !m_Async) {
        DrainOutput();
        hr = m_Decoder->ProcessInput(0, sample, 0);
    }
    if (SUCCEEDED(hr) && m_Async) --m_InputCredits;
    ReleaseCom(buffer);
    ReleaseCom(sample);
    if (FAILED(hr)) {
        DecoderError("ProcessInput", hr);
        return false;
    }
    if (m_Async) PumpAsyncEvents(2);
    else DrainOutput();
    return true;
}

bool ReverseVideoReceiver::WaitForInputCredit(DWORD timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (m_InputCredits <= 0 && std::chrono::steady_clock::now() < deadline) {
        PumpAsyncEvents(1);
    }
    return m_InputCredits > 0;
}

void ReverseVideoReceiver::PumpAsyncEvents(DWORD waitMs) {
    if (!m_Async || !m_EventGenerator) return;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
    bool handled = false;
    do {
        IMFMediaEvent* event = nullptr;
        const HRESULT hr = m_EventGenerator->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            if (waitMs == 0 || handled || std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (FAILED(hr)) {
            DecoderError("GetEvent", hr);
            break;
        }
        handled = true;
        MediaEventType type = MEUnknown;
        event->GetType(&type);
        HRESULT status = S_OK;
        event->GetStatus(&status);
        event->Release();
        if (FAILED(status)) {
            DecoderError("decoder event", status);
            continue;
        }
        if (type == METransformNeedInput) ++m_InputCredits;
        else if (type == METransformHaveOutput) DrainOutput();
    } while (waitMs == 0 || std::chrono::steady_clock::now() < deadline);
}

void ReverseVideoReceiver::Pump() {
    if (m_Async) PumpAsyncEvents(0);
    else DrainOutput();
}

void ReverseVideoReceiver::DrainOutput() {
    if (!m_Decoder) return;
    for (int attempt = 0; attempt < 32; ++attempt) {
        MFT_OUTPUT_STREAM_INFO info{};
        HRESULT hr = m_Decoder->GetOutputStreamInfo(0, &info);
        if (FAILED(hr)) {
            DecoderError("GetOutputStreamInfo", hr);
            return;
        }
        IMFSample* allocatedSample = nullptr;
        IMFMediaBuffer* allocatedBuffer = nullptr;
        MFT_OUTPUT_DATA_BUFFER output{};
        output.dwStreamID = 0;
        const bool mftProvides = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
        if (!mftProvides) {
            hr = MFCreateSample(&allocatedSample);
            const DWORD bufferSize = info.cbSize ? info.cbSize :
                std::max<DWORD>(1, m_Width * m_Height * 3 / 2);
            if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(bufferSize, &allocatedBuffer);
            if (SUCCEEDED(hr)) hr = allocatedSample->AddBuffer(allocatedBuffer);
            if (FAILED(hr)) {
                ReleaseCom(allocatedBuffer);
                ReleaseCom(allocatedSample);
                DecoderError("create output sample", hr);
                return;
            }
            output.pSample = allocatedSample;
        }
        DWORD status = 0;
        hr = m_Decoder->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) output.pEvents->Release();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (output.pSample && output.pSample != allocatedSample) output.pSample->Release();
            ReleaseCom(allocatedBuffer);
            ReleaseCom(allocatedSample);
            if (!RenegotiateOutputType()) {
                DecoderError("output stream change", hr);
                return;
            }
            continue;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (output.pSample && output.pSample != allocatedSample) output.pSample->Release();
            ReleaseCom(allocatedBuffer);
            ReleaseCom(allocatedSample);
            return;
        }
        if (FAILED(hr)) {
            if (output.pSample && output.pSample != allocatedSample) output.pSample->Release();
            ReleaseCom(allocatedBuffer);
            ReleaseCom(allocatedSample);
            DecoderError("ProcessOutput", hr);
            return;
        }
        IMFSample* delivered = output.pSample ? output.pSample : allocatedSample;
        if (delivered && DeliverSample(delivered)) ++m_Decoded;
        if (output.pSample && output.pSample != allocatedSample) output.pSample->Release();
        ReleaseCom(allocatedBuffer);
        ReleaseCom(allocatedSample);
        if (output.dwStatus & MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE) RenegotiateOutputType();
    }
}

bool ReverseVideoReceiver::DeliverSample(IMFSample* sample) {
    if (!sample || !m_HaveOutputType || m_Width == 0 || m_Height == 0) return false;
    DWORD buffers = 0;
    if (FAILED(sample->GetBufferCount(&buffers))) return false;
    for (DWORD index = 0; index < buffers; ++index) {
        IMFMediaBuffer* mediaBuffer = nullptr;
        if (FAILED(sample->GetBufferByIndex(index, &mediaBuffer))) continue;
        IMFDXGIBuffer* dxgiBuffer = nullptr;
        if (SUCCEEDED(mediaBuffer->QueryInterface(
                __uuidof(IMFDXGIBuffer), reinterpret_cast<void**>(&dxgiBuffer)))) {
            ID3D11Texture2D* texture = nullptr;
            UINT subresource = 0;
            const HRESULT resourceHr = dxgiBuffer->GetResource(
                __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture));
            dxgiBuffer->GetSubresourceIndex(&subresource);
            const bool presented = SUCCEEDED(resourceHr) && texture &&
                m_OnFrame(texture, subresource, m_Width, m_Height);
            ReleaseCom(texture);
            dxgiBuffer->Release();
            mediaBuffer->Release();
            return presented;
        }
        const bool uploaded = UploadCpuNv12(mediaBuffer);
        mediaBuffer->Release();
        if (uploaded) return true;
    }
    DecoderError("decoded sample has no usable NV12 buffer", E_FAIL);
    return false;
}

bool ReverseVideoReceiver::UploadCpuNv12(IMFMediaBuffer* buffer) {
    IMFMediaBuffer* contiguous = buffer;
    contiguous->AddRef();
    BYTE* data = nullptr;
    DWORD maxLength = 0, currentLength = 0;
    HRESULT hr = contiguous->Lock(&data, &maxLength, &currentLength);
    const size_t required = size_t(m_Width) * m_Height * 3 / 2;
    if (FAILED(hr) || currentLength < required) {
        if (SUCCEEDED(hr)) contiguous->Unlock();
        contiguous->Release();
        DecoderError("NV12 CPU buffer length", FAILED(hr) ? hr : MF_E_BUFFERTOOSMALL);
        return false;
    }
    if (!m_UploadNv12) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = m_Width;
        desc.Height = m_Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        // VideoProcessor input views require a video-capable bind on Intel's
        // D3D11 driver; SHADER_RESOURCE alone creates but cannot be opened.
        desc.BindFlags = D3D11_BIND_DECODER;
        hr = m_Device->CreateTexture2D(&desc, nullptr, &m_UploadNv12);
        if (FAILED(hr)) {
            desc.BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;
            hr = m_Device->CreateTexture2D(&desc, nullptr, &m_UploadNv12);
        }
        if (FAILED(hr)) {
            desc.BindFlags = 0;
            hr = m_Device->CreateTexture2D(&desc, nullptr, &m_UploadNv12);
        }
    }
    if (SUCCEEDED(hr) && m_UploadNv12) {
        m_Context->UpdateSubresource(m_UploadNv12, 0, nullptr, data, m_Width, UINT(required));
    }
    contiguous->Unlock();
    contiguous->Release();
    if (FAILED(hr) || !m_UploadNv12) {
        DecoderError("CreateTexture2D(NV12)", hr);
        return false;
    }
    return m_OnFrame(m_UploadNv12, 0, m_Width, m_Height);
}

void ReverseVideoReceiver::DecoderError(const char* operation, HRESULT hr) {
    ++m_Errors;
    std::cerr << "[reverse-decoder] " << operation << " failed 0x"
              << std::hex << uint32_t(hr) << std::dec << std::endl;
}

void ReverseVideoReceiver::Cleanup() {
    if (m_Decoder) {
        m_Decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        m_Decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_Decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    ReleaseCom(m_UploadNv12);
    ReleaseCom(m_EventGenerator);
    ReleaseCom(m_Decoder);
    ReleaseCom(m_DeviceManager);
    m_OnFrame = nullptr;
    m_Device = nullptr;
    m_Context = nullptr;
    m_HaveOutputType = false;
    m_HaveConfig = false;
    m_InputCredits = 0;
    if (m_MfStarted) {
        MFShutdown();
        m_MfStarted = false;
    }
}

} // namespace superclone

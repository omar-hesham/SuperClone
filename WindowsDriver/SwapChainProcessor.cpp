#include "Driver.h"

using Microsoft::WRL::ComPtr;

namespace ScreenClone
{
    Direct3DDevice::Direct3DDevice(LUID adapterLuid)
        : AdapterLuid(adapterLuid)
    {
    }

    HRESULT Direct3DDevice::Initialize()
    {
        HRESULT result = CreateDXGIFactory2(0, IID_PPV_ARGS(&DxgiFactory));
        if (FAILED(result))
        {
            return result;
        }

        result = DxgiFactory->EnumAdapterByLuid(AdapterLuid, IID_PPV_ARGS(&Adapter));
        if (FAILED(result))
        {
            return result;
        }

        return D3D11CreateDevice(
            Adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            &Device,
            nullptr,
            &DeviceContext);
    }

    SwapChainProcessor::SwapChainProcessor(
        IDDCX_SWAPCHAIN swapChain,
        std::shared_ptr<Direct3DDevice> device,
        HANDLE newFrameEvent)
        : m_swapChain(swapChain),
          m_device(std::move(device)),
          m_availableBufferEvent(newFrameEvent)
    {
        m_terminateEvent.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (m_terminateEvent.Get() != nullptr)
        {
            m_thread.Attach(CreateThread(nullptr, 0, RunThread, this, 0, nullptr));
        }
    }

    SwapChainProcessor::~SwapChainProcessor()
    {
        if (m_terminateEvent.Get() != nullptr)
        {
            SetEvent(m_terminateEvent.Get());
        }
        if (m_thread.Get() != nullptr)
        {
            WaitForSingleObject(m_thread.Get(), INFINITE);
        }
        else if (m_swapChain != nullptr)
        {
            WdfObjectDelete(m_swapChain);
            m_swapChain = nullptr;
        }
    }

    DWORD CALLBACK SwapChainProcessor::RunThread(LPVOID context)
    {
        static_cast<SwapChainProcessor*>(context)->Run();
        return 0;
    }

    void SwapChainProcessor::Run()
    {
        DWORD taskIndex = 0;
        HANDLE mmcssTask = AvSetMmThreadCharacteristicsW(L"Distribution", &taskIndex);

        ProcessFrames();

        // Deleting the abandoned swap chain prompts IddCx to supply a replacement.
        if (m_swapChain != nullptr)
        {
            WdfObjectDelete(m_swapChain);
            m_swapChain = nullptr;
        }

        if (mmcssTask != nullptr)
        {
            AvRevertMmThreadCharacteristics(mmcssTask);
        }
    }

    void SwapChainProcessor::ProcessFrames()
    {
        ComPtr<IDXGIDevice> dxgiDevice;
        HRESULT result = m_device->Device.As(&dxgiDevice);
        if (FAILED(result))
        {
            return;
        }

        IDARG_IN_SWAPCHAINSETDEVICE setDevice{};
        setDevice.pDevice = dxgiDevice.Get();
        result = IddCxSwapChainSetDevice(m_swapChain, &setDevice);
        if (FAILED(result))
        {
            return;
        }

        for (;;)
        {
            IDARG_OUT_RELEASEANDACQUIREBUFFER buffer{};
            result = IddCxSwapChainReleaseAndAcquireBuffer(m_swapChain, &buffer);

            if (result == E_PENDING)
            {
                HANDLE waitHandles[] =
                {
                    m_availableBufferEvent,
                    m_terminateEvent.Get()
                };
                const DWORD waitResult = WaitForMultipleObjects(
                    ARRAYSIZE(waitHandles),
                    waitHandles,
                    FALSE,
                    8);

                if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_TIMEOUT)
                {
                    continue;
                }
                if (waitResult == WAIT_OBJECT_0 + 1)
                {
                    break;
                }
                break;
            }

            if (FAILED(result))
            {
                break;
            }

            // Holding this COM pointer owns the acquired surface. A transport/encoder
            // can copy or encode it here before the pointer is released.
            ComPtr<IDXGIResource> acquiredSurface;
            acquiredSurface.Attach(buffer.MetaData.pSurface);
            acquiredSurface.Reset();

            result = IddCxSwapChainFinishedProcessingFrame(m_swapChain);
            if (FAILED(result))
            {
                break;
            }
        }
    }

    IndirectMonitorContext::IndirectMonitorContext(IDDCX_MONITOR monitor)
        : m_monitor(monitor)
    {
    }

    IndirectMonitorContext::~IndirectMonitorContext()
    {
        UnassignSwapChain();
    }

    void IndirectMonitorContext::AssignSwapChain(
        IDDCX_SWAPCHAIN swapChain,
        LUID renderAdapter,
        HANDLE newFrameEvent)
    {
        UnassignSwapChain();

        auto device = std::make_shared<Direct3DDevice>(renderAdapter);
        if (FAILED(device->Initialize()))
        {
            WdfObjectDelete(swapChain);
            return;
        }

        m_processor = std::make_unique<SwapChainProcessor>(
            swapChain,
            std::move(device),
            newFrameEvent);
    }

    void IndirectMonitorContext::UnassignSwapChain()
    {
        m_processor.reset();
    }
}

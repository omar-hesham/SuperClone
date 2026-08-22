#pragma once

#define NOMINMAX
#include <windows.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <avrt.h>
#include <wrl.h>

#include <memory>
#include <utility>

namespace Microsoft::WRL::Wrappers
{
    using Thread = HandleT<HandleTraits::HANDLENullTraits>;
}

namespace ScreenClone
{
    // MEASURED on the real device (adb shell wm size): the MatePad 11.5 panel
    // is 2456x1600, not the 2200x1440 the original brief assumed. Advertising
    // the true native mode is the whole point of shipping our own driver -
    // the third-party adapters top out below it and force a scaled picture.
    inline constexpr DWORD MonitorWidth = 2456;
    inline constexpr DWORD MonitorHeight = 1600;
    // The panel does 120Hz, but this host is Windows 10 19045 (IddCx ~1.4) and
    // the Skylake iGPU encoder sustains ~43fps at 1080p, so 60Hz is what we can
    // actually feed. Raise once the encoder demonstrably keeps up.
    inline constexpr DWORD MonitorRefreshRate = 60;
    inline constexpr DWORD MonitorCount = 1;

    struct Direct3DDevice
    {
        explicit Direct3DDevice(LUID adapterLuid);
        HRESULT Initialize();

        LUID AdapterLuid{};
        Microsoft::WRL::ComPtr<IDXGIFactory5> DxgiFactory;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> Adapter;
        Microsoft::WRL::ComPtr<ID3D11Device> Device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> DeviceContext;
    };

    class SwapChainProcessor
    {
    public:
        SwapChainProcessor(
            IDDCX_SWAPCHAIN swapChain,
            std::shared_ptr<Direct3DDevice> device,
            HANDLE newFrameEvent);
        ~SwapChainProcessor();

        SwapChainProcessor(const SwapChainProcessor&) = delete;
        SwapChainProcessor& operator=(const SwapChainProcessor&) = delete;

    private:
        static DWORD CALLBACK RunThread(LPVOID context);
        void Run();
        void ProcessFrames();

        IDDCX_SWAPCHAIN m_swapChain{};
        std::shared_ptr<Direct3DDevice> m_device;
        HANDLE m_availableBufferEvent{};
        Microsoft::WRL::Wrappers::Thread m_thread;
        Microsoft::WRL::Wrappers::Event m_terminateEvent;
    };

    class IndirectDeviceContext
    {
    public:
        explicit IndirectDeviceContext(WDFDEVICE device);
        void InitializeAdapter();
        void CreateMonitor(UINT connectorIndex);

    private:
        WDFDEVICE m_device{};
        IDDCX_ADAPTER m_adapter{};
    };

    class IndirectMonitorContext
    {
    public:
        explicit IndirectMonitorContext(IDDCX_MONITOR monitor);
        ~IndirectMonitorContext();

        void AssignSwapChain(IDDCX_SWAPCHAIN swapChain, LUID renderAdapter, HANDLE newFrameEvent);
        void UnassignSwapChain();

    private:
        IDDCX_MONITOR m_monitor{};
        std::unique_ptr<SwapChainProcessor> m_processor;
    };

}

struct ScreenCloneDeviceContextWrapper
{
    ScreenClone::IndirectDeviceContext* Context{};
};

struct ScreenCloneMonitorContextWrapper
{
    ScreenClone::IndirectMonitorContext* Context{};
};

WDF_DECLARE_CONTEXT_TYPE(ScreenCloneDeviceContextWrapper);
WDF_DECLARE_CONTEXT_TYPE(ScreenCloneMonitorContextWrapper);

extern "C" DRIVER_INITIALIZE DriverEntry;

EVT_WDF_DRIVER_DEVICE_ADD ScreenCloneDeviceAdd;
EVT_WDF_DEVICE_D0_ENTRY ScreenCloneDeviceD0Entry;

EVT_IDD_CX_ADAPTER_INIT_FINISHED ScreenCloneAdapterInitFinished;
EVT_IDD_CX_ADAPTER_COMMIT_MODES ScreenCloneAdapterCommitModes;
EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION ScreenCloneParseMonitorDescription;
EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES ScreenCloneMonitorGetDefaultModes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES ScreenCloneMonitorQueryTargetModes;
EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN ScreenCloneMonitorAssignSwapChain;
EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN ScreenCloneMonitorUnassignSwapChain;

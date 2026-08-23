#include "Driver.h"

#include <algorithm>

namespace
{
    void FillSignalInfo(
        DISPLAYCONFIG_VIDEO_SIGNAL_INFO& signal,
        DWORD width,
        DWORD height,
        DWORD refreshRate,
        bool monitorMode)
    {
        signal.totalSize.cx = signal.activeSize.cx = width;
        signal.totalSize.cy = signal.activeSize.cy = height;
        signal.AdditionalSignalInfo.vSyncFreqDivider = monitorMode ? 0 : 1;
        signal.AdditionalSignalInfo.videoStandard = 255;
        signal.vSyncFreq.Numerator = refreshRate;
        signal.vSyncFreq.Denominator = 1;
        signal.hSyncFreq.Numerator = refreshRate * height;
        signal.hSyncFreq.Denominator = 1;
        signal.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
        signal.pixelRate =
            static_cast<UINT64>(refreshRate) *
            static_cast<UINT64>(width) *
            static_cast<UINT64>(height);
    }

    // Offering only the native mode forced every session through 3.9M pixels,
    // which the Skylake iGPU encodes at roughly half the rate of 1080p. The
    // lower entries let the panel trade sharpness for smoothness from Windows
    // Display settings without touching the app; index 0 stays native.
    struct PanelMode { DWORD width; DWORD height; DWORD hz; };
    constexpr PanelMode kModes[] = {
        { ScreenClone::MonitorWidth, ScreenClone::MonitorHeight, ScreenClone::MonitorRefreshRate },
        { 1920, 1250, ScreenClone::MonitorRefreshRate },   // same 1.535:1 shape, 40% fewer pixels
        { 1640, 1068, ScreenClone::MonitorRefreshRate },   // smoothest, still native aspect
    };
    constexpr size_t kModeCount = sizeof(kModes) / sizeof(kModes[0]);

    IDDCX_MONITOR_MODE CreateMonitorMode(size_t index)
    {
        IDDCX_MONITOR_MODE mode{};
        mode.Size = sizeof(mode);
        mode.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        FillSignalInfo(
            mode.MonitorVideoSignalInfo,
            kModes[index].width,
            kModes[index].height,
            kModes[index].hz,
            true);
        return mode;
    }

    IDDCX_TARGET_MODE CreateTargetMode(size_t index)
    {
        IDDCX_TARGET_MODE mode{};
        mode.Size = sizeof(mode);
        FillSignalInfo(
            mode.TargetVideoSignalInfo.targetVideoSignalInfo,
            kModes[index].width,
            kModes[index].height,
            kModes[index].hz,
            false);
        return mode;
    }

    // Stable container ID for the single permanently attached virtual panel.
    const GUID MatePadMonitorContainerId =
    { 0x967ec3ad, 0x13c5, 0x438a, { 0xa9, 0xb4, 0xb9, 0x04, 0xf7, 0xf4, 0x55, 0x5a } };
}

namespace ScreenClone
{
    IndirectDeviceContext::IndirectDeviceContext(WDFDEVICE device)
        : m_device(device)
    {
    }

    void IndirectDeviceContext::InitializeAdapter()
    {
        if (m_adapter != nullptr)
        {
            return;
        }

        IDDCX_ADAPTER_CAPS caps{};
        caps.Size = sizeof(caps);
        caps.MaxMonitorsSupported = MonitorCount;
        caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
        caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
        caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
        caps.EndPointDiagnostics.pEndPointFriendlyName = L"Screen Clone Virtual Display";
        caps.EndPointDiagnostics.pEndPointManufacturerName = L"Screen Clone";
        caps.EndPointDiagnostics.pEndPointModelName = L"SuperClone - Huawei MatePad 11.5 (2456x1600)";

        IDDCX_ENDPOINT_VERSION version{};
        version.Size = sizeof(version);
        version.MajorVer = 1;
        version.MinorVer = 0;
        caps.EndPointDiagnostics.pFirmwareVersion = &version;
        caps.EndPointDiagnostics.pHardwareVersion = &version;

        WDF_OBJECT_ATTRIBUTES attributes;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, ScreenCloneDeviceContextWrapper);

        IDARG_IN_ADAPTER_INIT adapterInit{};
        adapterInit.WdfDevice = m_device;
        adapterInit.pCaps = &caps;
        adapterInit.ObjectAttributes = &attributes;

        IDARG_OUT_ADAPTER_INIT adapterOut{};
        const NTSTATUS status = IddCxAdapterInitAsync(&adapterInit, &adapterOut);
        if (NT_SUCCESS(status))
        {
            m_adapter = adapterOut.AdapterObject;
            auto* wrapper = WdfObjectGet_ScreenCloneDeviceContextWrapper(m_adapter);
            wrapper->Context = this;
        }
    }

    void IndirectDeviceContext::CreateMonitor(UINT connectorIndex)
    {
        if (m_adapter == nullptr || connectorIndex >= MonitorCount)
        {
            return;
        }

        WDF_OBJECT_ATTRIBUTES attributes;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, ScreenCloneMonitorContextWrapper);
        attributes.EvtCleanupCallback = [](WDFOBJECT object)
        {
            auto* wrapper = WdfObjectGet_ScreenCloneMonitorContextWrapper(object);
            delete wrapper->Context;
            wrapper->Context = nullptr;
        };

        IDDCX_MONITOR_INFO monitorInfo{};
        monitorInfo.Size = sizeof(monitorInfo);
        monitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED;
        monitorInfo.ConnectorIndex = connectorIndex;
        monitorInfo.MonitorContainerId = MatePadMonitorContainerId;
        monitorInfo.MonitorDescription.Size = sizeof(monitorInfo.MonitorDescription);
        monitorInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
        monitorInfo.MonitorDescription.DataSize = 0;
        monitorInfo.MonitorDescription.pData = nullptr;

        IDARG_IN_MONITORCREATE createIn{};
        createIn.ObjectAttributes = &attributes;
        createIn.pMonitorInfo = &monitorInfo;

        IDARG_OUT_MONITORCREATE createOut{};
        NTSTATUS status = IddCxMonitorCreate(m_adapter, &createIn, &createOut);
        if (!NT_SUCCESS(status))
        {
            return;
        }

        auto* wrapper = WdfObjectGet_ScreenCloneMonitorContextWrapper(createOut.MonitorObject);
        wrapper->Context = new IndirectMonitorContext(createOut.MonitorObject);
        if (wrapper->Context == nullptr)
        {
            WdfObjectDelete(createOut.MonitorObject);
            return;
        }

        IDARG_OUT_MONITORARRIVAL arrivalOut{};
        status = IddCxMonitorArrival(createOut.MonitorObject, &arrivalOut);
        if (!NT_SUCCESS(status))
        {
            WdfObjectDelete(createOut.MonitorObject);
        }
    }
}

_Use_decl_annotations_
NTSTATUS ScreenCloneAdapterInitFinished(
    IDDCX_ADAPTER adapter,
    const IDARG_IN_ADAPTER_INIT_FINISHED* inArgs)
{
    auto* wrapper = WdfObjectGet_ScreenCloneDeviceContextWrapper(adapter);
    if (NT_SUCCESS(inArgs->AdapterInitStatus) && wrapper != nullptr && wrapper->Context != nullptr)
    {
        wrapper->Context->CreateMonitor(0);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS ScreenCloneAdapterCommitModes(
    IDDCX_ADAPTER adapter,
    const IDARG_IN_COMMITMODES* inArgs)
{
    UNREFERENCED_PARAMETER(adapter);
    UNREFERENCED_PARAMETER(inArgs);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS ScreenCloneParseMonitorDescription(
    const IDARG_IN_PARSEMONITORDESCRIPTION* inArgs,
    IDARG_OUT_PARSEMONITORDESCRIPTION* outArgs)
{
    UNREFERENCED_PARAMETER(inArgs);
    outArgs->MonitorModeBufferOutputCount = 0;
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
NTSTATUS ScreenCloneMonitorGetDefaultModes(
    IDDCX_MONITOR monitor,
    const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* inArgs,
    IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* outArgs)
{
    UNREFERENCED_PARAMETER(monitor);

    outArgs->DefaultMonitorModeBufferOutputCount = UINT(kModeCount);
    if (inArgs->DefaultMonitorModeBufferInputCount == 0)
    {
        return STATUS_SUCCESS;
    }
    if (inArgs->DefaultMonitorModeBufferInputCount < kModeCount)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    for (size_t i = 0; i < kModeCount; ++i)
    {
        inArgs->pDefaultMonitorModes[i] = CreateMonitorMode(i);
    }
    outArgs->PreferredMonitorModeIdx = 0;   // native is the default
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS ScreenCloneMonitorQueryTargetModes(
    IDDCX_MONITOR monitor,
    const IDARG_IN_QUERYTARGETMODES* inArgs,
    IDARG_OUT_QUERYTARGETMODES* outArgs)
{
    UNREFERENCED_PARAMETER(monitor);

    outArgs->TargetModeBufferOutputCount = UINT(kModeCount);
    if (inArgs->TargetModeBufferInputCount == 0)
    {
        return STATUS_SUCCESS;
    }
    if (inArgs->TargetModeBufferInputCount < kModeCount)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    for (size_t i = 0; i < kModeCount; ++i)
    {
        inArgs->pTargetModes[i] = CreateTargetMode(i);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS ScreenCloneMonitorAssignSwapChain(
    IDDCX_MONITOR monitor,
    const IDARG_IN_SETSWAPCHAIN* inArgs)
{
    auto* wrapper = WdfObjectGet_ScreenCloneMonitorContextWrapper(monitor);
    if (wrapper == nullptr || wrapper->Context == nullptr)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    wrapper->Context->AssignSwapChain(
        inArgs->hSwapChain,
        inArgs->RenderAdapterLuid,
        inArgs->hNextSurfaceAvailable);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS ScreenCloneMonitorUnassignSwapChain(IDDCX_MONITOR monitor)
{
    auto* wrapper = WdfObjectGet_ScreenCloneMonitorContextWrapper(monitor);
    if (wrapper != nullptr && wrapper->Context != nullptr)
    {
        wrapper->Context->UnassignSwapChain();
    }
    return STATUS_SUCCESS;
}

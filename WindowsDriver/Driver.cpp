#include "Driver.h"

extern "C" BOOL WINAPI DllMain(
    _In_ HINSTANCE instance,
    _In_ UINT reason,
    _In_opt_ LPVOID reserved)
{
    UNREFERENCED_PARAMETER(instance);
    UNREFERENCED_PARAMETER(reason);
    UNREFERENCED_PARAMETER(reserved);
    return TRUE;
}

_Use_decl_annotations_
extern "C" NTSTATUS DriverEntry(
    PDRIVER_OBJECT driverObject,
    PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, ScreenCloneDeviceAdd);

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

    return WdfDriverCreate(
        driverObject,
        registryPath,
        &attributes,
        &config,
        WDF_NO_HANDLE);
}

_Use_decl_annotations_
NTSTATUS ScreenCloneDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT deviceInit)
{
    UNREFERENCED_PARAMETER(driver);

    WDF_PNPPOWER_EVENT_CALLBACKS powerCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&powerCallbacks);
    powerCallbacks.EvtDeviceD0Entry = ScreenCloneDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(deviceInit, &powerCallbacks);

    IDD_CX_CLIENT_CONFIG iddConfig;
    IDD_CX_CLIENT_CONFIG_INIT(&iddConfig);
    iddConfig.EvtIddCxAdapterInitFinished = ScreenCloneAdapterInitFinished;
    iddConfig.EvtIddCxAdapterCommitModes = ScreenCloneAdapterCommitModes;
    iddConfig.EvtIddCxParseMonitorDescription = ScreenCloneParseMonitorDescription;
    iddConfig.EvtIddCxMonitorGetDefaultDescriptionModes = ScreenCloneMonitorGetDefaultModes;
    iddConfig.EvtIddCxMonitorQueryTargetModes = ScreenCloneMonitorQueryTargetModes;
    iddConfig.EvtIddCxMonitorAssignSwapChain = ScreenCloneMonitorAssignSwapChain;
    iddConfig.EvtIddCxMonitorUnassignSwapChain = ScreenCloneMonitorUnassignSwapChain;

    NTSTATUS status = IddCxDeviceInitConfig(deviceInit, &iddConfig);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, ScreenCloneDeviceContextWrapper);
    attributes.EvtCleanupCallback = [](WDFOBJECT object)
    {
        auto* wrapper = WdfObjectGet_ScreenCloneDeviceContextWrapper(object);
        delete wrapper->Context;
        wrapper->Context = nullptr;
    };

    WDFDEVICE device = nullptr;
    status = WdfDeviceCreate(&deviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = IddCxDeviceInitialize(device);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    auto* wrapper = WdfObjectGet_ScreenCloneDeviceContextWrapper(device);
    wrapper->Context = new ScreenClone::IndirectDeviceContext(device);
    return wrapper->Context != nullptr ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

_Use_decl_annotations_
NTSTATUS ScreenCloneDeviceD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previousState)
{
    UNREFERENCED_PARAMETER(previousState);

    auto* wrapper = WdfObjectGet_ScreenCloneDeviceContextWrapper(device);
    if (wrapper == nullptr || wrapper->Context == nullptr)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    wrapper->Context->InitializeAdapter();
    return STATUS_SUCCESS;
}

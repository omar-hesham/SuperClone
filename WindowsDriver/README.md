# Screen Clone IddCx driver

This is a UMDF 2 Indirect Display Driver based on the architecture of
[Microsoft's `IddSampleDriver`](https://github.com/microsoft/Windows-driver-samples/tree/main/video/IndirectDisplay/IddSampleDriver).
It enumerates one EDID-less virtual monitor and
advertises exactly one preferred/target mode:

- 2200 x 1440
- 120 Hz progressive refresh
- Intended panel: Huawei MatePad 11.5

The swap-chain processor creates a D3D11 device on the render adapter selected
by Windows, consumes each IddCx surface, and marks the frame complete. The
marked block in `SwapChainProcessor.cpp` is the integration point for the
encoder/network transport in `WindowsServer`.

## Build

Install Visual Studio 2022 with Desktop C++ and the Windows 11 WDK, then open
`ScreenCloneIdd.sln`. Build `Debug|x64` or `Release|x64`. The package output
contains the UMDF DLL, INF, and generated catalog.

## Test installation

Driver packages must be signed. For development, enable Windows test-signing,
build the project, and install the generated INF from an elevated Developer
PowerShell with either Visual Studio deployment or `devcon`:

```powershell
devcon install .\ScreenCloneIdd.inf Root\ScreenCloneIdd
```

Production use requires replacing test signing with an appropriate Microsoft
driver-signing workflow. The current swap-chain consumer intentionally does not
yet encode or transmit frames; it is a functioning virtual-monitor baseline and
the transport hook is documented in the source.

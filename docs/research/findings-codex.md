# Technical conclusion

SuperClone is already close to the floor imposed by two 60 Hz systems. The only credible conventional architecture improvement is to consume the IddCx swap-chain surface directly, removing Desktop Duplication. Even that is more likely to save a few milliseconds than a whole frame.

If “pen-to-ink” means the first locally predicted mark, the video pipeline is no longer on that critical path: `CanvasFrontBufferedRenderer` already bypasses it. The remaining video work affects when the authoritative Adobe Fresco pixels catch up.

## The latency floor

After a Fresco frame has been captured, the known cost is:

```text
H.264 encode        2–3 ms
Transport           0.28 ms
MediaCodec→Surface  7–10 ms
                   ─────────
Known subtotal      9.28–13.28 ms
```

There are then two unavoidable 60 Hz gates:

- Fresco/DWM/virtual-display presentation: 0–16.67 ms, approximately 8.33 ms mean.
- Tablet presentation: another 0–16.67 ms, approximately 8.33 ms mean, before position-dependent panel scanout/response.

So the optimistic mean authoritative-echo floor, excluding injection, Fresco rendering, pen transport and panel scanout, is already approximately:

```text
9.28–13.28 + 8.33 + 8.33 = 25.9–29.9 ms
```

The 16 ms worst pen inter-arrival gap can sit on top of that. No codec flag can eliminate these cadence gates.

## Ranked opportunities

Estimates below are engineering inferences, not new measurements.

| Rank | Change | Expected saving | Risk / effort | Confidence |
|---|---|---:|---|---|
| 1 | Consume the IddCx surface directly; eliminate Desktop Duplication | About 0.5–3 ms typical; potentially up to one 16.7 ms interval in a scheduling-tail case | Medium-high | API: high; saving: medium |
| 2 | Verify and, if genuinely available, enforce Huawei decoder low-latency/vendor mode | Probably 0; perhaps 1–4 ms if a dormant mode exists | Low | API: high; effect: low |
| 3 | Add real-time encoder/scheduling hints not currently set | Approximately 0 median; 1–3 ms tail under contention | Low | Medium |
| 4 | Probe true slice/row streaming from the Intel MFT | Probably 0; at best about 1–2 ms | Medium | Slice support: high; incremental MFT output: low |
| 5 | Bypass adb with direct USB-IP tethering, if this exact tablet exposes it | 0–0.5 ms median; potentially lower jitter | Low if present | Exact SKU support: low |
| 6 | Separate authoritative ink corrections into small tiles | Best case 5–10 ms for final brush correction; no improvement to first local predicted mark | High, experimental | Low-medium |

## 1. Capture directly inside IddCx

Yes: this is exactly what the IddCx surface is intended for.

The current driver acquires `buffer.MetaData.pSurface`, immediately releases it, then signals completion in [SwapChainProcessor.cpp](<C:/New folder (3)/hostinger/Screen clone/WindowsDriver/SwapChainProcessor.cpp:117>). Microsoft describes this surface as the desktop image to encode and transmit; it is an `IDXGIResource`, always BGRA, and remains usable until the next acquire call. [Microsoft’s production guidance](https://github.com/microsoft/Windows-driver-samples/blob/main/video/IndirectDisplay/IddSampleDriver/Driver.cpp) explicitly lists GPU copy, VPBlt and GPU encode as the intended work inside this loop. [The IddCx surface contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/ns-iddcx-iddcx_metadata) confirms the ownership and format.

### Recommended architecture

Use the acquired surface as the direct input to the existing BGRA→NV12 VPBlt:

```text
IddCx BGRA pSurface
    ↓ D3D11 VPBlt
private NV12 ring
    ↓ Intel H.264 MFT
encoded-byte shared-memory ring
    ↓ existing server/network code
```

The IddCx processing thread should only queue the GPU operation, then call `IddCxSwapChainFinishedProcessingFrame`. That call means the frame’s GPU processing commands have been queued; it does not require waiting for network transmission or CPU completion. [Microsoft documents that completion boundary here](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxswapchainfinishedprocessingframe).

This retains the unavoidable BGRA→NV12 conversion, but removes:

- `IDXGIOutputDuplication::AcquireNextFrame`.
- A second observation/scheduling point for a surface the driver already owns.
- Any duplication-specific bookkeeping and resource handoff.

### UMDF process-boundary cost

UMDF itself does not impose a per-frame CPU copy here. The driver is already executing in `WUDFHost.exe`; Direct3D processing performed there is ordinary in-process GPU work. The repository already uses a unique `DeviceGroupId`, so its UMDF instance has a dedicated host process rather than sharing one with unrelated drivers.

There are two implementation choices:

1. **Lowest latency:** run VPBlt and the Intel MFT in the driver host, then pass only compressed bytes to the existing service.

2. **Safer isolation:** VPBlt into a driver-created shared NV12 texture ring, open that ring in the existing server and continue using the current MFT there.

Do not assume that IddCx’s supplied `pSurface` is directly shareable. DXGI only exports resources created with sharing flags. For an external encoder process, create your own resources using `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX`, export them using `IDXGIResource1::CreateSharedHandle`, and synchronize ring ownership. [DXGI’s sharing rules](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiresource-getsharedhandle) and [D3D11 shared-resource flags](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_resource_misc_flag) make this requirement explicit.

A keyed mutex is only necessary across D3D devices/processes. It is not required when conversion and encode share one D3D device inside `WUDFHost`. An uncontended mutex should add little, but Microsoft provides no guaranteed timing; do not assume zero.

### IddCx 1.9 GPU priority

The INF currently declares IddCx 1.2 in [ScreenCloneIdd.inf](<C:/New folder (3)/hostinger/Screen clone/WindowsDriver/ScreenCloneIdd.inf:65>). Moving to IddCx 1.9 enables `IddCxSetRealtimeGPUPriority`, which elevates the specific DXGI device processing the indirect-display frame into the real-time GPU scheduler band. It exists specifically to prevent IDD work from being starved under GPU load. Your unique `DeviceGroupId` already satisfies the 1.9 process-isolation requirement. [IddCx 1.9 documentation](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1.9-updates), [API contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxsetrealtimegpupriority).

Use this only for the short VPBlt/encode path. Fresco and SuperClone share the HD 530, so aggressively prioritizing long consumer work could delay the producer.

### Risks

- Media Foundation inside `WUDFHost` increases driver-host complexity; a fault can remove the virtual monitor.
- Work must not block the swap-chain acquisition loop.
- Cursor handling must be preserved. Removing Desktop Duplication also removes the current duplication cursor-metadata path.
- Direct IddCx access does not eliminate the 60 Hz DWM/virtual-display presentation boundary.
- Saving a full 16.7 ms should be treated as an occasional scheduling-tail possibility, not the expected result.

## 2. Tablet decoder: verify rather than add more generic flags

The existing decoder already does the important things in [VideoDecoder.kt](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/VideoDecoder.kt:36>):

- `KEY_LOW_LATENCY=1`
- `KEY_PRIORITY=0`
- `KEY_OPERATING_RATE=120`
- Dedicated continuous drain thread.
- Immediate `releaseOutputBuffer(..., true)`.
- Output-backlog dropping.
- Partial input-buffer fragmentation.

Android’s low-latency mode only works if the SoC vendor implemented it. When enabled, the decoder must return frames without holding them for additional input and stay awake; AOSP explicitly says the SoC partner must supply the supporting decoder driver. [AOSP low-latency decoder documentation](https://source.android.com/docs/core/media/low-latency-media).

The missing step is capability truth:

- Select and log the exact codec component by name.
- Query `CodecCapabilities.isFeatureSupported(FEATURE_LowLatency)`.
- Query `FEATURE_PartialFrame` for the slice experiment.
- If low latency is advertised, retain `KEY_LOW_LATENCY=1`; `PARAMETER_KEY_LOW_LATENCY` through `setParameters()` is an alternative, not an additional mode. [Android’s codec capabilities](https://developer.android.com/reference/android/media/MediaCodecInfo.CodecCapabilities) and [Android 11 API guidance](https://developer.android.com/about/versions/11/features).

Because this tablet is API 31, `MediaCodec.getSupportedVendorParameters()` and `getParameterDescriptor()` can enumerate Huawei/HiSilicon extensions. [The public vendor-parameter API](https://developer.android.com/reference/android/media/MediaCodec) is safe to use for discovery.

I found no public Huawei/HiSilicon decoder parameter that can truthfully be named as a low-latency switch. Do not guess keys such as `vendor.hisi.*`; only act on parameters returned by the actual codec.

### What will not help

- **Tunneled playback:** designed around an `AudioTrack` hardware-sync clock or tuner clock and a separate tunneled decoder/HWC path. It can deliberately wait for the playback clock and is unsuitable for this video-only interactive stream. [AOSP tunneling design](https://source.android.com/docs/devices/tv/multimedia-tunneling).
- **TextureView:** adds composition compared with the current SurfaceView path.
- **Software decoding:** loses the hardware decoder and adds copies/CPU work.
- **Asynchronous callbacks:** no documented latency advantage over the existing continuously draining thread.
- **`Surface.setFrameRate(120)`:** only a mode/cadence hint and cannot override Huawei’s confirmed 60 Hz policy.

## 3. Encoder possibilities

The current configuration in [Encoder.cpp](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Encoder.cpp:243>) is already strong:

- Async hardware MFT.
- `MF_LOW_LATENCY`.
- `CODECAPI_AVLowLatencyMode=TRUE`.
- CBR at the measured safe bitrate.
- Zero B-frames.
- Fastest `QualityVsSpeed`.
- Rolling intra refresh.
- Long GOP.

`CODECAPI_AVLowLatencyMode` specifically requires that the encoder avoid sample delay from reordering and that one input sample produce one output sample. [Microsoft’s low-latency property contract](https://learn.microsoft.com/en-us/windows/win32/medfound/codecapi-avlowlatencymode).

### Low-cost remaining hint

`CODECAPI_AVEncCommonRealTime=VARIANT_TRUE` is not currently set. It tells the MFT that real-time encoding performance is required. [Microsoft documents the property here](https://learn.microsoft.com/en-us/windows/win32/codecapi/avenccommonrealtime-property).

At a measured 2–3 ms encode time, expect no meaningful median improvement. It may reduce a scheduling tail.

### Slice/row streaming

The real controls are:

- `CODECAPI_AVEncSliceControlMode=2`
- `CODECAPI_AVEncSliceControlSize=<macroblock rows per slice>`

Mode 2 defines slice size in macroblock rows. [Microsoft slice-control documentation](https://learn.microsoft.com/en-us/windows/win32/medfound/codecapi-avencslicecontrolmode).

Intel’s archived Media SDK release notes confirm that Skylake’s H.264 hardware can generate slices aligned to macroblock rows. [Intel’s Skylake H.264 notes](https://github.com/Intel-Media-SDK/MediaSDK/blob/master/doc/mediasdk_release_notes.md). That confirms hardware bitstream structure—not incremental Media Foundation output.

The likely blocker is the MFT interface. `IMFTransform::ProcessOutput` can return another sample only if it signals `MFT_OUTPUT_DATA_BUFFER_INCOMPLETE`; otherwise the application gets one completed access unit. [The ProcessOutput contract](https://learn.microsoft.com/en-us/windows/win32/api/mftransform/ne-mftransform-_mft_output_data_buffer_flags).

Therefore:

- First call `ICodecAPI::IsSupported` and `GetParameterRange`.
- Try perhaps 8–16 macroblock rows per slice.
- Inspect whether multiple output samples become available for one input and whether the first arrives before full-frame completion.
- If the MFT still returns one complete access unit, stop. More slices then add NAL overhead without reducing first-byte latency.
- If it does produce incremental output, transmit each slice immediately. On Android, queue intermediate chunks with `BUFFER_FLAG_PARTIAL_FRAME`, with the final slice completing the frame—but only if `FEATURE_PartialFrame` is advertised.

Even in the successful case, the decoder cannot display an incomplete H.264 picture. The saving is only overlap between the latter part of a 2–3 ms encode, transport and decoder admission: approximately 1–2 ms, not one 16.7 ms frame.

### Rate control, references and GOP

`LowDelayVBR` and `GlobalLowDelayVBR` are real values in `eAVEncCommonRateControlMode`. [Microsoft rate-control enumeration](https://learn.microsoft.com/en-us/windows/win32/api/codecapi/ne-codecapi-eavenccommonratecontrolmode). They constrain buffering behavior, but they do not guarantee earlier MFT output. Your existing `AVLowLatencyMode`, high-bitrate CBR and 2–3 ms result leave little delay to remove.

I would not change the current rate control unless slice output first proves useful. The previous 12 Mbit/s motion spikes demonstrate the risk.

Likewise:

- `CODECAPI_AVEncVideoMaxNumRefFrame=1` reduces DPB usage but does not remove display reordering when B-frames are already zero.
- A shorter GOP creates IDR spikes and does not lower ordinary P-frame latency.
- Disabling CABAC may save a fraction of a millisecond while increasing bitrate; hardware decode should make its tablet benefit negligible.
- A smaller HRD/VBV buffer affects rate conformance, not the already enforced one-input/one-output behavior.

## 4. Transport

TCP is not currently a meaningful median-latency cost.

Both endpoints already use `TCP_NODELAY`, including the Windows side in [Protocol.cpp](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Protocol.cpp:83>). The measured send cost is only 0.28 ms. TCP is full duplex, so PC→tablet video cannot head-of-line block tablet→PC pen input.

TCP’s remaining weakness is loss recovery: one missing segment temporarily holds later video bytes. Replacing it with UDP only helps loss-induced tail latency.

### Why QUIC is not a shortcut

QUIC streams remain reliable and ordered inside each stream; missing data still blocks that stream. [RFC 9000](https://www.rfc-editor.org/rfc/rfc9000.html). QUIC DATAGRAM provides unreliable messages without retransmission, but that is effectively a more complex UDP datagram transport. [RFC 9221](https://www.rfc-editor.org/rfc/rfc9221.pdf).

An unreliable video path would require:

- Frame/slice sequence numbers.
- Discarding incomplete access units.
- Loss detection.
- Recovery at the next usable intra-refresh region or forced IDR.
- Optionally FEC.
- Keeping control and pen events on reliable TCP.

Because H.264 P-frames reference earlier pictures, arbitrary frame loss can corrupt every later frame until recovery. On a clean local link, expected average saving is zero. Do not replace TCP now.

### Direct USB without adb

A simpler experiment is direct USB tethering: let Windows and the tablet form an IP link over USB, then use the existing direct TCP socket rather than `adb reverse`. Huawei documents USB tethering—including sharing an existing Wi-Fi network—on HarmonyOS MatePad devices, but the published product list I found covers MatePad Pro, not this exact MatePad 11.5 SKU. Huawei also warns that a missing settings item means the feature is unsupported. [Huawei’s HarmonyOS MatePad instructions](https://consumer.huawei.com/uk/support/content/en-gb15777495/).

If the menu exists on this tablet, it is a nearly free way to bypass adb and remove RF jitter. It cannot save much median latency because Wi-Fi send is already 0.28 ms.

If tethering is absent, Android Open Accessory is the public direct-USB alternative. AOA exposes paired USB bulk endpoints after device re-enumeration. [AOA protocol specification](https://source.android.com/docs/core/interaction/accessories/aoa) and [Android accessory API](https://developer.android.com/develop/connectivity/usb/accessory). It needs a Windows USB host implementation and exact HarmonyOS accessory support, so its development cost is unjustified for an expected near-zero median gain.

## 5. Input injection

`InjectSyntheticPointerInput(PT_PEN)` is the correct lowest-complexity public Windows API. PT_PEN permits exactly one injected contact, so the current per-sample injection is expected. [Microsoft’s API contract](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-injectsyntheticpointerinput).

There is no documented faster user-mode Windows Ink injection API.

### New fidelity API

The current Windows 11 API `CreateSyntheticPointerDevice2` can bind a PT_PEN device directly to an `HMONITOR` and provide its physical size in himetric units through `SYNTHETIC_DEVICE_CREATION_PARAMS`. [Microsoft’s current Windows 11 structure](https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-synthetic_device_creation_params).

This is useful for:

- Cleaner virtual-monitor mapping.
- Physical-size-aware coordinate behavior.
- Avoiding manual virtual-desktop-origin logic.
- Better device fidelity.

It does not shorten the injection path.

The existing `POINTER_PEN_INFO` path can also carry tilt and rotation if the MatePad reports those axes. The current injector only sets `PEN_MASK_PRESSURE` in [InputInjector.cpp](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/InputInjector.cpp:89>). Again, that improves brush fidelity, not latency.

### Why a virtual HID pen is not faster

VHF would require a separate signed KMDF driver submitting pen HID reports with `VhfReadReportSubmit`. VHF uses HIDclass and buffers reports by default. [Microsoft’s VHF architecture](https://learn.microsoft.com/en-us/windows-hardware/drivers/hid/virtual-hid-framework--vhf-).

That adds a kernel driver and HID stack; there is no evidence it is faster than the current User32 pointer injection. Build it only if a target application requires a physical HID identity or richer HID usages—not for latency.

Thread priority on the Android input writer or Windows reader could reduce rare scheduling stalls, but Android explicitly warns that excessive priority can preempt UI/RenderThread and cause dropped frames. It cannot repair the observed 16 ms gap when that gap originates below the application.

## 6. Structural option: an authoritative ink-correction plane

This is the only remaining architecture with potential to remove most of the 9–13 ms encode/decode subtotal for the pixels that matter.

Use `IddCxSwapChainGetDirtyRects` to identify changed regions, then send small stroke-adjacent tiles through a separate low-overhead path:

```text
Local predicted ink: immediate, already implemented
        ↓
Small authoritative Fresco tile: fast correction plane
        ↓
Full H.264 frame: eventual reconciliation
```

`IddCxSwapChainGetDirtyRects` exposes the current frame’s changed rectangles directly. [Microsoft dirty-rectangle API](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxswapchaingetdirtyrects).

A small raw or rapidly compressed tile could bypass full-frame H.264 encode and MediaCodec decode, then be drawn into the existing tablet overlay. Best-case net saving for the authoritative brush correction is perhaps 5–10 ms after tile extraction, transport and upload costs.

This is high risk because:

- Fresco/DWM may mark a much larger region than the visible stroke.
- GPU→CPU readback can erase the saving.
- Tiles need ordering, alpha correctness and reconciliation with later H.264 frames.
- A generic local stroke cannot reproduce Adobe’s private brush engine.
- It does nothing for the first visible mark, because local prediction already supplies that mark.

The idea is nevertheless structurally credible. RDP uses delta detection, caching and content-specific codecs rather than treating every screen update identically. [Microsoft’s RDP graphics architecture](https://learn.microsoft.com/en-us/azure/virtual-desktop/graphics-encoding). Astropad publicly describes LIQUID as a tiled/multi-codec design where loss is localized to small tiles and drawing uses a different path from full-motion video. [Astropad’s LIQUID description](https://astropad.com/blog/liquid/). These are architectural signals, not reusable implementations.

SuperDisplay only publicly confirms a proprietary Windows driver, USB display and pressure-sensitive pen support; it discloses no actionable capture/codec details. [SuperDisplay press release](https://superdisplay.app/media/superDisplay%20Press%20Release%202020-07-28.pdf).

## Explicitly rejected

- **Windows Graphics Capture:** still captures the composed output from outside the driver. It cannot beat owning the original IddCx surface.
- **D3D12 capture/encode:** IddCx 1.11 adds D3D12 swap-chain surfaces only on Windows 11 26H1 and is documented as prerelease. D3D12 surface access does not imply HD 530 video-encode support. [IddCx 1.11](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1-dot-11-updates). D3D12 video encoding requires explicit driver-reported `CheckFeatureSupport`; a Gen9 legacy driver is overwhelmingly unlikely to expose it. [D3D12 video encoding](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/video-encoding-d3d12).
- **AV1, VP9 encode:** no relevant Gen9 encode path; software encoding would be slower.
- **HEVC, oneVPL, Media SDK migration, lower bitrate, 120 Hz, three-stage threading:** already ruled out by the supplied measurements.
- **More B-frames, lookahead or reference frames:** increase reordering/analysis or provide no latency benefit.
- **Shorter GOP:** adds IDR spikes; rolling refresh plus no B-frames is better.
- **Tunneled Android playback:** clock-synchronized playback facility, not an interactive immediate-present facility.
- **TextureView or software decode:** additional composition/copies.
- **QUIC streams:** still reliable/in-order; more stack without a useful median gain.
- **Wholesale UDP conversion:** improves only loss tails and makes H.264 recovery harder.
- **VHF for speed:** more layers and driver risk, with no evidence of lower latency.
- **Lower virtual resolution:** already available in the driver and trades fidelity for reduced work; it does not remove either 60 Hz boundary.
- **Adopting RDP wholesale:** its mixed codecs and caching primarily reduce bandwidth/encode cost, while this pipeline is neither bandwidth- nor encoder-bound.

## Recommendation

The rational order is:

1. Move BGRA→NV12 acquisition into IddCx and remove Desktop Duplication, preferably through a shared NV12 ring first.
2. Upgrade that driver path to IddCx 1.9 and use real-time GPU priority only for its short processing context.
3. Add codec-capability and vendor-parameter enumeration on the MatePad.
4. Run a bounded Intel-MFT slice-output capability probe; abandon it immediately if `ProcessOutput` remains one complete access unit.
5. Use direct USB tethered IP only if the setting exists on this exact tablet.
6. Consider a dirty-tile correction plane only if authoritative Fresco-brush settling—not first local ink—is still visibly objectionable.

The honest expected result from conventional optimization is a few milliseconds and better tails. A major improvement requires either changing the 60 Hz hardware or reproducing Adobe’s brush locally; both are outside the permitted solution space.
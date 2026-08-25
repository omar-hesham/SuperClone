# SuperClone latency research brief

Grounded in the actual code (`MF_LOW_LATENCY`, `AVLowLatencyMode`, CBR, B=0, intra-refresh in WindowsServer/Encoder.cpp:247-299; `TCP_NODELAY` in Protocol.cpp:83; `KEY_LOW_LATENCY`, `KEY_PRIORITY`, `KEY_OPERATING_RATE` in VideoDecoder.kt:43-47). You've already spent the cheap wins. Here is what's left, ranked.

---

## The budget, first — because it constrains everything

Worst-case photon chain at 60Hz locked:

| Segment | Mean | Worst | Controllable? |
|---|---|---|---|
| Touch → Fresco presents frame containing new ink | ~8.3ms | 16.7ms | No (app's vsync) |
| DWM latches that frame | ~8.3ms | 16.7ms | No |
| Capture delivery (duplication latches same composition) | ~0 | +16.7ms tail | Partly |
| Encode + net | 3.3ms | 3.3ms | Already floor |
| Decode submit→surface | ~8.5ms | 10ms | ~2ms |
| Tablet SF latch of decoded frame | ~8.3ms | 16.7ms | No (vsync) |
| Panel scanout | ~8.3ms | 8.3ms | Only via 120Hz |

Mean ≈ **38–40ms**, worst ≈ **70ms**. Two segments dominate and neither is encode/capture/transport: the two vsync waits on the tablet and Fresco/DWM's vsync on the PC. **Without touching the 60Hz lock, the honest achievable gain is ~4ms mean / ~18ms tail. The pipeline is near its floor.**

---

## Ranked recommendations

### 1. Attack the 60Hz lock from outside the app — the only >8ms lever
You established `preferredDisplayModeId` reaches SurfaceFlinger (`sf: 120`) and the vendor frame-rate manager clamps to 60 at HWC policy level. That means the block is *policy*, not capability — and policy lives in system settings/props you can probe over adb, outside your APK. Worth exactly one day of experiments:
- `adb shell dumpsys display` / `dumpsys SurfaceFlinger` — enumerate whether 2456×1600@120 is a real supported mode on this unit (MatePad 11.5 panels are 120Hz-native).
- Known EMUI/HarmonyOS knobs to test empirically (names vary by build, all **unverified**): `settings put system hw_refresh_rate`, `user_refresh_rate`, `persist.sys.max_refresh_rate`, and Huawei's smart-refresh/game-mode entries. If any flips `final refresh rate 60 → 120`, you save ~8ms mean and ~12ms worst on the last two rows, *and* halve your motion-prediction horizon error, which improves local-ink accuracy multiplicatively.
- Cheap app-side complement regardless: call `Surface.setFrameRate(60f, FRAME_RATE_COMPATIBILITY_FIXED)` on the video SurfaceView so SF never mid-stroke mode-switches or inserts an extra latch.

**Payoff: up to −8ms mean, −12ms worst. Effort: hours. Confidence: low on the specific prop names, high that it's the only big number left.**

### 2. Decoder selection + vendor low-latency keys on the tablet
`MediaCodec.createDecoderByType(mime)` (VideoDecoder.kt:49) takes the default codec. On this Snapdragon/HarmonyOS base there may be multiple AVC decoders (`c2.qti.avc.decoder`, `c2.android.avc.decoder`, possibly an OMX legacy one). Enumerate `MediaCodecList`, instantiate each explicitly, measure submit→surface. Additionally, `KEY_LOW_LATENCY` on API 30 is mapped by some QTI C2 codecs only when combined with realtime priority ordering — you have that — but some builds expose a separate vendor key (QTI family historically `"vendor.qti-ext-dec-low-latency.enable"`, HiSi `"vendor.hisi.*.low-latency"`). Blind-setting unknown keys throws; iterate `codecInfo.getSupportedFeatures()`/capabilities and probe.

Also test decoding the stream as **HEVC on the tablet** even though HEVC *encode* lost: the decode-side cost balance is independent and QTI HEVC decoders are often lower-latency than AVC ones.

**Payoff: 0–2ms of the 7–10ms; the rest of that figure is the SF latch you can't remove. Effort: half a day. Confidence: medium.**

### 3. Kill the adb tunnel: USB Accessory Mode (AOAv2) bulk transport
Your own measurement — Wi-Fi ≥ USB — proves adbd is the constraint, not USB. `adb reverse` costs you: adbd daemon hop → TCP over loopback on-device → adb protocol muxing on host. USB Accessory Mode replaces all of it: PC-side WinUSB control-transfer handshake (AOA v2, no driver install, no root), tablet app receives the accessory via `UsbManager` intent and gets raw bulk endpoints. Same reliability as USB, minus the tunnel. Keep adb/Wi-Fi transports as fallback.

**Payoff: removes the 1–3ms jitter/tail component that made USB lose to Wi-Fi; restores USB as the low-latency link. Effort: moderate (new PC WinUSB path + one Kotlin transport). Confidence: medium-high that it beats current adb path; the *median* gain is small — this is a tail-latency fix.**

### 4. UDP + FEC on Wi-Fi — conditional
Send is 0.28ms and `TCP_NODELAY` is set; TCP's only penalty here is head-of-line blocking under loss. If your p99 frame-delivery time on Wi-Fi shows loss-induced spikes, a UDP path with simple forward error correction (e.g., XOR-parity groups or a tiny Reed-Solomon layer) caps tail latency. Otherwise skip — median gain is zero. QUIC/WebRTC: heavy machinery, no additional mechanism you need.

### 5. Stroke-geometry side channel — the structural move competitors use
SuperClone is unusual in that **it owns ground-truth pen samples** — you inject them. Astropad/Duet-class products feel instant because the client renders authoritative ink locally and video only carries background/fill catch-up. You already have half of this (`InkFrontBuffer.kt`). The remaining gap is that your local echo is *predicted*, not authoritative. Option: transmit the actual stroke geometry alongside video and render it tablet-side with brush-parameter matching, demoting video to background-only. This converts pen-to-ink latency into pure tablet-local rendering (<16ms) and makes the entire PC pipeline latency-irrelevant for perceived performance.

This is a product-scope decision, not a pipeline patch — brush fidelity against Fresco's renderer is a long tail (wet-media blending will never match perfectly). Flagged accordingly.

### 6. Virtual HID pen driver instead of `InjectSyntheticPointerInput` — robustness, not latency
The alternative (DMF `VirtualHidMini` / Microsoft's `vhidpen` sample) delivers reports down the normal HID stack as a real pen device. Latency delta is ≈0 (<1ms; injection and HID both land on the input pipeline before Fresco's next vsync, which dominates). Real gains: hover/in-range reporting, tilt, proper palm-rejection classification, immunity to UIPI/injection quirks. Do it for fidelity, not ms. One micro-check today: confirm your injector thread injects immediately per sample at 240Hz (not coalesced/batched) and runs at realtime priority — batching would show as your measured 16ms inter-arrival gaps.

---

## Considered and rejected — with reasons

- **Slice-level / row-level encode output ("bytes leave before frame completes"): rejected as unreachable on your stack.** `CODECAPI_AVEncSliceControlMode`=2 (slice-per-MB-row) is accepted by Gen9's QSV H.264 and buys internal parallelism (maybe 3ms→2ms), but Media Foundation's async MFT model emits **whole-frame output samples** — there is no partial-drain API, so early-byte-out simply doesn't exist through MF. Early slice output is an NVENC/AMF feature class; Intel exposes nothing equivalent through either MF or libmfx. Net available: ≤1ms. Not worth it.
- **Intel Media SDK (libmfx) directly:** one correction to your constraints — classic Media SDK API 1.x **does** support Gen9/Skylake (that was its flagship generation; it was *oneVPL* that dropped Gen9). It would install with the legacy 27.20.x driver branch. But since it offers no early-output mechanism (see above), it saves nothing over your current MF path. Correctly rejected, wrong reason.
- **Pulling frames from inside your own IddCx driver instead of DuplicateOutput:** mechanically possible — `IddCxSwapChainReleaseAndAcquireBuffer` hands you DWM-composed surfaces in WUDFHost. But the cadence is identical to duplication: both deliver post-DWM-composition at the same VSync. You'd trade `AcquireNextFrame`'s queue hop (<1ms, occasionally one frame when accumulated-frames protection kicks in) for a cross-process shared-handle + keyed-mutex handoff out of WUDFHost (~0.2–0.5ms GPU per frame) plus losing dirty-rect metadata. **Expected net: ±0–1ms. Only revisit if telemetry shows periodic +16ms capture hitches.**
- **Tunneled playback on the tablet:** requires surface ownership transfer to the codec/composer and is designed around audio-video sync; it conflicts with your `CanvasFrontBufferedRenderer` overlay stack, and OEM support for tunneling on this HarmonyOS base is doubtful. Rejected.
- **Partial-frame decode:** not exposed through Android's `MediaCodec` API on any Android 12 implementation. Rejected.
- **Windows.Graphics.Capture / GameDVR capture:** identical DWM-latch timing to DXGI duplication; adds border-cursor suppression plumbing. No gain.
- **Bypassing DWM (IndependentFlip, DisplayAffinity tricks):** impossible for content on a virtual display — DWM must compose it for your IddCx monitor to see it. Rejected.
- **Encode resolution reduction / ROI encoding:** saves ≤1ms of an already-cheap encode and destroys pen-line crispness, which is the product. Rejected.
- **HEVC encode, oneVPL, threaded pipeline, bitrate, release builds:** confirmed by your measurements; nothing to add.

---

## Bottom line

Blunt version: **capture, encode, and transport are done — they sum to under 6ms and contain no recoverable milliseconds.** The remaining latency lives in three vsync waits you don't own and one vendor policy you might. Ranked action list: (1) spend a day probing the 120Hz lock from adb — it's the only double-digit millisecond item; (2) half-day decoder bake-off with explicit codec names; (3) AOA accessory transport to retire adbd; (4) decide strategically on the stroke side-channel, which is how you escape the physics entirely rather than shave it.
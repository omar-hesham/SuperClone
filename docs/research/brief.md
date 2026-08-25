# Research brief: what technology could further cut latency in SuperClone, on hardware we already own

You are researching, not implementing. Do not write code and do not modify the
repository. Produce a written technical answer.

## The system

SuperClone (repo at the `--cd` path) turns a Huawei MatePad 11.5 tablet into a
third display and pen tablet for a Windows 11 PC. The use that matters is
drawing in Adobe Fresco. **Pen-to-ink latency is the only metric that counts.**
Video smoothness is already acceptable.

Pipeline today:

```
PC:  DXGI Desktop Duplication -> D3D11 VideoProcessor BGRA->NV12
     -> Intel Quick Sync H.264 (async Media Foundation MFT)
     -> typed TCP -> USB (adb reverse) or Wi-Fi (direct socket, port 8081)

Tablet: MediaCodec -> SurfaceView, plus local ink drawn through
        androidx.graphics CanvasFrontBufferedRenderer with motion prediction

PC:  InjectSyntheticPointerInput (PT_PEN, real pressure)
```

## The hardware, which is FIXED

- **PC:** Dell Precision 7720. **Intel HD 530 (Skylake, Gen9) iGPU** does all
  encoding via Quick Sync. An NVIDIA Quadro P3000 exists but is **disabled and
  must stay disabled** — enabling it makes `DuplicateOutput` return
  `DXGI_ERROR_UNSUPPORTED` from *every* adapter including Intel, killing capture
  entirely. Assume Intel-only.
- **Tablet:** MatePad 11.5, HarmonyOS on an Android 12 base, 2456x1600 panel,
  **locked to 60Hz by Huawei's vendor frame-rate manager** (our
  `preferredDisplayModeId` request reaches SurfaceFlinger, which reports
  `sf: 120`, and the vendor layer then logs `final refresh rate 60`). Not
  changeable from the app.
- **Link:** USB via adb, and 5GHz Wi-Fi. Both measured; Wi-Fi is equal or
  slightly better because adb's tunnel is the constraint, not USB.

No new hardware. No paid services. Solutions must work on the above.

## Current measured costs (do not re-measure, take these as given)

| Stage | Cost |
|---|---|
| Pen samples on the wire | 240/s, worst inter-arrival gap 16ms |
| Capture (DXGI) | 60/s, zero timeouts |
| Encode (Quick Sync H.264) | 2-3ms |
| Send | 0.28ms |
| Tablet: decoder submit -> surface | 7-10ms |
| Tablet display | 60Hz vendor-locked |

## Already settled by measurement — do NOT propose these

- **HEVC is slower here**: 2.5-5.1ms vs H.264's 2.2-2.3ms, tested with Intel's
  H265 MFT confirmed active. Gen9's HEVC path is hybrid.
- **oneVPL / Intel Media SDK**: do not support Gen9, discontinued.
- **A three-stage threaded pipeline**: built, measured slower (43 -> 27 fps).
- **Bitrate**: already raised to ~42 Mbit/s after measuring that 12 Mbit/s made
  encode 197ms on high-motion frames vs 3.6ms at 45 Mbit/s. Not bandwidth-bound.
- **120Hz on the tablet**: blocked by the vendor, confirmed at log level.
- **Front-buffered rendering + motion prediction on the tablet**: already
  implemented (`InkFrontBuffer.kt`).
- **Release vs Debug builds**: no difference, the work is GPU-bound.

## The question

**What current technology — API, protocol, codec feature, OS facility, library,
or technique — could further reduce pen-to-ink latency on exactly this hardware,
that we are not already using?**

Search widely and current. Consider at minimum, and go beyond:

1. **Capture:** anything better than DXGI Desktop Duplication on Gen9 for a
   virtual display we own the driver for. We wrote the IddCx UMDF2 driver — can
   we take frames from inside it and skip duplication entirely? What does that
   actually cost (UMDF2 process boundary, shared surfaces, keyed mutexes)?
2. **Encode:** Quick Sync features on Gen9 we may not be using — slice-level or
   row-level output so bytes leave before the frame finishes, low-delay
   rate-control modes, reference/GOP structures that cut encode-to-first-byte.
3. **Transport:** is TCP costing us? Anything that would beat it here for a
   latency-sensitive stream on a link that is not bandwidth-constrained.
4. **Tablet decode/present:** anything beyond a dedicated drain thread and front
   buffer rendering. Low-latency decoder modes, tunneled playback, partial-frame
   decode, vendor extensions on a HiSilicon/Kirin decoder.
5. **Input:** anything better than `InjectSyntheticPointerInput` for getting pen
   events into Windows apps with lower latency or better fidelity.
6. **Anything structural** we are missing — a different decomposition of the
   problem that a product like SuperDisplay, Duet, Astropad, or a remote-desktop
   stack uses and we do not.

## What a good answer looks like

- **Ranked** by (expected latency saved) / (risk and effort). Numbers where you
  have them.
- **Name real APIs, flags, classes, specs.** "Use a faster codec" is worthless;
  "`CODECAPI_AVEncSliceControlMode` with slice-based output lets bytes leave the
  encoder before the frame completes, saving up to one frame interval" is useful.
- **Say explicitly what will NOT work on Gen9 / HarmonyOS / this setup and why**,
  including anything you considered and rejected. Rejections are as valuable as
  recommendations.
- **Flag your confidence.** Mark anything you are inferring rather than
  confirming, so it can be verified before it costs anyone a day.
- Be blunt. If the honest answer is that this pipeline is near its floor and the
  remaining latency is physics, say so and show the budget that proves it.

Answer in English. Structure it. Length is not a virtue — density is.

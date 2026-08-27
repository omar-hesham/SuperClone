# Research Brief: Reverse Mirror & Tablet Control

## Question 1: Controlling the tablet FROM the PC

To inject clicks, drags, and text into a non-root HarmonyOS 3 / Android 12 device, the privilege boundary is absolute.

**Ranked Injection Paths:**

1. **Primary: `scrcpy` approach (adb shell `app_process` jar)**
   - **How it works:** A compiled `.dex`/`.jar` is pushed to the device and executed by the PC using `adb shell app_process`. It runs under the `shell` uid (2000), which has the `INJECT_EVENTS` permission required to call `InputManager.injectInputEvent` via reflection.
   - **Embedding:** Our existing Android app *cannot* host this directly because normal app uids are denied `INJECT_EVENTS`. It must be a separate jar pushed and started by the Windows server via adb every time (or kept alive as a daemon).
   - **HarmonyOS:** Shell uid generally bypasses Huawei's injection allowlists, making this the only reliable low-latency path.
   - **Wi-Fi:** This absolutely requires `adb tcpip 5555` to be active. If the tablet reboots or adb over Wi-Fi is disabled, this path is dead until re-provisioned via USB.
   - **Latency:** Excellent. Instantaneous coordinate injection suitable for fast dragging.

2. **Fallback: AccessibilityService in our own app**
   - **How it works:** The app requests Accessibility privileges. Taps and swipes are dispatched via `AccessibilityService.dispatchGesture`. Text via `ACTION_SET_TEXT`.
   - **Wi-Fi:** Works perfectly over plain Wi-Fi; zero adb required.
   - **Latency & Reliability:** Poor. `dispatchGesture` is asynchronous, routed through the system server, and rate-limited. Expect 50-150ms of input lag and choppy updates during continuous drag (canvas panning, sliders). Furthermore, Huawei's aggressive battery management frequently kills or suspends Accessibility services, forcing the user to manually re-enable it in Settings.

3. **Dead Ends:**
   - **Device Owner / DPC APIs:** Not designed for arbitrary, high-frequency coordinate injection.
   - **/dev/uinput:** Requires ROOT. Dead on non-root.
   - **Huawei Multi-screen Collaboration:** Proprietary, undocumented, requires Huawei PC Manager and Bluetooth handshakes. 

**Recommendation:** Build the adb `app_process` jar as the primary low-latency path, gated on adb availability. Provide AccessibilityService strictly as a fallback for Wi-Fi scenarios where adb is absent, but warn the user about drag latency.

---

## Question 2: The three selectable modes

**2. High-quality fullscreen low-latency mode ("monitor for the tablet")**
- **Changes vs today:** Resolution must bump to native 2456x1600. Bitrate must scale proportionally (if 1080p is 50Mbit/s, 2456x1600 needs 80-100 Mbit/s for pristine quality). The PC UI should enter borderless fullscreen.
- **PC Decode Budget & QSV Safety:** Software decoding (MF) H.264 at 2456x1600@60fps on a Skylake HD 530 will cost significant CPU cycles and risk starving the primary forward pipeline. **Hardware decode (QSV) is safe and mandatory here.** On Intel Gen9, the Multi-Format Codec Engine (MFX) handles decode and encode via separate, dedicated fixed-function blocks. Reverse QSV decode will not starve forward QSV encode.

**3. Tablet as Windows camera**
- **Smallest correct path:** ReverseVideoReceiver's NV12 output -> Direct memory copy into a DirectShow Softcam filter's shared memory buffer. (Avoid `MFCreateVirtualCamera` on Win10 19045).
- **Zero-renegotiation front/back switch:** Do *not* destroy the `MediaCodec` encoder. Tear down the `Camera2` capture session, open the new camera, and map its `Surface` to the existing encoder's input.
  - If front/back resolutions differ: The encoder *must* be reconfigured, which forces new SPS/PPS (CSD) negotiation with the PC.
  - If resolutions match (or are cropped/padded to match before encoding): Swap the Surface producer and explicitly request an IDR frame via `MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME`. The PC decoder recovers instantly without renegotiating format changes.

---

## Question 3: The distortion bug

**Diagnosis:**
The tablet's network queue dropped a non-IDR frame (P-frame/B-frame) due to pressure. The PC decoder missed this reference frame, but continued decoding subsequent P-frames by predicting from an older, incorrect history buffer. This causes visual smearing/artifacts that persist until the next IDR frame resets the prediction chain (up to 2 seconds later given the 120-frame GOP).

**Correct Fix Set (Ranked by Value/Effort):**

1. *(Confirmed)* **REV_REQUEST_IDR (High Value / Low Effort):** When the PC receiver detects a sequence number gap, it immediately sends a `MSG_REV_REQUEST_IDR` control message. The tablet receives this and sets `PARAMETER_KEY_REQUEST_SYNC_FRAME` on the encoder. This limits the smear duration to a single round-trip time.
2. *(Confirmed)* **Drop-until-IDR (High Value / Low Effort):** The PC receiver must drop all incoming frames following a sequence gap until it sees a new IDR frame. Showing a frozen frame for a fraction of a second is vastly superior to showing corrupted smearing.
3. *(Inferred)* **Bitrate Mode (Medium Value / Low Effort):** The encoder emitted 10.8 Mbit/s instead of the targeted 6 Mbit/s because Huawei's hardware encoders often default to loose VBR or ignore targets entirely under high entropy. `ReverseCapture.kt` must explicitly request `MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR` via `KEY_BITRATE_MODE`.
4. *(Confirmed)* **Shorter GOP (Low Value / Low Effort):** Reducing GOP to 0.5s or 1s reduces the maximum theoretical smear duration, but lowers overall video quality at a given bitrate due to frequent large I-frames.

**Recommendation:** Implement 1 and 2 immediately. They solve the actual problem.

---

## Question 4: Protected video shows BLACK on the PC

**Diagnosis:**
This is confirmed to be `FLAG_SECURE` and Android's DRM enforcement (Widevine L1). The OS compositor intentionally blanks out secure surfaces when captured via `MediaProjection` to prevent screen recording of protected content (Netflix, banking apps).

- **Root requirement:** There is **no legitimate way** to capture secure surfaces without root. Protected video is decoded directly to secure hardware memory planes that the OS compositor cannot read back. Do not attempt to bypass this.
- **App Detection:** The tablet app **cannot detect this**. `MediaProjection` silently yields black pixels for the obscured region. There is no API callback or flag indicating that a secure surface is currently being hidden. Therefore, an automated "this content is protected" overlay cannot be reliably implemented.
- **Mode distinction:** This matters heavily. Camera mode (Q2.3) uses `Camera2` directly feeding the encoder; it bypasses the OS compositor and `MediaProjection` entirely. Camera frames are not secure content, so they mirror perfectly. The blackout strictly affects `MediaProjection` modes (View-only, Monitor) when a DRM app is foregrounded.

**The Honest Boundary & UI Communication:**
- **Mirrors:** Non-DRM apps, browser video, camera feeds, UI.
- **Fails (Black):** Netflix, Prime Video, secure banking apps.
- **Communication:** Since the app cannot detect the blackout, the PC dashboard must carry a static disclaimer or tooltip: *"Black screens during video playback are caused by Android DRM protection and cannot be mirrored."*

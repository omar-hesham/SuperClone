# Research brief: PC-side control of the tablet, three-mode UX, and the reverse distortion

You are researching, not implementing. Do not modify the repository. Read docs/HANDOVER.md
and docs/plans/2026-08-27-reverse-screen.md first. State of the world as of tonight:

- Reverse mirror WORKS end to end: tablet MediaProjection -> H.264 (~59.6fps, ~10.8 Mbit/s,
  1280x800) -> USB -> PC software MF decoder -> "SuperClone - Tablet" window. Forward drawing
  path unaffected (gated). HELLO v2 with roles, DeviceId, USB-provisioned pairing token, and
  a SessionRegistry with independent forward/reverse slots is in production code on branch
  reverse-foundation.
- Tablet: Huawei MatePad 11.5, HarmonyOS 3 on Android 12 base (API 31), NOT rooted, adb
  available over cable. PC: Windows 10 19045, Intel HD 530.

## Question 1 - controlling the tablet FROM the PC (the crux)

Omar wants to click/drag/type INTO the tablet from the PC window (like scrcpy does). Rank the
real injection paths for a NON-ROOT Android 12 / HarmonyOS device:

a) scrcpy's approach: a server jar pushed via adb, run with app_process under the shell uid,
   calling InputManager.injectInputEvent via reflection. We already manage adb (tunnel,
   version-gated install). What exactly does this take to embed in OUR client/server pair -
   can our existing Android app host it, or must it be a separate dex started by the PC via
   adb shell every session? What breaks on HarmonyOS (Huawei's injection allowlists,
   INJECT_EVENTS enforcement)? What happens over Wi-Fi when no adb is present - adb over
   Wi-Fi (port 5555) as a requirement, or fall back to accessibility?
b) AccessibilityService in our own app: dispatchGesture for taps/swipes, setText/IME for
   text. No adb needed, works over Wi-Fi, but gestures are async/rate-limited and Huawei
   battery management kills services. Real-world latency and reliability for continuous
   drag (scrolling a canvas, dragging a slider)?
c) Anything else real (Device Owner / DPC APIs, Huawei-specific PC-mode protocols, MediaTek
   /dev/uinput - say clearly what is dead on non-root).

Recommend ONE primary + one fallback, with concrete latency expectations for drag gestures.

## Question 2 - the three selectable modes (PC dashboard AND tablet app)

1. View-only mirror (exists).
2. High-quality fullscreen low-latency mode - "a monitor for the tablet". What should change
   vs today: resolution to native 2456x1600? bitrate? fullscreen borderless window? What
   does the PC decode budget look like (software MF at 2456x1600@60 vs hardware QSV decode -
   remember forward encode owns QSV; decode block is separate on Gen9, is hardware decode
   actually safe here)?
3. Tablet as Windows camera (front/back switchable live): our earlier plan chose a vendored
   softcam-style DirectShow filter fed by shared memory (docs/research/findings-plan-review-*
   settled softcam over UnityCapture; MFCreateVirtualCamera is unavailable on Win10 19045).
   With the reverse transport now REAL, what is the smallest correct path from
   ReverseVideoReceiver's NV12 output into a DirectShow filter, and how do we switch
   front/back with zero renegotiation (Camera2 dual open? close/reopen with cached CSD +
   IDR? keep encoder alive and swap the input Surface producer)?

Mode switching must be available from BOTH the PC dashboard and the tablet UI, over the
existing control messages (MSG_SELECT_DISPLAY pattern, MSG_REV_CONTROL exists).

## Question 3 - the distortion bug (real, observed tonight)

Playing a YouTube video on the tablet, the PC window showed distortion/artifacts after a
while. Facts: tablet-side queue drops non-IDR first under pressure (by design); the 120s
gate showed 3533 presented of 3601 sent (68 dropped); GOP is 2s; there is no REQUEST_IDR
from PC to tablet today; receiver claims to keep a "newest complete decodable boundary".
Diagnose the likely chain (dropped reference frames -> prediction from missing refs ->
smearing until next IDR) and specify the correct fix set: drop-until-IDR on the receiver,
a REV_REQUEST_IDR control message, shorter GOP, bitrate floor for video content, or all
four. Also: why is the encoder emitting 10.8 Mbit/s when the target was 6 - check
ReverseCapture.kt's bitrate clamp logic reasoning (KEY_BIT_RATE vs actual VBR behavior on
Huawei encoders) and say what mode (CBR/VBR) it should request.

Rank recommendations by value/effort. Mark inferred vs confirmed. English, dense.

## Question 4 - protected video shows BLACK on the PC (observed tonight)

Playing certain video apps on the tablet, the mirrored PC window goes BLACK where the video
is. Strong hypothesis: DRM / FLAG_SECURE surfaces. Android blanks SurfaceView content marked
secure (Widevine L1 playback, some streaming apps) inside MediaProjection captures - the
capture legitimately receives black for those regions. Confirm this is the cause (vs a
decode/color bug), and state plainly what is and is NOT possible on a NON-ROOT device:
- Is there ANY legitimate way to capture secure surfaces without root? (Expected answer: no,
  by design - and we should not try to defeat DRM.)
- Should the app DETECT this and show the user an honest "this content is protected and
  cannot be mirrored" overlay instead of a confusing black rectangle?
- Does the distinction matter per mode - e.g. camera mode (Q2.3) never hits this because
  Camera2 frames are not secure, so cameras and non-DRM apps mirror fine while only DRM
  video goes black?
Give the honest boundary: what mirrors, what cannot, and how the UI should communicate it.

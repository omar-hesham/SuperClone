Here is the adversarial review of the build plan, ranked from catastrophic project-killing risks down to implementation details.

### 1. The DirectShow Assumption (Catastrophic Risk - Addresses Q2)
**Critique:** The load-bearing assumption that current versions of New Teams, Chrome, and Zoom will reliably enumerate a user-mode DirectShow filter registered via `regsvr32` on Windows 10 is deeply flawed. 
*   **The Reality:** Both New Teams and Chrome have aggressively shifted to the Windows Media Foundation (MF) pipeline. While Chrome *can* fall back to DirectShow (sometimes requiring specific flags or hardware acceleration tweaks), New Teams heavily isolates plugins and routinely ignores legacy DirectShow filters unless they are installed as fully signed, kernel-level virtual drivers (e.g., the OBS Virtual Cam approach). 
*   **Verdict:** I infer with high confidence that a simple `regsvr32` DirectShow filter will fail to enumerate in New Teams. If this fails, the core camera feature is dead on arrival.

### 2. Sequencing: Validating the Sink (High Risk - Addresses Q1)
**Critique:** Placing the DirectShow compatibility matrix test in R3 (Day 10+) is a textbook sequencing failure. You are planning to build 10 days of networking, transport, and encoding logic before proving the final sink actually works in the target applications.
*   **The Fix:** The filter and compatibility matrix MUST be tested in **R0 (Day 1)**. 
*   **The Test:** Write a dummy DirectShow filter that reads a static SMPTE color bar from a mock shared-memory ring. Register it with `regsvr32` and attempt to open it in New Teams, Zoom, and Chrome on Windows 10. If it fails to enumerate or render, you must pivot the architecture before writing a single line of Android or networking code.

### 3. Build vs. Buy & Estimate Honesty (High Strategic Risk - Addresses Q6)
**Critique:** The plan ignores the existence of `scrcpy`, which already natively handles low-latency video transport, `mediaProjection`, and camera sources (via `--video-source=camera`). Proposing 12–18 days to reinvent a wheel that `scrcpy` has already perfected is a massive waste of resources.
*   **The Estimate:** If building from scratch, 12–18 days is heavily under-estimated; DirectShow format negotiation and state machine synchronization alone will eat a week. Expect 20+ days.
*   **The Fix:** Do not build R0, R1, or R2. Leverage `scrcpy` for the tablet-to-PC pipeline and focus *only* on the custom DirectShow filter to ingest its output and present it to Windows. This cuts the timeline in half and eliminates the riskiest custom networking code.

### 4. Protocol Design: Second-socket-same-listener (Medium Risk - Addresses Q4)
**Critique:** Multiplexing a second connection on the same port by inspecting a `role` byte breaks fault isolation and guarantees state desynchronization.
*   **What breaks:** 
    *   **Dropped Forward Sessions:** If the forward session drops but the reverse stays alive, the PC's `ConnectionManager` must now handle a headless reverse stream. 
    *   **Race Conditions:** If `REV_START` arrives before the forward session authenticates, how is it bound to the correct device? 
    *   **Multiple Devices:** If two tablets connect concurrently, a lack of strict device-ID binding in the `HELLO` byte could easily pipe Tablet B's reverse stream to Tablet A's forward session.
*   **The Fix:** Use a dedicated listener port for reverse traffic, or implement a rigorous multiplexed protocol (e.g., length-prefixed channels) over a single authenticated socket.

### 5. Missing Edge Cases (Medium Risk - Addresses Q5)
**Critique:** The plan completely ignores real-world state transitions that will crash the DirectShow filter or the client apps.
*   **Rotation:** DirectShow filters generally require a static resolution; dynamic renegotiation often crashes apps like Teams. When the tablet rotates, the PC pipeline must handle letterboxing/scaling the rotated stream into a fixed-resolution buffer *before* it hits the shared-memory ring.
*   **Permission Drops & OS Kills:** If Android revokes camera permissions or HarmonyOS kills the foreground service due to thermal limits (highly likely when simultaneously encoding and decoding), the stream dies. The PC must instantly output a "Camera Off" fallback frame; otherwise, the DirectShow filter starves and hangs the host app.
*   **The Droste Effect (Infinite Mirror):** Dragging the standalone reverse window onto the captured virtual display creates an infinite mirror loop, instantly saturating the bitrate and crashing the pipeline.
*   **Audio:** Declaring audio out of scope is technically correct (requires driver signing), but missing from the plan is the UX requirement to explicitly communicate this to the user in the UI so they don't assume broken hardware.

### 6. softcam vs UnityCapture (Low Risk - Addresses Q3)
**Critique:** It is not a coin-flip. `UnityCapture` carries Unity-specific baggage (alpha channels, specific color spaces) and is heavily optimized for injecting rendered game frames.
*   **The Fix:** Use `softcam` (specifically the MIT-licensed forks like `tshino/softcam`). It is built precisely for general-purpose virtual camera emulation via a shared memory interface. Furthermore, you **must** build and ship both x86 and x64 DLLs. 32-bit apps (older Zoom builds) cannot load 64-bit filters, and vice versa.

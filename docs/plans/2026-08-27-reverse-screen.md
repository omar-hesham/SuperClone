# Plan: tablet screen on the PC (reverse direction), post-review

Codex's adversarial review of the fork's reverse R0
(docs/research/findings-fork-reverse-review-codex.md) concluded: do not merge as
written. Its decoder never converts NV12 into the displayed texture (black
output, null-deref on first present), reverse AUs share the pen queue and block
it when full, the Android side lacks the mandatory mediaProjection foreground
service for target SDK 34, and Wi-Fi remains unauthenticated. Salvageable: the
0x11 constants and size whitelist, the encoder age instrumentation, the
transport radio UI, the MediaProjection->Surface->drain skeleton, and the
shader/letterbox strings.

## Build order (Codex's 8 steps, adopted)

1. Instrumentation: c81449e Encoder hunks, corrected measurement. Baseline first.
2. Protocol/session foundation, one atomic commit on branch `reverse-foundation`:
   HELLO v2 (version bump, role, persistent DeviceId, session epoch, pairing
   token), SessionRegistry[DeviceId][FORWARD|REVERSE], single-tablet policy.
   Trust-on-first-USB pairing: the PC mints a token into settings.ini, hands it
   to the tablet over the USB session (cable = physical trust), the tablet
   presents it on every Wi-Fi HELLO; tokenless Wi-Fi HELLOs are rejected.
3. Safe 0x11 primitives inside that same atomic commit.
4. Synthetic reverse-load gate: 8 Mbit/s fake reverse while drawing; forward pen
   rate, worst-gap, and encoder p90 must hold their baseline numbers.
5. Adapt (not cherry-pick) the fork's ReverseCapture: declared foreground
   service, onStop cleanup, codec capability query, cached CSD, IDR per
   generation, bounded dropping, failure-returning start().
6. Rewrite the PC receiver: one D3D device, dedicated drain worker, honor async
   MFT contracts, real NV12->BGRA, newest-complete-frame only.
7. Transport control separately (641772b radio, settings writes centralized).
8. Final gates: unauth Wi-Fi rejection, second-tablet rejection, independent
   loss recovery, CSD+IDR on restart, revocation, rotation, feedback-loop
   guard, 30-min thermal, forward A/B.

Steps 1-4 are dispatched to Codex on `reverse-foundation`; review lands them.
Steps 5-8 follow in later sessions, gated on Omar drawing between each.

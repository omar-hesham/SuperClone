# Full test line, 2026-08-29 — every mode, every switch, hands off the tablet

Run by the orchestrator with Omar's full authorization, driving the real
dashboard (BM_CLICK on the actual controls) against the real tablet over USB.
Evidence: the server's SuperClone.log, the tablet's files/scln.log (both new
this session), tablet screencaps, and ffmpeg reads of the DirectShow camera.

## Final matrix — all applied

| From | To | Result | Time |
|---|---|---|---|
| forward | screen (consent) | applied | ~12s (dialog wait) |
| screen | back camera | applied | 97ms |
| back | front camera | applied | 230ms |
| camera | screen (consent again) | applied | 3.3s |
| front | quality Sharp | applied 1920x1080@30 | 226ms |
| any | forward | applied | 250-500ms |
| forward | front camera | applied | 69ms |

Earlier in the same session, five consecutive camera/quality switches ran
with the app deliberately backgrounded (HOME): all applied.

## Performance

- Back camera to Zoom-style consumer: ~53fps sustained with the preview
  hidden, ~16fps with it shown - the Hide preview button is the difference.
- Forward: 40-60fps at 2456x1600, encode 3-11ms, all three quality profiles
  rebuilding correctly (40.3 / 17.2 / 12.7 Mbit/s measured).
- Camera orientation: back and front both confirmed correct by Omar's eye.

## What it took (the five-deep consent chain)

1. Bare-component am start spawned a second MainActivity task; results
   routed to the wrong instance. -> singleTask + launcher-intent wake.
2. The unconditional wake cleared the task stack over the freshly opened
   dialog (clear-task-stack, canceled in 250ms). -> wake armed, fires only
   after 3s of tablet silence.
3. Android 14 requires startForeground(mediaProjection) AFTER each grant;
   an already-foreground service skipped it and the grant read as denied.
   -> re-declare unconditionally in acceptProjectionConsent.
4. Destroyed activities nulled the live listener and threw from dead result
   launchers, evaporating transitions silently. -> ownership-checked
   clearListener, guarded launch, throw-proof runTransition.
5. The tablet freezes background processes wholesale; nothing reached it.
   -> connected-device keepalive foreground from first bind.

## Known limits (by design or platform)

- Screen consent may show a dialog needing one Allow tap when EMUI has no
  remembered grant. Camera modes never prompt.
- Windows' own Camera app cannot see a DirectShow camera on Windows 10;
  Zoom/Teams/WhatsApp/OBS can.
- The dashboard headline renders "…" as mojibake (â€¦) - cosmetic, source
  encoding, not yet fixed.

# Work package: letterbox fix, fork merge, display selection (2026-08-26, unattended)

Authorized by Omar for unattended execution. Final acceptance ("تمام") stays his.

## Requirements

1. **Fix the letterbox bars** on the tablet (top+bottom black bars, appeared after the
   display-topology incident). Live bug; the fork's exe is what is currently running.
2. **Merge the x fork into canonical dev** — selectively:
   - Reverse R0 code (0x11 protocol, ReverseCapture, ReverseVideoReceiver/Renderer):
     per Codex verdict (pending at plan time).
   - Launcher commits per Antigravity verdict: gamma fix extract-only (drop send_history
     experiment), launch-flow ideas rewritten on canonical's safe adb pattern, firewall
     self-heal rewritten to also remove BLOCK rules, ADB-banner band-aid rejected.
   - HANDOVER.md: manual three-way merge (only true conflict per hy3's diff map).
3. **Display-selection feature**: from the tablet choose Screen 1 / Screen 2 / Drawing
   display. New MSG_SELECT_DISPLAY both sides; server re-targets DXGI + forces IDR;
   InputInjector origin follows the selected display; 3-way selector in the client UI.
4. Delegation for implementation-heavy parts; orchestrator reviews and lands everything.

## Diagnosis state (letterbox)

- Fork exe running from x\SuperClone; settings display=-1 (auto-virtual).
- Virtual display ACTIVE as DISPLAY8, correct aspect (2456x1600 @150%).
- Auto-selection code identical fork vs canonical → need runtime evidence:
  restart server with stdout captured, read chosen display + capture/encode dims.
- Hypotheses: (a) capture landed on DISPLAY2 1920x1080 16:9 → letterbox;
  (b) encode dimensions forced 16:9 while capture is 2456x1600.

## Flow

```mermaid
flowchart TD
    A["Phase A: restart fork exe with log"] --> B{"capture = DISPLAY8 2456x1600?"}
    B -->|"no"| C["fix auto-virtual selection in canonical"]
    B -->|"yes"| D["inspect encode dims / client scaling"]
    C --> E["Phase B: merge fork into dev (Codex verdict gates reverse code)"]
    D --> E
    E --> F["build server + APK, install via cable"]
    F --> G{"QA: no bars, stable 10 min, forward path intact?"}
    G -->|"no"| E
    G -->|"yes"| H["Phase C: delegate MSG_SELECT_DISPLAY implementation"]
    H --> I["review diff, land, build, install"]
    I --> J{"QA: switch 1/2/virtual live, IDR clean, pen follows"}
    J -->|"no"| H
    J -->|"yes"| K["Phase D: walkthrough for Omar + commit log"]
```

## QA gates (unattended-verifiable)

- Server log states capture target 2456x1600 and encode dims matching aspect.
- `adb exec-out screencap` on the tablet shows the stream WITHOUT top/bottom bars.
- 10-minute soak: zero disconnects in log, forward fps ~60/s maintained.
- Display switch: log shows re-target + IDR within one GOP; screencap confirms content.
- Builds: MSBuild Release x64 clean; gradlew assembleDebug clean; APK installed via -r.

## Out of scope (needs Omar present)

- Pen-feel acceptance in Fresco; uninstall of foreign virtual-display drivers
  (spacedesk / SuperDisplay / USB Mobile Monitor) — proposed أ/ب/ج, awaiting his choice.

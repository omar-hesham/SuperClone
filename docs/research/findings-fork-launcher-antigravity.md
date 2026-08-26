
relay: implementer_finished (exit 0)  ·  agy 1.1.15
note: implementer_finished means only that agy exited zero; it does not mean the project gates passed or the work is correct.
mode: accept-edits
project id: 1f7ebae7-631e-4395-9151-9b7e7daac0af
conversation id (resume with: --conversation ada3711c-498f-4e8d-867f-e8fc7668ea95): ada3711c-498f-4e8d-867f-e8fc7668ea95
status entries added/changed during run: 0

--- agy final report ---
Here is the review of the four fork commits against the canonical repo, followed by the porting recommendations.

### Commits Review

| Commit | (a) What problem it solves | (b) Does canonical still have it? | (c) Is the fix correct and portable as-is? | (d) Porting risk |
| :--- | :--- | :--- | :--- | :--- |
| **`482ebbe.diff`**<br>*(Pressure gamma 0.7 → 1.0)* | Changes the wire pressure curve from a 0.7 gamma to 1.0 (linear), giving Fresco the full 0–100% range of the pen. It also adds an A/B test flag (`superclone_send_history`) to control whether historical motion samples are sent. | **Yes.** Canonical *attempted* to fix this by setting `inkGamma = 1.0` in `InkFrontBuffer.kt`. However, `MainActivity.kt` still defaults `pressureGamma` to `0.7` and applies this curve *before* feeding both the wire and the local preview. Thus, canonical is still effectively running at 0.7. | **No.** The gamma change is exactly what canonical needs, but the diff bundles an unrelated, experimental `sendHistory` logic for motion events. | **Moderate** if ported as-is (sneaks in an unfinished motion history experiment). **Low** if the pressure fix is manually extracted. |
| **`e168073.diff`**<br>*(Self-heal firewall rule)* | Fixes Wi-Fi connection hangs by detecting a missing Windows firewall allow-rule for port 8081 and prompting the user to add it via UAC (combating a local security policy that purges rules). | **Yes.** Canonical's launcher has no firewall management or Wi-Fi fallback logic at all. | **No.** It only checks for the absence of an ALLOW rule named exactly `SuperClone Wi-Fi 8081`. It fails to search for or remove overriding **BLOCK** rules (like the auto-generated `supercloneserver` block rules). If a block rule outranks the allow rule, this script thinks everything is fine. | **High.** It is blind to block rules and introduces a blocking UI prompt into a CLI script. |
| **`f09c375.diff`**<br>*(Production launch flow)* | Redesigns the launcher to support a production flow: skips reinstalling if the tablet's APK is current, waits only 5 seconds for a USB cable before falling back to Wi-Fi, prevents duplicate servers, and makes the firewall prompt fire-and-forget. | **Yes.** Canonical unconditionally reinstalls the APK (if `-InstallApp` is used), waits 30s for USB, lacks a Wi-Fi fallback, and doesn't deduplicate server instances. | **No.** It relies on the flawed firewall logic from `e168073`. More importantly, it executes adb commands using `2>&1 | Out-String`, which causes PowerShell 5.1 to crash immediately when adb prints its daemon banner to stderr. | **High.** It introduces a fatal script crash under PowerShell 5.1 and inherits the firewall block-rule blindspot. |
| **`cbbbeb2.diff`**<br>*(Harden ADB calls)* | Fixes the fatal script crash introduced in the fork (described above) by wrapping `adb` calls in try/catch blocks and adding a sleep to absorb the daemon banner. | **No.** Canonical's `Start SuperClone.ps1` safely swallows stderr using `2>$null` or lets it pass uncaptured, completely avoiding the PS 5.1 terminating error triggered by `2>&1 | Out-String`. | **No.** It targets code patterns (`2>&1 | Out-String`) that do not exist in the canonical script. It is purely a band-aid for a bug introduced in the fork's own history. | **N/A.** Should be rejected as it patches non-existent code. |

---

### Recommended Port List (In Order)

1. **`482ebbe.diff` (Pressure gamma) — Port manually**
   Extract only the `pressureGamma = 1.0f` changes (and the `Settings.Global` default update) in `MainActivity.kt`. This will finally make the wire and local preview truly linear. Discard the `superclone_send_history` A/B experiment completely to avoid regressions in stroke continuity.

2. **`f09c375.diff` (Production launch flow) — Rewrite required**
   The version check, 5-second cable wait, Wi-Fi fallback, and single-instance server logic are highly valuable improvements. However, they must be rewritten to use canonical's safe `2>$null` pattern for `adb` execution instead of the fork's crashing `2>&1 | Out-String` approach.

3. **`e168073.diff` (Firewall self-heal) — Rewrite required**
   Must be rewritten to explicitly seek out and `Remove-NetFirewallRule` any BLOCK rules targeting port 8081 or the `SuperCloneServer.exe` binary. Furthermore, it should adopt the non-blocking, fire-and-forget UAC prompt introduced in `f09c375.diff` rather than freezing the script.

4. **`cbbbeb2.diff` (Harden ADB calls) — Reject entirely**
   Canonical does not need this fix because it never introduced the `2>&1` stderr capture pattern that caused the crash.
--- end report ---

result: C:\Users\DELL\AppData\Local\Temp\delegate-relay\Screen clone-qslY6L\result.json
relay does not commit. Review the diff, re-run the project gates yourself, then commit from the orchestrator.

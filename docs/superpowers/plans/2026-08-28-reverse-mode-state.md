# Reverse-Mode State Model Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Replace the ad-hoc direction/source/profile handling with one authoritative state model, so the dashboard can never show something the tablet is not doing.

**Architecture:** The PC owns a desired `(Mode, Profile, Revision)`; the tablet reports what it actually applied. Both sides exchange the whole state rather than deltas. Transitions read a requirement table instead of deciding case by case, and run one at a time on the tablet. Everything testable is extracted into pure functions that run with no device attached.

**Tech Stack:** C++17 (Win32, MSBuild), Kotlin (Android, Gradle), JUnit for Kotlin tests, a dependency-free assert harness for C++ tests.

**Spec:** `docs/superpowers/specs/2026-08-28-reverse-mode-state-design.md`

## Global Constraints

- Mirror protocol version **2**. Absent or zero version byte means version 1; negotiated version is `min(local, peer)`.
- `MSG_MIRROR_REQUEST` = 0x14, 8-byte payload. `MSG_MIRROR_STATUS` = 0x15, 16-byte payload. Both big-endian.
- Mode values: `0 Forward, 1 ReverseScreen, 2 ReverseFrontCamera, 3 ReverseBackCamera`.
- Profile values: `0 Smooth, 1 Sharp, 2 Max`.
- Result values: `0 Applied, 1 RolledBack, 2 Stopped, 3 InProgress`.
- Reason values: `0 None, 1 CameraPermissionDenied, 2 CameraUnavailable, 3 ProfileUnsupported, 4 EncoderFailed, 5 ConsentDenied, 6 ActivityUnavailable, 7 TabletTimeout, 8 ThermalThrottled`.
- Desired state is the **pair** `(Mode, Profile)`. A profile-only change is a real transition and must never be skipped because the mode matched.
- Android: minSdk 26, targetSdk 34, Java/Kotlin target 1.8.
- No new third-party C++ dependencies. The Windows server links only against the Windows SDK.
- Comments explain *why*, matching the density and voice of the surrounding code.

---

## File Structure

**Created:**

| File | Responsibility |
|---|---|
| `WindowsServer/MirrorState.h` | Mode/Profile/Result/Reason enums, `DesiredState`, `AppliedState`, and the pure accept/drop logic. Header-only so the test exe needs no extra build wiring. |
| `WindowsServer/Tests/TestMain.cpp` | Dependency-free assert harness plus every C++ test case. |
| `WindowsServer/Tests/SuperCloneTests.vcxproj` | Console test project in the same solution. |
| `AndroidClient/app/src/main/java/com/superclone/client/MirrorState.kt` | The same enums and the transition table, as pure Kotlin. No Android imports, so it runs on the JVM. |
| `AndroidClient/app/src/test/java/com/superclone/client/MirrorStateTest.kt` | JUnit tests for the transition table and encoder selection. |
| `AndroidClient/app/src/test/java/com/superclone/client/RotationTest.kt` | JUnit tests for the rotation arithmetic, anchored to a measured fixture. |

**Modified:**

| File | Change |
|---|---|
| `WindowsServer/Protocol.h` | New request/status layouts; `MirrorStatus` gains revision, result, reason, flags. |
| `WindowsServer/Protocol.cpp` | Encode/decode the new layouts; version byte in the handshake. |
| `WindowsServer/StatusBoard.h` | One desired block, one applied block; drop the separate direction/source fields. |
| `WindowsServer/Main.cpp` | Send whole desired state; route status through the accept/drop logic. |
| `WindowsServer/AppUi.cpp` | Both rows write `Mode`; render applied; show reasons. |
| `AndroidClient/.../protocol/Protocol.kt` | Matching constants. |
| `AndroidClient/.../protocol/ProtocolSession.kt` | New payload read/write. |
| `AndroidClient/.../ReverseCaptureService.kt` | The serialized transition executor. |
| `AndroidClient/.../ReverseCapture.kt` | Apply a whole `(Mode, Profile)`. |
| `AndroidClient/.../ReverseSource.kt` | Rotation from the corrected formula. |
| `AndroidClient/app/build.gradle.kts` | JUnit test dependency. |

---

### Task 1: Test harnesses on both sides

Nothing can be verified today because neither side has a place to put a test. This task adds both and proves each runs, with one trivial assertion apiece.

**Files:**
- Create: `WindowsServer/Tests/TestMain.cpp`
- Create: `WindowsServer/Tests/SuperCloneTests.vcxproj`
- Modify: `AndroidClient/app/build.gradle.kts`
- Create: `AndroidClient/app/src/test/java/com/superclone/client/HarnessTest.kt`

**Interfaces:**
- Consumes: nothing.
- Produces: `CHECK(cond, name)` and `CHECK_EQ(a, b, name)` macros in `TestMain.cpp`; a `test` Gradle task that runs JVM unit tests.

- [ ] **Step 1: Write the C++ harness with one failing assertion**

`WindowsServer/Tests/TestMain.cpp`:

```cpp
// Dependency-free test harness. The server links only against the Windows SDK
// and adding a test framework would be the first exception; a hundred lines of
// assert plumbing is cheaper than that precedent.
#include <cstdio>
#include <cstring>

static int g_Failures = 0;
static int g_Checks = 0;

static void Check(bool ok, const char* name, const char* detail) {
    ++g_Checks;
    if (ok) return;
    ++g_Failures;
    std::printf("FAIL  %s\n      %s\n", name, detail);
}

#define CHECK(cond, name) Check((cond), (name), #cond)
#define CHECK_EQ(a, b, name)                                                   \
    do {                                                                       \
        const auto va_ = (a);                                                  \
        const auto vb_ = (b);                                                  \
        char buf_[256];                                                        \
        std::snprintf(buf_, sizeof(buf_), "%s == %s  (%lld vs %lld)", #a, #b,  \
                      static_cast<long long>(va_),                             \
                      static_cast<long long>(vb_));                            \
        Check(va_ == vb_, (name), buf_);                                       \
    } while (0)

static void TestHarnessItself() {
    CHECK_EQ(2 + 2, 5, "harness reports a failure");
}

int main() {
    TestHarnessItself();
    std::printf("\n%d checks, %d failures\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}
```

- [ ] **Step 2: Add the test project to the solution**

`WindowsServer/Tests/SuperCloneTests.vcxproj`:

```xml
<?xml version="1.0" encoding="utf-8"?>
<Project DefaultTargets="Build" xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
  <ItemGroup Label="ProjectConfigurations">
    <ProjectConfiguration Include="Release|x64">
      <Configuration>Release</Configuration>
      <Platform>x64</Platform>
    </ProjectConfiguration>
  </ItemGroup>
  <PropertyGroup Label="Globals">
    <ProjectGuid>{B1D4E5F6-1111-4222-9333-444455556666}</ProjectGuid>
    <RootNamespace>SuperCloneTests</RootNamespace>
    <WindowsTargetPlatformVersion>10.0</WindowsTargetPlatformVersion>
  </PropertyGroup>
  <Import Project="$(VCTargetsPath)\Microsoft.Cpp.Default.props" />
  <PropertyGroup Label="Configuration">
    <ConfigurationType>Application</ConfigurationType>
    <PlatformToolset>v143</PlatformToolset>
    <CharacterSet>Unicode</CharacterSet>
  </PropertyGroup>
  <Import Project="$(VCTargetsPath)\Microsoft.Cpp.props" />
  <PropertyGroup>
    <OutDir>$(SolutionDir)x64\$(Configuration)\</OutDir>
    <TargetName>SuperCloneTests</TargetName>
  </PropertyGroup>
  <ItemDefinitionGroup>
    <ClCompile>
      <LanguageStandard>stdcpp17</LanguageStandard>
      <AdditionalIncludeDirectories>$(SolutionDir);%(AdditionalIncludeDirectories)</AdditionalIncludeDirectories>
      <SubSystem>Console</SubSystem>
    </ClCompile>
    <Link>
      <SubSystem>Console</SubSystem>
    </Link>
  </ItemDefinitionGroup>
  <ItemGroup>
    <ClCompile Include="TestMain.cpp" />
  </ItemGroup>
  <Import Project="$(VCTargetsPath)\Microsoft.Cpp.targets" />
</Project>
```

Then add to `WindowsServer/SuperCloneServer.sln`, inside the existing
`Global`/`ProjectConfigurationPlatforms` structure, a project entry:

```
Project("{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}") = "SuperCloneTests", "Tests\SuperCloneTests.vcxproj", "{B1D4E5F6-1111-4222-9333-444455556666}"
EndProject
```

and in `GlobalSection(ProjectConfigurationPlatforms)`:

```
{B1D4E5F6-1111-4222-9333-444455556666}.Release|x64.ActiveCfg = Release|x64
{B1D4E5F6-1111-4222-9333-444455556666}.Release|x64.Build.0 = Release|x64
```

- [ ] **Step 3: Run the C++ tests and confirm the harness reports failure**

```bash
msbuild "WindowsServer/SuperCloneServer.sln" /p:Configuration=Release /p:Platform=x64 /v:minimal
```

Then run `WindowsServer\x64\Release\SuperCloneTests.exe`.

Expected: prints `FAIL  harness reports a failure`, `1 checks, 1 failures`, exit code 1.

- [ ] **Step 4: Invert the assertion so the suite is green**

Replace the body of `TestHarnessItself` with:

```cpp
static void TestHarnessItself() {
    CHECK_EQ(2 + 2, 4, "harness reports a pass");
}
```

Run again. Expected: `1 checks, 0 failures`, exit code 0.

- [ ] **Step 5: Add the Kotlin test dependency**

In `AndroidClient/app/build.gradle.kts`, inside `dependencies`:

```kotlin
    // JVM unit tests. The state model and the transition table are written
    // without Android imports precisely so they can run here, with no device
    // and no emulator.
    testImplementation("junit:junit:4.13.2")
```

- [ ] **Step 6: Add a Kotlin harness test**

`AndroidClient/app/src/test/java/com/superclone/client/HarnessTest.kt`:

```kotlin
package com.superclone.client

import org.junit.Assert.assertEquals
import org.junit.Test

class HarnessTest {
    @Test
    fun `the jvm test source set runs`() {
        assertEquals(4, 2 + 2)
    }
}
```

- [ ] **Step 7: Run the Kotlin tests**

```bash
cd AndroidClient && ./gradlew.bat :app:testDebugUnitTest --console=plain
```

Expected: BUILD SUCCESSFUL, one test executed.

- [ ] **Step 8: Commit**

```bash
git add WindowsServer/Tests WindowsServer/SuperCloneServer.sln AndroidClient/app/build.gradle.kts AndroidClient/app/src/test
git commit -m "Give both sides somewhere to put a test"
```

---

### Task 2: The wire format

**Files:**
- Modify: `WindowsServer/Protocol.h`
- Modify: `WindowsServer/Protocol.cpp`
- Modify: `AndroidClient/app/src/main/java/com/superclone/client/protocol/Protocol.kt`
- Modify: `AndroidClient/app/src/main/java/com/superclone/client/protocol/ProtocolSession.kt`
- Test: `WindowsServer/Tests/TestMain.cpp`

**Interfaces:**
- Consumes: the `CHECK_EQ` macro from Task 1.
- Produces, in `Protocol.h`:
  - `struct MirrorRequest { uint32_t revision; uint8_t mode; uint8_t profile; }`
  - `struct MirrorStatus { uint32_t revision; uint8_t mode; uint8_t profile; uint16_t width; uint16_t height; uint8_t fps; uint8_t quarterTurns; uint8_t result; uint8_t reason; bool unsolicited; }`
  - `size_t EncodeMirrorRequest(const MirrorRequest&, uint8_t out[8])`
  - `bool DecodeMirrorStatus(const uint8_t* payload, size_t len, MirrorStatus& out)`
  - `size_t EncodeMirrorStatus(const MirrorStatus&, uint8_t out[16])`
  - `bool DecodeMirrorRequest(const uint8_t* payload, size_t len, MirrorRequest& out)`

- [ ] **Step 1: Write the failing round-trip tests**

Add to `WindowsServer/Tests/TestMain.cpp`, above `main`:

```cpp
#include "Protocol.h"
using namespace superclone;

static void TestMirrorRequestRoundTrip() {
    MirrorRequest in{};
    in.revision = 0xDEADBEEF;
    in.mode = MIRROR_MODE_REVERSE_FRONT_CAMERA;
    in.profile = MIRROR_PROFILE_MAX;

    uint8_t wire[8]{};
    const size_t written = EncodeMirrorRequest(in, wire);
    CHECK_EQ(written, size_t(8), "request encodes to 8 bytes");
    CHECK_EQ(wire[0], uint8_t(0xDE), "revision is big-endian");

    MirrorRequest out{};
    CHECK(DecodeMirrorRequest(wire, sizeof(wire), out), "request decodes");
    CHECK_EQ(out.revision, in.revision, "revision survives");
    CHECK_EQ(out.mode, in.mode, "mode survives");
    CHECK_EQ(out.profile, in.profile, "profile survives");
}

static void TestMirrorStatusRoundTrip() {
    MirrorStatus in{};
    in.revision = 7;
    in.mode = MIRROR_MODE_REVERSE_SCREEN;
    in.profile = MIRROR_PROFILE_SHARP;
    in.width = 1920;
    in.height = 1080;
    in.fps = 52;
    in.quarterTurns = 2;
    in.result = MIRROR_RESULT_ROLLED_BACK;
    in.reason = MIRROR_REASON_CAMERA_UNAVAILABLE;
    in.unsolicited = true;

    uint8_t wire[16]{};
    CHECK_EQ(EncodeMirrorStatus(in, wire), size_t(16), "status encodes to 16 bytes");

    MirrorStatus out{};
    CHECK(DecodeMirrorStatus(wire, sizeof(wire), out), "status decodes");
    CHECK_EQ(out.width, uint16_t(1920), "width survives");
    CHECK_EQ(out.height, uint16_t(1080), "height survives");
    CHECK_EQ(out.fps, uint8_t(52), "fps survives");
    CHECK_EQ(out.quarterTurns, uint8_t(2), "rotation survives");
    CHECK_EQ(out.result, MIRROR_RESULT_ROLLED_BACK, "result survives");
    CHECK_EQ(out.reason, MIRROR_REASON_CAMERA_UNAVAILABLE, "reason survives");
    CHECK(out.unsolicited, "unsolicited flag survives");
}

static void TestShortStatusReadsAsVersionOne() {
    // An old tablet sends one byte meaning "capturing". It must still parse,
    // reporting a capture whose details we simply do not know.
    const uint8_t legacy[1] = { 1 };
    MirrorStatus out{};
    CHECK(DecodeMirrorStatus(legacy, sizeof(legacy), out), "1-byte status decodes");
    CHECK_EQ(out.mode, MIRROR_MODE_REVERSE_SCREEN, "legacy capturing means screen");
    CHECK_EQ(out.width, uint16_t(0), "legacy carries no geometry");
    CHECK_EQ(out.result, MIRROR_RESULT_APPLIED, "legacy is always a terminal applied");
}

static void TestEmptyStatusIsRejected() {
    MirrorStatus out{};
    CHECK(!DecodeMirrorStatus(nullptr, 0, out), "empty status is rejected");
}

static void TestOversizedStatusIgnoresTheExtra() {
    uint8_t wire[32]{};
    MirrorStatus in{};
    in.revision = 3;
    in.mode = MIRROR_MODE_FORWARD;
    EncodeMirrorStatus(in, wire);
    wire[20] = 0xFF;  // junk past the defined payload
    MirrorStatus out{};
    CHECK(DecodeMirrorStatus(wire, sizeof(wire), out), "oversized status decodes");
    CHECK_EQ(out.revision, uint32_t(3), "revision still read from the front");
}
```

And call them from `main` before the summary:

```cpp
    TestMirrorRequestRoundTrip();
    TestMirrorStatusRoundTrip();
    TestShortStatusReadsAsVersionOne();
    TestEmptyStatusIsRejected();
    TestOversizedStatusIgnoresTheExtra();
```

- [ ] **Step 2: Run and confirm it fails to compile**

```bash
msbuild "WindowsServer/SuperCloneServer.sln" /p:Configuration=Release /p:Platform=x64 /v:minimal
```

Expected: compile errors — `MirrorRequest` undeclared, `EncodeMirrorRequest` undeclared.

- [ ] **Step 3: Implement the layouts in Protocol.h**

Replace the existing `MIRROR_*` constants and the `MirrorStatus` struct inside `ProtocolSession` with these, at namespace scope:

```cpp
// ---- Mirror request/status ------------------------------------------------
//
// Both messages carry the WHOLE state rather than a delta. Re-sending an
// unchanged state is a no-op, so a lost or duplicated message costs nothing
// and there is no ordering problem to reason about.
constexpr uint8_t MIRROR_MODE_FORWARD              = 0;
constexpr uint8_t MIRROR_MODE_REVERSE_SCREEN       = 1;
constexpr uint8_t MIRROR_MODE_REVERSE_FRONT_CAMERA = 2;
constexpr uint8_t MIRROR_MODE_REVERSE_BACK_CAMERA  = 3;

constexpr uint8_t MIRROR_PROFILE_SMOOTH = 0;  // 1280x800 @ 60 - the only true 60
constexpr uint8_t MIRROR_PROFILE_SHARP  = 1;  // 1920x1080 @ 30 - steady, readable
constexpr uint8_t MIRROR_PROFILE_MAX    = 2;  // 1920x1080 uncapped - measured

constexpr uint8_t MIRROR_RESULT_APPLIED     = 0;
constexpr uint8_t MIRROR_RESULT_ROLLED_BACK = 1;
constexpr uint8_t MIRROR_RESULT_STOPPED     = 2;
constexpr uint8_t MIRROR_RESULT_IN_PROGRESS = 3;

constexpr uint8_t MIRROR_REASON_NONE                = 0;
constexpr uint8_t MIRROR_REASON_CAMERA_PERMISSION   = 1;
constexpr uint8_t MIRROR_REASON_CAMERA_UNAVAILABLE  = 2;
constexpr uint8_t MIRROR_REASON_PROFILE_UNSUPPORTED = 3;
constexpr uint8_t MIRROR_REASON_ENCODER_FAILED      = 4;
constexpr uint8_t MIRROR_REASON_CONSENT_DENIED      = 5;
constexpr uint8_t MIRROR_REASON_ACTIVITY_UNAVAILABLE= 6;
constexpr uint8_t MIRROR_REASON_TABLET_TIMEOUT      = 7;
constexpr uint8_t MIRROR_REASON_THERMAL             = 8;

constexpr uint8_t MIRROR_PROTOCOL_VERSION = 2;
constexpr size_t  MIRROR_REQUEST_SIZE = 8;
constexpr size_t  MIRROR_STATUS_SIZE  = 16;

struct MirrorRequest {
    uint32_t revision = 0;
    uint8_t  mode = MIRROR_MODE_FORWARD;
    uint8_t  profile = MIRROR_PROFILE_SMOOTH;
};

struct MirrorStatus {
    uint32_t revision = 0;
    uint8_t  mode = MIRROR_MODE_FORWARD;
    uint8_t  profile = MIRROR_PROFILE_SMOOTH;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t  fps = 0;
    uint8_t  quarterTurns = 0;
    uint8_t  result = MIRROR_RESULT_APPLIED;
    uint8_t  reason = MIRROR_REASON_NONE;
    bool     unsolicited = false;
};

size_t EncodeMirrorRequest(const MirrorRequest& in, uint8_t out[MIRROR_REQUEST_SIZE]);
bool   DecodeMirrorRequest(const uint8_t* payload, size_t len, MirrorRequest& out);
size_t EncodeMirrorStatus(const MirrorStatus& in, uint8_t out[MIRROR_STATUS_SIZE]);
bool   DecodeMirrorStatus(const uint8_t* payload, size_t len, MirrorStatus& out);
```

- [ ] **Step 4: Implement the codecs in Protocol.cpp**

Add at namespace scope:

```cpp
size_t EncodeMirrorRequest(const MirrorRequest& in, uint8_t out[MIRROR_REQUEST_SIZE]) {
    out[0] = uint8_t((in.revision >> 24) & 0xFF);
    out[1] = uint8_t((in.revision >> 16) & 0xFF);
    out[2] = uint8_t((in.revision >> 8) & 0xFF);
    out[3] = uint8_t(in.revision & 0xFF);
    out[4] = in.mode;
    out[5] = in.profile;
    out[6] = 0;
    out[7] = 0;
    return MIRROR_REQUEST_SIZE;
}

bool DecodeMirrorRequest(const uint8_t* payload, size_t len, MirrorRequest& out) {
    if (!payload || len == 0) return false;
    if (len < MIRROR_REQUEST_SIZE) {
        // Version 1: a single byte, 1 meaning start and 0 meaning stop. There
        // was no profile and no revision, so the caller gets the defaults.
        out.revision = 0;
        out.mode = payload[0] ? MIRROR_MODE_REVERSE_SCREEN : MIRROR_MODE_FORWARD;
        out.profile = MIRROR_PROFILE_SMOOTH;
        return true;
    }
    out.revision = (uint32_t(payload[0]) << 24) | (uint32_t(payload[1]) << 16)
                 | (uint32_t(payload[2]) << 8)  |  uint32_t(payload[3]);
    out.mode = payload[4] <= MIRROR_MODE_REVERSE_BACK_CAMERA ? payload[4] : MIRROR_MODE_FORWARD;
    out.profile = payload[5] <= MIRROR_PROFILE_MAX ? payload[5] : MIRROR_PROFILE_SMOOTH;
    return true;
}

size_t EncodeMirrorStatus(const MirrorStatus& in, uint8_t out[MIRROR_STATUS_SIZE]) {
    out[0] = uint8_t((in.revision >> 24) & 0xFF);
    out[1] = uint8_t((in.revision >> 16) & 0xFF);
    out[2] = uint8_t((in.revision >> 8) & 0xFF);
    out[3] = uint8_t(in.revision & 0xFF);
    out[4] = in.mode;
    out[5] = in.profile;
    out[6] = uint8_t((in.width >> 8) & 0xFF);
    out[7] = uint8_t(in.width & 0xFF);
    out[8] = uint8_t((in.height >> 8) & 0xFF);
    out[9] = uint8_t(in.height & 0xFF);
    out[10] = in.fps;
    out[11] = uint8_t(in.quarterTurns & 0x03);
    out[12] = in.result;
    out[13] = in.reason;
    out[14] = in.unsolicited ? 0x01 : 0x00;
    out[15] = 0;
    return MIRROR_STATUS_SIZE;
}

bool DecodeMirrorStatus(const uint8_t* payload, size_t len, MirrorStatus& out) {
    if (!payload || len == 0) return false;
    if (len < MIRROR_STATUS_SIZE) {
        // Version 1: one byte, 1 meaning capturing. It says nothing about what
        // is being captured, so the honest reading is "the screen, details
        // unknown" rather than inventing a geometry.
        out.revision = 0;
        out.mode = payload[0] ? MIRROR_MODE_REVERSE_SCREEN : MIRROR_MODE_FORWARD;
        out.result = MIRROR_RESULT_APPLIED;
        return true;
    }
    out.revision = (uint32_t(payload[0]) << 24) | (uint32_t(payload[1]) << 16)
                 | (uint32_t(payload[2]) << 8)  |  uint32_t(payload[3]);
    out.mode = payload[4] <= MIRROR_MODE_REVERSE_BACK_CAMERA ? payload[4] : MIRROR_MODE_FORWARD;
    out.profile = payload[5] <= MIRROR_PROFILE_MAX ? payload[5] : MIRROR_PROFILE_SMOOTH;
    out.width  = uint16_t((uint16_t(payload[6]) << 8) | payload[7]);
    out.height = uint16_t((uint16_t(payload[8]) << 8) | payload[9]);
    out.fps = payload[10];
    // A byte outside 0-3 would rotate the picture into nonsense, so it is
    // clamped rather than trusted.
    out.quarterTurns = payload[11] & 0x03;
    out.result = payload[12] <= MIRROR_RESULT_IN_PROGRESS ? payload[12] : MIRROR_RESULT_APPLIED;
    out.reason = payload[13];
    out.unsolicited = (payload[14] & 0x01) != 0;
    return true;
}
```

- [ ] **Step 5: Run the tests**

```bash
msbuild "WindowsServer/SuperCloneServer.sln" /p:Configuration=Release /p:Platform=x64 /v:minimal
```

Then run `WindowsServer\x64\Release\SuperCloneTests.exe`.

Expected: all checks pass, exit code 0.

- [ ] **Step 6: Mirror the constants and codecs in Kotlin**

In `AndroidClient/.../protocol/Protocol.kt`, replace the `MIRROR_*` block with the same names and values as the C++ header above (`MIRROR_MODE_*`, `MIRROR_PROFILE_*`, `MIRROR_RESULT_*`, `MIRROR_REASON_*`, `MIRROR_PROTOCOL_VERSION = 2`, `MIRROR_REQUEST_SIZE = 8`, `MIRROR_STATUS_SIZE = 16`).

In `ProtocolSession.kt`, replace `sendMirrorStatus` with:

```kotlin
    fun sendMirrorStatus(
        revision: Int,
        mode: Int,
        profile: Int,
        width: Int,
        height: Int,
        fps: Int,
        quarterTurns: Int,
        result: Int,
        reason: Int,
        unsolicited: Boolean,
    ) {
        val payload = ByteArray(Protocol.MIRROR_STATUS_SIZE)
        payload[0] = ((revision ushr 24) and 0xFF).toByte()
        payload[1] = ((revision ushr 16) and 0xFF).toByte()
        payload[2] = ((revision ushr 8) and 0xFF).toByte()
        payload[3] = (revision and 0xFF).toByte()
        payload[4] = mode.toByte()
        payload[5] = profile.toByte()
        payload[6] = ((width ushr 8) and 0xFF).toByte()
        payload[7] = (width and 0xFF).toByte()
        payload[8] = ((height ushr 8) and 0xFF).toByte()
        payload[9] = (height and 0xFF).toByte()
        payload[10] = (fps and 0xFF).toByte()
        payload[11] = (quarterTurns and 0x03).toByte()
        payload[12] = result.toByte()
        payload[13] = reason.toByte()
        payload[14] = if (unsolicited) 1 else 0
        enqueueControl(buildFrame(Protocol.MSG_MIRROR_STATUS, 0, 0, payload))
    }
```

and the request parser with:

```kotlin
                        // Whole state, every time. A payload shorter than the
                        // v2 request is an old PC sending its single start/stop
                        // byte, and is read as such.
                        val revision: Int
                        val mode: Int
                        val profile: Int
                        if (payload.size < Protocol.MIRROR_REQUEST_SIZE) {
                            revision = 0
                            mode = if ((payload.getOrNull(0)?.toInt() ?: 0) != 0) {
                                Protocol.MIRROR_MODE_REVERSE_SCREEN
                            } else {
                                Protocol.MIRROR_MODE_FORWARD
                            }
                            profile = Protocol.MIRROR_PROFILE_SMOOTH
                        } else {
                            revision = ((payload[0].toInt() and 0xFF) shl 24) or
                                ((payload[1].toInt() and 0xFF) shl 16) or
                                ((payload[2].toInt() and 0xFF) shl 8) or
                                (payload[3].toInt() and 0xFF)
                            mode = payload[4].toInt() and 0xFF
                            profile = payload[5].toInt() and 0xFF
                        }
                        onMirrorRequest?.invoke(revision, mode, profile)
```

Update the callback type to `((revision: Int, mode: Int, profile: Int) -> Unit)?` and thread the new signature through `ConnectionManager.kt` and `MainActivity.kt` so the project compiles.

- [ ] **Step 7: Build the Android client**

```bash
cd AndroidClient && ./gradlew.bat :app:assembleDebug --console=plain
```

Expected: BUILD SUCCESSFUL.

- [ ] **Step 8: Commit**

```bash
git add WindowsServer/Protocol.h WindowsServer/Protocol.cpp WindowsServer/Tests/TestMain.cpp AndroidClient/app/src/main
git commit -m "Carry the whole mirror state on the wire, in both directions"
```

---

### Task 3: The transition table as a pure function

**Files:**
- Create: `AndroidClient/app/src/main/java/com/superclone/client/MirrorState.kt`
- Create: `AndroidClient/app/src/test/java/com/superclone/client/MirrorStateTest.kt`

**Interfaces:**
- Consumes: `Protocol.MIRROR_MODE_*` and `MIRROR_PROFILE_*` from Task 2.
- Produces:
  - `enum class Placement { FOREGROUND, BACKGROUND }`
  - `data class ModeRequirements(val placement: Placement, val forwardVideoRuns: Boolean, val controlAvailable: Boolean, val needsCameraPermission: Boolean, val needsProjectionConsent: Boolean)`
  - `fun requirementsFor(mode: Int): ModeRequirements`
  - `data class TransitionPlan(val tearDown: Set<Step>, val bringUp: Set<Step>, val closeCameraFirst: Boolean)`
  - `enum class Step { FORWARD_VIDEO, CONSENT, FOREGROUND, BACKGROUND, CAPTURE, CONTROL, CAMERA, CAMERA_PERMISSION, ENCODER }`
  - `fun planTransition(fromMode: Int, fromProfile: Int, toMode: Int, toProfile: Int): TransitionPlan`

- [ ] **Step 1: Write the failing tests**

`AndroidClient/app/src/test/java/com/superclone/client/MirrorStateTest.kt`:

```kotlin
package com.superclone.client

import com.superclone.client.protocol.Protocol
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class MirrorStateTest {

    private val forward = Protocol.MIRROR_MODE_FORWARD
    private val screen = Protocol.MIRROR_MODE_REVERSE_SCREEN
    private val front = Protocol.MIRROR_MODE_REVERSE_FRONT_CAMERA
    private val back = Protocol.MIRROR_MODE_REVERSE_BACK_CAMERA
    private val smooth = Protocol.MIRROR_PROFILE_SMOOTH
    private val max = Protocol.MIRROR_PROFILE_MAX

    @Test
    fun `screen capture needs the app in the background`() {
        assertEquals(Placement.BACKGROUND, requirementsFor(screen).placement)
    }

    @Test
    fun `a camera needs the app in the foreground`() {
        // Opposite to the screen, which is the whole reason a switch between
        // them has to move the app rather than leave it where it was.
        assertEquals(Placement.FOREGROUND, requirementsFor(front).placement)
        assertEquals(Placement.FOREGROUND, requirementsFor(back).placement)
    }

    @Test
    fun `control is available on the screen and nowhere else`() {
        assertTrue(requirementsFor(screen).controlAvailable)
        assertFalse(requirementsFor(front).controlAvailable)
        assertFalse(requirementsFor(back).controlAvailable)
    }

    @Test
    fun `forward video runs only in forward mode`() {
        assertTrue(requirementsFor(forward).forwardVideoRuns)
        assertFalse(requirementsFor(screen).forwardVideoRuns)
        assertFalse(requirementsFor(back).forwardVideoRuns)
    }

    @Test
    fun `every mode pair has a plan`() {
        val modes = listOf(forward, screen, front, back)
        for (from in modes) {
            for (to in modes) {
                val plan = planTransition(from, smooth, to, smooth)
                if (from == to) {
                    assertTrue("$from to $to should be empty", plan.tearDown.isEmpty() && plan.bringUp.isEmpty())
                } else {
                    assertTrue("$from to $to should do something", plan.tearDown.isNotEmpty() || plan.bringUp.isNotEmpty())
                }
            }
        }
    }

    @Test
    fun `a profile change is a real transition even when the mode is unchanged`() {
        // This is the original defect: quality honoured on start and ignored on
        // change, because a mode comparison saw nothing to do.
        val plan = planTransition(back, smooth, back, max)
        assertTrue(plan.tearDown.contains(Step.ENCODER))
        assertTrue(plan.bringUp.contains(Step.ENCODER))
    }

    @Test
    fun `switching to a camera moves the app forward and drops control`() {
        val plan = planTransition(screen, smooth, front, smooth)
        assertTrue(plan.bringUp.contains(Step.FOREGROUND))
        assertTrue(plan.tearDown.contains(Step.CONTROL))
        assertTrue(plan.bringUp.contains(Step.CAMERA_PERMISSION))
    }

    @Test
    fun `returning to the screen needs consent again`() {
        // A new capture session, and a projection token cannot be reused for a
        // second createVirtualDisplay on recent Android.
        val plan = planTransition(front, smooth, screen, smooth)
        assertTrue(plan.bringUp.contains(Step.CONSENT))
        assertTrue(plan.bringUp.contains(Step.BACKGROUND))
        assertTrue(plan.bringUp.contains(Step.CONTROL))
    }

    @Test
    fun `camera to camera closes the old one first`() {
        // Most devices will not hold two cameras open, so acquire-before-
        // teardown is impossible here and rollback is best effort.
        val plan = planTransition(front, smooth, back, smooth)
        assertTrue(plan.closeCameraFirst)
    }

    @Test
    fun `any reverse mode returning to forward restores video and foreground`() {
        for (from in listOf(screen, front, back)) {
            val plan = planTransition(from, smooth, forward, smooth)
            assertTrue(plan.bringUp.contains(Step.FORWARD_VIDEO))
            assertTrue(plan.bringUp.contains(Step.FOREGROUND))
        }
    }
}
```

- [ ] **Step 2: Run and confirm it fails**

```bash
cd AndroidClient && ./gradlew.bat :app:testDebugUnitTest --console=plain
```

Expected: compilation failure — `requirementsFor`, `planTransition`, `Placement`, `Step` unresolved.

- [ ] **Step 3: Implement the table**

`AndroidClient/app/src/main/java/com/superclone/client/MirrorState.kt`:

```kotlin
package com.superclone.client

import com.superclone.client.protocol.Protocol

/**
 * The reverse pipeline's state model, as pure functions.
 *
 * Deliberately free of Android imports: this is the part that decides what a
 * mode needs and what a change between two modes has to do, and it is the part
 * every defect so far came from. Keeping it runnable on a bare JVM means those
 * decisions can be tested without a tablet, a cable, or a person watching a
 * screen.
 */

enum class Placement { FOREGROUND, BACKGROUND }

enum class Step {
    FORWARD_VIDEO,
    CONSENT,
    FOREGROUND,
    BACKGROUND,
    CAPTURE,
    CONTROL,
    CAMERA,
    CAMERA_PERMISSION,
    ENCODER,
}

data class ModeRequirements(
    val placement: Placement,
    val forwardVideoRuns: Boolean,
    val controlAvailable: Boolean,
    val needsCameraPermission: Boolean,
    val needsProjectionConsent: Boolean,
)

private fun isCamera(mode: Int) =
    mode == Protocol.MIRROR_MODE_REVERSE_FRONT_CAMERA ||
        mode == Protocol.MIRROR_MODE_REVERSE_BACK_CAMERA

/**
 * What a mode requires to run.
 *
 * The two placements are opposite on purpose and it is not an oversight:
 * capturing the screen with the app in front would capture the app, and a
 * camera is refused to an app that is not in front. Placement therefore
 * belongs to the mode, and every transition has to adjust it.
 */
fun requirementsFor(mode: Int): ModeRequirements = when (mode) {
    Protocol.MIRROR_MODE_REVERSE_SCREEN -> ModeRequirements(
        placement = Placement.BACKGROUND,
        forwardVideoRuns = false,
        controlAvailable = true,
        needsCameraPermission = false,
        needsProjectionConsent = true,
    )
    Protocol.MIRROR_MODE_REVERSE_FRONT_CAMERA,
    Protocol.MIRROR_MODE_REVERSE_BACK_CAMERA -> ModeRequirements(
        placement = Placement.FOREGROUND,
        forwardVideoRuns = false,
        // A camera image is not the tablet's screen, so a pointer aimed at it
        // cannot mean anything. Derived, never offered as a choice.
        controlAvailable = false,
        needsCameraPermission = true,
        needsProjectionConsent = false,
    )
    else -> ModeRequirements(
        placement = Placement.FOREGROUND,
        forwardVideoRuns = true,
        controlAvailable = false,
        needsCameraPermission = false,
        needsProjectionConsent = false,
    )
}

data class TransitionPlan(
    val tearDown: Set<Step>,
    val bringUp: Set<Step>,
    /**
     * True when the old camera must be closed before the new one is opened.
     * Most devices will not hold two open at once, so the usual
     * acquire-before-teardown order is impossible and rollback is best effort.
     */
    val closeCameraFirst: Boolean,
)

/**
 * What a change from one `(mode, profile)` to another has to do.
 *
 * Note that the profile is half the key. A change of profile alone keeps the
 * mode, and an earlier version compared only modes - so it saw nothing to do
 * and the quality selector silently stopped working on a running mirror. That
 * was the original defect, and this signature is what prevents it returning.
 */
fun planTransition(fromMode: Int, fromProfile: Int, toMode: Int, toProfile: Int): TransitionPlan {
    if (fromMode == toMode) {
        if (fromProfile == toProfile) {
            return TransitionPlan(emptySet(), emptySet(), closeCameraFirst = false)
        }
        // Same source, different quality: only the encoder is rebuilt.
        return TransitionPlan(setOf(Step.ENCODER), setOf(Step.ENCODER), closeCameraFirst = false)
    }

    val from = requirementsFor(fromMode)
    val to = requirementsFor(toMode)
    val tearDown = mutableSetOf<Step>()
    val bringUp = mutableSetOf<Step>()

    if (from.forwardVideoRuns) tearDown.add(Step.FORWARD_VIDEO)
    if (to.forwardVideoRuns) bringUp.add(Step.FORWARD_VIDEO)
    if (from.controlAvailable) tearDown.add(Step.CONTROL)
    if (to.controlAvailable) bringUp.add(Step.CONTROL)

    if (fromMode == Protocol.MIRROR_MODE_REVERSE_SCREEN) tearDown.add(Step.CAPTURE)
    if (toMode == Protocol.MIRROR_MODE_REVERSE_SCREEN) {
        // Consent every time: this is a fresh capture session, and a projection
        // token cannot be reused for a second createVirtualDisplay.
        bringUp.add(Step.CONSENT)
        bringUp.add(Step.CAPTURE)
    }

    if (isCamera(fromMode)) tearDown.add(Step.CAMERA)
    if (isCamera(toMode)) {
        bringUp.add(Step.CAMERA_PERMISSION)
        bringUp.add(Step.CAMERA)
    }

    if (from.placement != to.placement) {
        bringUp.add(if (to.placement == Placement.FOREGROUND) Step.FOREGROUND else Step.BACKGROUND)
        tearDown.add(if (from.placement == Placement.FOREGROUND) Step.FOREGROUND else Step.BACKGROUND)
    } else if (to.placement == Placement.FOREGROUND && toMode == Protocol.MIRROR_MODE_FORWARD) {
        // Forward wants the app in front even when the previous mode did too,
        // because the previous mode may have been a camera that never moved it.
        bringUp.add(Step.FOREGROUND)
    }

    tearDown.add(Step.ENCODER)
    if (toMode != Protocol.MIRROR_MODE_FORWARD) bringUp.add(Step.ENCODER)

    return TransitionPlan(tearDown, bringUp, closeCameraFirst = isCamera(fromMode) && isCamera(toMode))
}
```

- [ ] **Step 4: Run the tests**

```bash
cd AndroidClient && ./gradlew.bat :app:testDebugUnitTest --console=plain
```

Expected: BUILD SUCCESSFUL, all `MirrorStateTest` tests pass.

- [ ] **Step 5: Commit**

```bash
git add AndroidClient/app/src/main/java/com/superclone/client/MirrorState.kt AndroidClient/app/src/test
git commit -m "Make the transition table something a test can read"
```

---

### Task 4: Rotation arithmetic, anchored to the measured fixture

**Files:**
- Modify: `AndroidClient/app/src/main/java/com/superclone/client/MirrorState.kt`
- Create: `AndroidClient/app/src/test/java/com/superclone/client/RotationTest.kt`
- Modify: `AndroidClient/app/src/main/java/com/superclone/client/ReverseSource.kt`

**Interfaces:**
- Produces: `fun cameraQuarterTurns(sensorOrientation: Int, deviceRotationDegrees: Int, isFront: Boolean): Int`

- [ ] **Step 1: Write the failing tests, starting from the measurement**

`AndroidClient/app/src/test/java/com/superclone/client/RotationTest.kt`:

```kotlin
package com.superclone.client

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * The fixture below is a measurement, not a derivation.
 *
 * A test written from the same formula the code uses proves only that the two
 * agree. On 2026-08-28, with the back camera (SENSOR_ORIENTATION 90) and the
 * tablet at ROTATION_90 held normally, the picture arrived 180 degrees over
 * while the preview formula asked for 0. That observation is what these tests
 * are anchored to; everything else follows from it.
 */
class RotationTest {

    @Test
    fun `the measured case comes out as one half turn`() {
        assertEquals(2, cameraQuarterTurns(sensorOrientation = 90, deviceRotationDegrees = 90, isFront = false))
    }

    @Test
    fun `the screen needs no turn`() {
        assertEquals(0, cameraQuarterTurns(sensorOrientation = 0, deviceRotationDegrees = 0, isFront = false))
    }

    @Test
    fun `turning the tablet the other way up undoes the half turn`() {
        assertEquals(0, cameraQuarterTurns(sensorOrientation = 90, deviceRotationDegrees = 270, isFront = false))
    }

    @Test
    fun `the front camera takes the opposite sign`() {
        assertEquals(0, cameraQuarterTurns(sensorOrientation = 270, deviceRotationDegrees = 90, isFront = true))
    }

    @Test
    fun `the result is always a whole number of quarter turns`() {
        for (sensor in listOf(0, 90, 180, 270)) {
            for (device in listOf(0, 90, 180, 270)) {
                for (front in listOf(true, false)) {
                    val turns = cameraQuarterTurns(sensor, device, front)
                    assertEquals("sensor=$sensor device=$device front=$front", true, turns in 0..3)
                }
            }
        }
    }
}
```

- [ ] **Step 2: Run and confirm it fails**

```bash
cd AndroidClient && ./gradlew.bat :app:testDebugUnitTest --console=plain
```

Expected: compilation failure — `cameraQuarterTurns` unresolved.

- [ ] **Step 3: Implement it in MirrorState.kt**

Append:

```kotlin
/**
 * Quarter turns the PC must apply to a camera's frames.
 *
 * The familiar Camera2 formulas answer a different question - how to show a
 * preview on the device's own screen - and using them here produced a picture
 * exactly 180 degrees out. This is anchored to that measurement instead: back
 * camera, sensor 90, device at ROTATION_90, correct answer 180.
 *
 * `deviceRotationDegrees` follows the `Display.getRotation()` convention,
 * measured anticlockwise from the device's natural orientation. An
 * OrientationEventListener reports clockwise degrees and must be converted
 * before it reaches here - changing the source without changing the sense is
 * what made an earlier fix change nothing at all.
 */
fun cameraQuarterTurns(sensorOrientation: Int, deviceRotationDegrees: Int, isFront: Boolean): Int {
    val degrees = if (isFront) {
        (sensorOrientation - deviceRotationDegrees + 360) % 360
    } else {
        (sensorOrientation + deviceRotationDegrees) % 360
    }
    return (degrees / 90) % 4
}
```

- [ ] **Step 4: Run the tests**

```bash
cd AndroidClient && ./gradlew.bat :app:testDebugUnitTest --console=plain
```

Expected: BUILD SUCCESSFUL, all `RotationTest` tests pass.

- [ ] **Step 5: Use it from CameraSource**

In `ReverseSource.kt`, replace the inline `sensorRotation = if (facing == ...) ... else ...` block with:

```kotlin
        sensorRotation = cameraQuarterTurns(
            sensorOrientation = sensorOrientation,
            deviceRotationDegrees = deviceDegrees,
            isFront = facing == CameraCharacteristics.LENS_FACING_FRONT,
        ) * 90
```

- [ ] **Step 6: Build the client**

```bash
cd AndroidClient && ./gradlew.bat :app:assembleDebug --console=plain
```

Expected: BUILD SUCCESSFUL.

- [ ] **Step 7: Commit**

```bash
git add AndroidClient/app/src/main/java/com/superclone/client/MirrorState.kt AndroidClient/app/src/main/java/com/superclone/client/ReverseSource.kt AndroidClient/app/src/test/java/com/superclone/client/RotationTest.kt
git commit -m "Anchor the camera rotation to what was measured, not to the preview formula"
```

---

### Task 5: Which status the PC believes

**Files:**
- Create: `WindowsServer/MirrorState.h`
- Modify: `WindowsServer/Tests/TestMain.cpp`

**Interfaces:**
- Consumes: `MirrorStatus` from Task 2.
- Produces, in `MirrorState.h`:
  - `struct MirrorTracker` with `unsigned pendingRevision`, `unsigned highestTerminalRevision`, `bool hasPending`
  - `enum class StatusVerdict { ApplyTerminal, ResetTimer, Drop }`
  - `StatusVerdict JudgeStatus(const MirrorTracker&, const MirrorStatus&)`
  - `bool RevisionAtLeast(uint32_t a, uint32_t b)` — wrap-safe `a >= b`

- [ ] **Step 1: Write the failing tests**

Add to `WindowsServer/Tests/TestMain.cpp`:

```cpp
#include "MirrorState.h"

static MirrorStatus MakeStatus(uint32_t rev, uint8_t result, bool unsolicited) {
    MirrorStatus s{};
    s.revision = rev;
    s.result = result;
    s.unsolicited = unsolicited;
    return s;
}

static void TestUnsolicitedIsAlwaysAccepted() {
    // The canonical case: another app takes the camera while revision 5 is in
    // flight. The report carries an older revision and is the only account of
    // what actually happened, so dropping it would leave the dashboard
    // describing a mode that stopped existing.
    MirrorTracker t{};
    t.hasPending = true;
    t.pendingRevision = 5;
    t.highestTerminalRevision = 4;
    const auto verdict = JudgeStatus(t, MakeStatus(4, MIRROR_RESULT_APPLIED, true));
    CHECK(verdict == StatusVerdict::ApplyTerminal, "unsolicited status is accepted despite an older revision");
}

static void TestStaleTerminalIsDropped() {
    MirrorTracker t{};
    t.highestTerminalRevision = 20;
    const auto verdict = JudgeStatus(t, MakeStatus(19, MIRROR_RESULT_APPLIED, false));
    CHECK(verdict == StatusVerdict::Drop, "a terminal older than the highest answered is dropped");
}

static void TestRolledBackCountsAsAnswered() {
    // Saying "highest applied" was wrong: RolledBack and Stopped answer a
    // revision too, and a late reply for an earlier one must not get in.
    MirrorTracker t{};
    t.highestTerminalRevision = 20;
    const auto verdict = JudgeStatus(t, MakeStatus(19, MIRROR_RESULT_ROLLED_BACK, false));
    CHECK(verdict == StatusVerdict::Drop, "rolled-back answers still block older replies");
}

static void TestLateReplyForPendingIsStillAccepted() {
    // The dashboard gave up waiting, but the reply still describes the present.
    MirrorTracker t{};
    t.hasPending = false;
    t.highestTerminalRevision = 4;
    const auto verdict = JudgeStatus(t, MakeStatus(5, MIRROR_RESULT_APPLIED, false));
    CHECK(verdict == StatusVerdict::ApplyTerminal, "a late terminal for a newer revision is accepted");
}

static void TestProgressOnlyForThePendingRevision() {
    MirrorTracker t{};
    t.hasPending = true;
    t.pendingRevision = 11;
    t.highestTerminalRevision = 9;
    CHECK(JudgeStatus(t, MakeStatus(11, MIRROR_RESULT_IN_PROGRESS, false)) == StatusVerdict::ResetTimer,
          "progress for the pending revision resets the timer");
    CHECK(JudgeStatus(t, MakeStatus(10, MIRROR_RESULT_IN_PROGRESS, false)) == StatusVerdict::Drop,
          "progress for a superseded revision is dropped");
}

static void TestRevisionComparisonSurvivesWrapAround() {
    CHECK(RevisionAtLeast(0u, 0xFFFFFFFFu), "0 is newer than 0xFFFFFFFF after a wrap");
    CHECK(!RevisionAtLeast(0xFFFFFFFFu, 0u), "0xFFFFFFFF is not newer than 0");
    CHECK(RevisionAtLeast(7u, 5u), "ordinary ordering still holds");
}
```

Call all six from `main`.

- [ ] **Step 2: Run and confirm it fails**

```bash
msbuild "WindowsServer/SuperCloneServer.sln" /p:Configuration=Release /p:Platform=x64 /v:minimal
```

Expected: compile errors — `MirrorState.h` not found.

- [ ] **Step 3: Implement it**

`WindowsServer/MirrorState.h`:

```cpp
#pragma once

#include "Protocol.h"
#include <cstdint>

namespace superclone {

// Which of the PC's revisions have been answered, and which is outstanding.
struct MirrorTracker {
    uint32_t pendingRevision = 0;
    uint32_t highestTerminalRevision = 0;
    bool     hasPending = false;
};

enum class StatusVerdict {
    ApplyTerminal,  // this describes the present; adopt it
    ResetTimer,     // progress on the outstanding request; keep waiting
    Drop,           // superseded; it cannot change anything
};

// Wrap-safe "a is at least b". Comparing the values directly inverts the
// ordering once the counter passes 0xFFFFFFFF, so the difference is taken as a
// signed quantity instead.
inline bool RevisionAtLeast(uint32_t a, uint32_t b) {
    return int32_t(a - b) >= 0;
}

// One rule, with its cases derived from it: a status is accepted when it
// describes the present, and dropped only when a newer revision has already
// been answered.
inline StatusVerdict JudgeStatus(const MirrorTracker& tracker, const MirrorStatus& status) {
    if (status.result == MIRROR_RESULT_IN_PROGRESS) {
        // Progress reports on work, not on the present. TCP orders each
        // direction separately, so progress for a request the user has already
        // moved past can still arrive; letting it through would restart the
        // wrong wait and describe the wrong request.
        const bool isPending = tracker.hasPending && status.revision == tracker.pendingRevision;
        return isPending ? StatusVerdict::ResetTimer : StatusVerdict::Drop;
    }
    // Nothing was asked for; this is the tablet volunteering what is now true.
    if (status.unsolicited) return StatusVerdict::ApplyTerminal;
    if (!RevisionAtLeast(status.revision, tracker.highestTerminalRevision)) {
        return StatusVerdict::Drop;
    }
    return StatusVerdict::ApplyTerminal;
}

} // namespace superclone
```

- [ ] **Step 4: Run the tests**

```bash
msbuild "WindowsServer/SuperCloneServer.sln" /p:Configuration=Release /p:Platform=x64 /v:minimal
```

Then run `WindowsServer\x64\Release\SuperCloneTests.exe`.

Expected: all checks pass, exit code 0.

- [ ] **Step 5: Commit**

```bash
git add WindowsServer/MirrorState.h WindowsServer/Tests/TestMain.cpp
git commit -m "Decide which status the PC believes, once, in one function"
```

---

### Task 6: The dashboard reads the applied state

**Files:**
- Modify: `WindowsServer/StatusBoard.h`
- Modify: `WindowsServer/AppUi.cpp`
- Modify: `WindowsServer/Main.cpp`
- Modify: `WindowsServer/Settings.cpp`

**Interfaces:**
- Consumes: `MirrorTracker`, `JudgeStatus` from Task 5; `MirrorRequest`/`EncodeMirrorRequest` from Task 2.
- Produces: `StatusBoard` fields `desiredMode`, `desiredProfile`, `desiredRevision`, `appliedMode`, `appliedProfile`, `appliedWidth`, `appliedHeight`, `appliedFps`, `appliedRotation`, `appliedResult`, `appliedReason`, `mirrorPending`, `modeRequest`.

- [ ] **Step 1: Replace the mirror block in StatusBoard.h**

Delete the existing `mirrorState`, `mirrorDesired`, `mirrorPending`, `mirrorRequestId`, `directionRequest`, `mirrorSource`, `mirrorProfile`, `appliedSource`, `appliedProfile`, `mirrorConfigRequest` fields and put in their place:

```cpp
    // The reverse pipeline, as one state.
    //
    // Direction and source used to be separate fields with separate messages
    // and separate apply paths, and nothing owned the combination - which is
    // where every defect came from. A single mode cannot hold a contradiction.
    //
    //   modeRequest    : -1 none, else the mode the UI thread wants. The UI
    //                    never touches the network; Main's loop picks this up.
    //   desired*       : what we asked for, and the revision we asked it under.
    //   applied*       : what the tablet says is running. The window renders
    //                    this and nothing else.
    //   mirrorPending  : a request the tablet has not answered. Shown as
    //                    pending rather than as fact.
    std::atomic<int>      modeRequest{ -1 };
    std::atomic<int>      desiredMode{ 0 };
    std::atomic<int>      desiredProfile{ 0 };
    std::atomic<unsigned> desiredRevision{ 0 };
    std::atomic<int>      appliedMode{ 0 };
    std::atomic<int>      appliedProfile{ 0 };
    std::atomic<unsigned> appliedWidth{ 0 };
    std::atomic<unsigned> appliedHeight{ 0 };
    std::atomic<unsigned> appliedFps{ 0 };
    std::atomic<unsigned> appliedRotation{ 0 };
    std::atomic<int>      appliedResult{ 0 };
    std::atomic<int>      appliedReason{ 0 };
    std::atomic<bool>     mirrorPending{ false };
```

- [ ] **Step 2: Make both dashboard rows write the mode**

In `AppUi.cpp`, replace the `kIdDirToTablet` / `kIdDirToPc` / `kIdSrc*` handlers with:

```cpp
        } else if (id == kIdDirToTablet) {
            Status().modeRequest.store(MIRROR_MODE_FORWARD);
            Status().applyRequested.store(true);
        } else if (id == kIdDirToPc) {
            // The direction row picks "reverse"; which reverse is whatever the
            // source row already says, so the two rows never disagree.
            const int src = Status().desiredMode.load();
            Status().modeRequest.store(
                src == MIRROR_MODE_FORWARD ? MIRROR_MODE_REVERSE_SCREEN : src);
            Status().applyRequested.store(true);
        } else if (id == kIdSrcScreen || id == kIdSrcFront || id == kIdSrcBack) {
            // Choosing a source implies the reverse direction: there is no
            // sense in which the tablet sends its camera to itself, so the
            // direction row follows rather than having to be set as well.
            Status().modeRequest.store(
                id == kIdSrcScreen ? MIRROR_MODE_REVERSE_SCREEN
                : id == kIdSrcFront ? MIRROR_MODE_REVERSE_FRONT_CAMERA
                                    : MIRROR_MODE_REVERSE_BACK_CAMERA);
            Status().applyRequested.store(true);
        } else if (id == kIdMq60 || id == kIdMqSharp || id == kIdMqMax) {
            Status().desiredProfile.store(
                id == kIdMq60 ? MIRROR_PROFILE_SMOOTH
                : id == kIdMqSharp ? MIRROR_PROFILE_SHARP : MIRROR_PROFILE_MAX);
            // A profile change is a transition in its own right, so it is
            // requested the same way a mode change is.
            Status().modeRequest.store(Status().desiredMode.load());
            Status().applyRequested.store(true);
        }
```

- [ ] **Step 3: Render the applied state**

In `AppUi.cpp`'s paint function, replace the mirror headline and Showing/Live lines with:

```cpp
    const int appliedMode = s.appliedMode.load();
    const bool mirroring = appliedMode != MIRROR_MODE_FORWARD;
    const bool mirrorPending = s.mirrorPending.load();
```

and the Showing line with:

```cpp
    if (mirroring) {
        line(L"Showing", appliedMode == MIRROR_MODE_REVERSE_FRONT_CAMERA
                             ? L"Tablet front camera -> PC"
                       : appliedMode == MIRROR_MODE_REVERSE_BACK_CAMERA
                             ? L"Tablet back camera -> PC"
                             : L"Tablet screen -> PC");
    } else {
        const std::string showing = s.GetText(&s.showingTarget);
        line(L"Showing", showing.empty() ? L"-" : Widen(showing));
    }
```

and add a Control line immediately after it:

```cpp
    // Availability, not a setting. A camera image is not the tablet's screen,
    // so control has nothing to point at while one is the source.
    if (mirroring) {
        line(L"Control", appliedMode == MIRROR_MODE_REVERSE_SCREEN
                             ? L"Mouse and keyboard"
                             : L"Unavailable with a camera");
    }
```

- [ ] **Step 4: Show the reason in words**

Add above the paint function:

```cpp
// The tablet names why a mode did not apply. The number belongs in the log;
// what reaches the window is a sentence.
static const wchar_t* ReasonText(int reason) {
    switch (reason) {
    case MIRROR_REASON_CAMERA_PERMISSION:   return L"Camera permission was refused";
    case MIRROR_REASON_CAMERA_UNAVAILABLE:  return L"The camera is in use by another app";
    case MIRROR_REASON_PROFILE_UNSUPPORTED: return L"The tablet cannot encode that quality";
    case MIRROR_REASON_ENCODER_FAILED:      return L"The tablet's encoder would not start";
    case MIRROR_REASON_CONSENT_DENIED:      return L"Screen sharing was not allowed";
    case MIRROR_REASON_ACTIVITY_UNAVAILABLE:return L"The tablet app could not come forward";
    case MIRROR_REASON_TABLET_TIMEOUT:      return L"The tablet took too long";
    case MIRROR_REASON_THERMAL:             return L"The tablet is too hot for that mode";
    default:                                return nullptr;
    }
}
```

and render it where the note is drawn:

```cpp
    const wchar_t* reason = ReasonText(s.appliedReason.load());
    if (reason) {
        SetTextColor(dc, RGB(230, 180, 60));
        TextOutW(dc, 24, 632, reason, int(wcslen(reason)));
    } else {
        const std::string note = s.GetText(&s.note);
        if (!note.empty()) {
            SetTextColor(dc, RGB(150, 158, 172));
            const std::wstring w = Widen(note);
            TextOutW(dc, 24, 632, w.c_str(), int(w.size()));
        }
    }
```

- [ ] **Step 5: Send the whole desired state from Main**

In `Main.cpp`, replace the `directionRequest` and `mirrorConfigRequest` blocks with:

```cpp
            if (Status().modeRequest.load() >= 0) {
                const int wantMode = Status().modeRequest.exchange(-1);
                const unsigned rev = Status().desiredRevision.fetch_add(1) + 1;
                MirrorRequest req{};
                req.revision = rev;
                req.mode = uint8_t(wantMode);
                req.profile = uint8_t(Status().desiredProfile.load());
                if (connectionMgr.SendMirrorRequest(req)) {
                    Status().desiredMode.store(wantMode);
                    Status().mirrorPending.store(true);
                    mirrorTracker.hasPending = true;
                    mirrorTracker.pendingRevision = rev;
                    mirrorRequestDeadline = std::chrono::steady_clock::now()
                                          + std::chrono::seconds(8);
                    std::cout << "[mirror] #" << rev << " mode=" << wantMode
                              << " profile=" << int(req.profile) << std::endl;
                } else {
                    Status().mirrorPending.store(false);
                    mirrorTracker.hasPending = false;
                    Status().SetText(&Status().note,
                                     "Could not reach the tablet - nothing changed");
                }
            }
```

and route the incoming status through the judgement:

```cpp
            [&reverseSink, &mirrorTracker](const MirrorStatus& st) {
                switch (JudgeStatus(mirrorTracker, st)) {
                case StatusVerdict::Drop:
                    return;
                case StatusVerdict::ResetTimer:
                    // Progress on the outstanding request. The tablet repeats
                    // this while it works, so the timeout means silence rather
                    // than slowness and a consent dialog can stay open.
                    Status().SetText(&Status().note, "Waiting for the tablet...");
                    return;
                case StatusVerdict::ApplyTerminal:
                    break;
                }
                if (!st.unsolicited) {
                    mirrorTracker.highestTerminalRevision = st.revision;
                    mirrorTracker.hasPending = false;
                }
                Status().mirrorPending.store(false);
                Status().appliedMode.store(st.mode);
                Status().appliedProfile.store(st.profile);
                Status().appliedWidth.store(st.width);
                Status().appliedHeight.store(st.height);
                Status().appliedFps.store(st.fps);
                Status().appliedRotation.store(st.quarterTurns * 90u);
                Status().appliedResult.store(st.result);
                Status().appliedReason.store(st.reason);
                Status().desiredMode.store(st.mode);
                Status().desiredProfile.store(st.profile);
                reverseSink.SetRotation(st.quarterTurns);
            },
```

Declare `MirrorTracker mirrorTracker;` alongside `mirrorRequestDeadline`, and
change `ConnectionManager::SendMirrorRequest` and
`ProtocolSession::SendMirrorRequest` to take a `const MirrorRequest&` and send
`EncodeMirrorRequest`'s output.

- [ ] **Step 6: Persist the new fields**

In `Settings.cpp`, replace the `mirrorSource` / `mirrorProfile` save and load lines with:

```cpp
        << "mirrorMode=" << Status().desiredMode.load() << "\n"
        << "mirrorProfile=" << Status().desiredProfile.load() << "\n"
```

and

```cpp
                else if (key == "mirrorMode") Status().desiredMode.store(ClampInt(n, 0, 3));
                else if (key == "mirrorProfile") Status().desiredProfile.store(ClampInt(n, 0, 2));
```

- [ ] **Step 7: Build and run the tests**

```bash
msbuild "WindowsServer/SuperCloneServer.sln" /p:Configuration=Release /p:Platform=x64 /v:minimal
```

Then run `WindowsServer\x64\Release\SuperCloneTests.exe`.

Expected: BUILD SUCCESSFUL and all checks pass.

- [ ] **Step 8: Commit**

```bash
git add WindowsServer/StatusBoard.h WindowsServer/AppUi.cpp WindowsServer/Main.cpp WindowsServer/Settings.cpp WindowsServer/Protocol.h WindowsServer/Protocol.cpp WindowsServer/Connection
git commit -m "Let the dashboard show only what the tablet says is running"
```

---

### Task 7: The serialized transition executor

**Files:**
- Modify: `AndroidClient/app/src/main/java/com/superclone/client/ReverseCaptureService.kt`
- Modify: `AndroidClient/app/src/main/java/com/superclone/client/MainActivity.kt`

**Interfaces:**
- Consumes: `planTransition`, `requirementsFor` from Task 3; the protocol from Task 2.
- Produces: `fun ReverseCaptureService.requestMode(revision: Int, mode: Int, profile: Int)`

- [ ] **Step 1: Add the executor to the service**

In `ReverseCaptureService.kt`, add:

```kotlin
    // Transitions run one at a time, on one thread.
    //
    // Revisions keep the PC's view honest; they do nothing about two
    // transitions executing at once. Clicking through three sources quickly
    // could start one, let the next in during a permission callback, and have
    // a third arrive while the first was rolling back - leaving the device
    // holding resources from three different modes.
    private val transitionExecutor = java.util.concurrent.Executors.newSingleThreadExecutor { r ->
        Thread(r, "scln-transition").apply { isDaemon = true }
    }

    // The newest thing asked for. A transition re-reads this at every point
    // where it waits, and abandons itself if it has been superseded - so
    // intermediate revisions may be skipped entirely, which is correct: the
    // user is asking about the destination, not the journey.
    @Volatile private var latestRevision = 0
    @Volatile private var latestMode = Protocol.MIRROR_MODE_FORWARD
    @Volatile private var latestProfile = Protocol.MIRROR_PROFILE_SMOOTH

    fun requestMode(revision: Int, mode: Int, profile: Int) {
        latestRevision = revision
        latestMode = mode
        latestProfile = profile
        transitionExecutor.execute { runTransition(revision) }
    }

    /** True while this transition is still the newest thing asked for. */
    private fun stillCurrent(revision: Int) = revision == latestRevision

    private fun runTransition(revision: Int) {
        if (!stillCurrent(revision)) return
        val fromMode = appliedMode
        val fromProfile = appliedProfile
        val toMode = latestMode
        val toProfile = latestProfile
        val plan = planTransition(fromMode, fromProfile, toMode, toProfile)
        if (plan.tearDown.isEmpty() && plan.bringUp.isEmpty()) {
            listener?.onModeApplied(revision, fromMode, fromProfile, Protocol.MIRROR_RESULT_APPLIED, Protocol.MIRROR_REASON_NONE)
            return
        }
        listener?.onModeProgress(revision, Protocol.MIRROR_REASON_NONE)
        applyPlan(revision, plan, fromMode, fromProfile, toMode, toProfile)
    }
```

- [ ] **Step 2: Extend the service listener**

Replace the `Listener` interface with:

```kotlin
    interface Listener {
        fun onCaptureState(active: Boolean, detail: String)
        /** The transition settled. `result` and `reason` follow the protocol. */
        fun onModeApplied(revision: Int, mode: Int, profile: Int, result: Int, reason: Int)
        /** Still working. Repeated while a transition runs so the PC's timeout
         *  measures silence rather than slowness. */
        fun onModeProgress(revision: Int, stage: Int)
    }
```

- [ ] **Step 3: Implement applyPlan**

```kotlin
    private fun applyPlan(
        revision: Int,
        plan: TransitionPlan,
        fromMode: Int,
        fromProfile: Int,
        toMode: Int,
        toProfile: Int,
    ) {
        // Anything the user has to answer happens with the activity in front,
        // before the app is moved to wherever the target finally wants it. The
        // other order raises a consent dialog behind a backgrounded app, where
        // nobody can answer it.
        if (plan.bringUp.contains(Step.CAMERA_PERMISSION) || plan.bringUp.contains(Step.CONSENT)) {
            listener?.onModeProgress(revision, Protocol.MIRROR_REASON_NONE)
            val granted = listener?.let { requestUserPrerequisites(toMode) } ?: false
            if (!granted) {
                listener?.onModeApplied(revision, fromMode, fromProfile,
                    Protocol.MIRROR_RESULT_ROLLED_BACK,
                    if (plan.bringUp.contains(Step.CONSENT)) Protocol.MIRROR_REASON_CONSENT_DENIED
                    else Protocol.MIRROR_REASON_CAMERA_PERMISSION)
                return
            }
        }
        if (!stillCurrent(revision)) return

        val placement = requirementsFor(toMode).placement
        if (!movePlacement(placement)) {
            listener?.onModeApplied(revision, fromMode, fromProfile,
                Protocol.MIRROR_RESULT_ROLLED_BACK, Protocol.MIRROR_REASON_ACTIVITY_UNAVAILABLE)
            return
        }
        if (!stillCurrent(revision)) return

        if (toMode == Protocol.MIRROR_MODE_FORWARD) {
            stopCapture(Protocol.REV_STOP_USER, "Returned to drawing")
            listener?.onModeApplied(revision, toMode, toProfile,
                Protocol.MIRROR_RESULT_APPLIED, Protocol.MIRROR_REASON_NONE)
            return
        }

        val ok = capture?.applyMode(toMode, toProfile, plan.closeCameraFirst) ?: startFor(toMode, toProfile)
        if (ok) {
            listener?.onModeApplied(revision, toMode, toProfile,
                Protocol.MIRROR_RESULT_APPLIED, Protocol.MIRROR_REASON_NONE)
        } else {
            // Restore what was last fully applied - never the half-built state
            // we were abandoning.
            val restored = capture?.applyMode(fromMode, fromProfile, plan.closeCameraFirst) ?: false
            listener?.onModeApplied(revision, if (restored) fromMode else Protocol.MIRROR_MODE_FORWARD,
                fromProfile,
                if (restored) Protocol.MIRROR_RESULT_ROLLED_BACK else Protocol.MIRROR_RESULT_STOPPED,
                Protocol.MIRROR_REASON_ENCODER_FAILED)
        }
    }
```

- [ ] **Step 4: Route the PC's request into the executor**

In `MainActivity.kt`, replace the whole `onMirrorRequest` body with:

```kotlin
                override fun onMirrorRequest(revision: Int, mode: Int, profile: Int) {
                    // One entry point. The service decides what the change
                    // means and serializes it; this only forwards.
                    reverseService?.requestMode(revision, mode, profile)
                        ?: connectionManager?.sendMirrorStatus(
                            revision, Protocol.MIRROR_MODE_FORWARD,
                            profile, 0, 0, 0, 0,
                            Protocol.MIRROR_RESULT_STOPPED,
                            Protocol.MIRROR_REASON_ACTIVITY_UNAVAILABLE, false)
                }
```

and implement the two new listener methods to send status:

```kotlin
        override fun onModeApplied(revision: Int, mode: Int, profile: Int, result: Int, reason: Int) {
            val service = reverseService
            connectionManager?.sendMirrorStatus(
                revision, mode, profile,
                service?.appliedWidth ?: 0, service?.appliedHeight ?: 0,
                service?.appliedFps ?: 0, (service?.appliedRotation ?: 0) / 90,
                result, reason, false)
        }

        override fun onModeProgress(revision: Int, stage: Int) {
            connectionManager?.sendMirrorStatus(
                revision, reverseService?.appliedMode ?: Protocol.MIRROR_MODE_FORWARD,
                reverseService?.appliedProfile ?: Protocol.MIRROR_PROFILE_SMOOTH,
                0, 0, 0, 0, Protocol.MIRROR_RESULT_IN_PROGRESS, stage, false)
        }
```

- [ ] **Step 5: Build the client**

```bash
cd AndroidClient && ./gradlew.bat :app:assembleDebug --console=plain
```

Expected: BUILD SUCCESSFUL.

- [ ] **Step 6: Commit**

```bash
git add AndroidClient/app/src/main/java/com/superclone/client/ReverseCaptureService.kt AndroidClient/app/src/main/java/com/superclone/client/MainActivity.kt
git commit -m "Run one transition at a time, and abandon the ones overtaken"
```

---

### Task 8: On the device

**Files:** none — this task verifies.

- [ ] **Step 1: Confirm what is running before believing anything**

```bash
powershell -c "Get-Process SuperCloneServer | Select-Object Path"
```

Expected: a path containing `Screen clone`, **not** `\x\`. A stale fork binary with the same filename cost a full day of testing on 2026-08-28.

Then install and verify the APK matches byte-for-byte:

```bash
adb install -r AndroidClient/app/build/outputs/apk/debug/app-debug.apk
```

- [ ] **Step 2: Walk the transition matrix**

With the log captured (`.\SuperCloneServer.exe 2>&1 | Tee-Object -FilePath superclone.log`), perform in order: Screen → Front → Back → Front → Screen → each quality → Forward.

Expected in the log: every `[mirror] #N mode=` is answered by a status with the same revision, and the dashboard's Showing line always matches what the window displays.

- [ ] **Step 3: Confirm the camera is upright**

Front and back camera, tablet held normally. Expected: upright in the SuperClone window and in OBS's "DirectShow Softcam" source.

- [ ] **Step 4: Confirm a refusal reports itself**

Deny the camera permission when asked. Expected: the mirror stays on its previous source, and the dashboard reads "Camera permission was refused".

- [ ] **Step 5: Commit the observed results**

```bash
git commit --allow-empty -m "Record the device walk-through of the reverse mode state model"
```

---

## Self-Review

**Spec coverage:**

| Spec section | Task |
|---|---|
| §1 The state | 3 (Kotlin), 6 (StatusBoard) |
| §2 Mode requirements | 3 (`requirementsFor`) |
| §3 Wire format | 2 |
| §3 Version negotiation | 2 (short-payload fallback); the handshake byte is deferred — see below |
| §4 Sequence, abandonment | 7 |
| §4 Transitions, profile-only, camera-to-camera | 3, 7 |
| §5 Rotation | 4 |
| §6 Status acceptance | 5, 6 |
| §7 Dashboard rules | 6 |
| §8 Testing | 1, 3, 4, 5, 8 |

**Known gap, recorded rather than hidden:** the spec's handshake version byte is
not implemented in these tasks. Task 2 gives both sides tolerant parsing, which
covers an old tablet meeting a new PC, but a new PC meeting an old tablet is
still resolved by payload length rather than by negotiation. This is safe here
because both ends are built and installed together from this repository, and it
should be closed before any build ships to a device we do not update in the same
step. It is deliberately out of these tasks so the state model can be proven
first.

**Also deferred to the device walk-through (Task 8) rather than built blind:**
the orientation listener with hysteresis (§5). Task 4 corrects the arithmetic
and anchors it to the measurement; the live-follow behaviour needs the device to
tune against, and the current `Display.getRotation()` reading was shown to be
the real physical orientation on this tablet, so it is not blocking.

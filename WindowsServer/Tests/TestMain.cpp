// Dependency-free test harness. The server links only against the Windows SDK
// and adding a test framework would be the first exception; a hundred lines of
// assert plumbing is cheaper than that precedent.
#include <cstdio>

static int g_Failures = 0;
static int g_Checks = 0;

static void Check(bool ok, const char* name, const char* detail) {
    ++g_Checks;
    if (ok) return;
    ++g_Failures;
    std::printf("FAIL  %s\n      %s\n", name, detail);
}

#define CHECK(cond, name) Check((cond), (name), #cond)
// The static_cast<long long> below exists only to feed %lld in the printed
// message; va_/vb_ keep whatever type `a`/`b` deduced to, and it's THAT
// comparison that decides pass/fail. Move the cast in front of the
// comparison and it stops being a formatting convenience and starts
// changing the answer: RevisionAtLeast(0u, 0xFFFFFFFFu) must see the
// uint32_t wrap, and casting both sides to a wider signed type first would
// make the wrapped revision compare as a large positive number instead,
// silently flipping the result the wraparound test exists to catch.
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
    CHECK_EQ(2 + 2, 4, "harness reports a pass");
}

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

static void TestUnsolicitedInProgressIsNotTerminal() {
    // Task 7 has the tablet send unsolicited IN_PROGRESS pulses for the
    // on-tablet "Mirror to PC" toggle - progress that answers no PC
    // revision at all. The order JudgeStatus used to check in ("unsolicited
    // first") treated any such pulse as terminal and let the caller install
    // it as the present: zeroed width/height/fps/quarterTurns over a mirror
    // that was actually still running at its real geometry - the live
    // camera picture visibly un-rotating on screen for the length of the
    // consent wait. IN_PROGRESS must never be terminal, solicited or not.
    MirrorTracker t{};
    t.hasPending = true;
    t.pendingRevision = 7;
    t.highestTerminalRevision = 6;

    const auto forPending = JudgeStatus(t, MakeStatus(7, MIRROR_RESULT_IN_PROGRESS, true));
    CHECK(forPending != StatusVerdict::ApplyTerminal, "unsolicited IN_PROGRESS is never terminal");
    CHECK(forPending == StatusVerdict::ResetTimer,
          "unsolicited IN_PROGRESS for the pending revision still resets the timer - "
          "it is progress, not a reply");

    const auto forOther = JudgeStatus(t, MakeStatus(3, MIRROR_RESULT_IN_PROGRESS, true));
    CHECK(forOther != StatusVerdict::ApplyTerminal, "unsolicited IN_PROGRESS is never terminal, even off-revision");
    CHECK(forOther == StatusVerdict::Drop,
          "unsolicited IN_PROGRESS for a revision that is not pending is dropped, not applied");
}

static void TestUnsolicitedAcceptedEvenWhenStale() {
    // ApplyTerminal here does not license the caller to write status.revision
    // into highestTerminalRevision: an unsolicited status is accepted no
    // matter how old its revision is, so a caller that assigns instead of
    // taking the max would drag highestTerminalRevision backwards and let a
    // later, already-answered reply back in. See the contract comment on
    // MirrorTracker.
    MirrorTracker t{};
    t.highestTerminalRevision = 20;
    const auto verdict = JudgeStatus(t, MakeStatus(4, MIRROR_RESULT_APPLIED, true));
    CHECK(verdict == StatusVerdict::ApplyTerminal, "unsolicited status is accepted even when its revision is stale");
}

int main() {
    TestHarnessItself();
    TestMirrorRequestRoundTrip();
    TestMirrorStatusRoundTrip();
    TestShortStatusReadsAsVersionOne();
    TestEmptyStatusIsRejected();
    TestOversizedStatusIgnoresTheExtra();
    TestUnsolicitedIsAlwaysAccepted();
    TestStaleTerminalIsDropped();
    TestRolledBackCountsAsAnswered();
    TestLateReplyForPendingIsStillAccepted();
    TestProgressOnlyForThePendingRevision();
    TestUnsolicitedInProgressIsNotTerminal();
    TestRevisionComparisonSurvivesWrapAround();
    TestUnsolicitedAcceptedEvenWhenStale();
    std::printf("\n%d checks, %d failures\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}

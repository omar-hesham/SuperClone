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

int main() {
    TestHarnessItself();
    TestMirrorRequestRoundTrip();
    TestMirrorStatusRoundTrip();
    TestShortStatusReadsAsVersionOne();
    TestEmptyStatusIsRejected();
    TestOversizedStatusIgnoresTheExtra();
    std::printf("\n%d checks, %d failures\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}

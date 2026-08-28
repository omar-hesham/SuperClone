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

int main() {
    TestHarnessItself();
    std::printf("\n%d checks, %d failures\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}

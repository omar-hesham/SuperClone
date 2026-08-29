#pragma once

#include "Protocol.h"
#include <atomic>
#include <cstdint>

namespace superclone {

// Which of the PC's revisions have been answered, and which is outstanding.
//
// Read and written from two threads with no lock between them: the socket
// reader thread (the mirror-status callback, which calls JudgeStatus and
// then updates highestTerminalRevision/hasPending on an accepted terminal
// status) and the main loop thread (which sets hasPending/pendingRevision
// when it sends a new request, and clears hasPending on an 8s timeout or a
// lost session). Every neighbouring StatusBoard field already crosses
// threads this same way via std::atomic, so these three follow the same
// convention rather than introducing a second synchronization style for
// one struct. Without it: the main loop's 8s-timeout clear of hasPending
// (a plain bool write) racing the reader thread's read of it inside
// JudgeStatus is a data race with no defined outcome, not merely a stale
// read -- readable as "eventually consistent" only by accident of how a
// particular compiler happens to lower a bool store/load today.
//
// Write order matters even with atomics: pendingRevision is always stored
// before hasPending is set true (see Main.cpp), never the reverse. Setting
// hasPending first would let the reader thread observe hasPending==true
// against a not-yet-updated pendingRevision from a previous request --
// atomicity of each field individually does not make the pair consistent,
// only their write order does. Because every store here uses the default
// (sequentially consistent) memory order, that program order is guaranteed
// to be what any other thread observes too.
//
// Caller's contract for highestTerminalRevision: only bump it, never set it
// outright from a status's revision. On the solicited path that distinction
// is invisible -- JudgeStatus already refused any ApplyTerminal whose
// revision is below highestTerminalRevision, so the two happen to agree.
// But an unsolicited status returns ApplyTerminal regardless of its
// revision (see JudgeStatus), so a caller that writes
// `highestTerminalRevision = status.revision` unconditionally can drag it
// backwards on a stale unsolicited report. That reopens the door this
// tracker exists to close: a later, in-order reply for an earlier request
// would then compare against a highestTerminalRevision that no longer
// reflects what has actually been answered, and get accepted when it
// should be dropped. Always take the max of the two instead.
struct MirrorTracker {
    std::atomic<uint32_t> pendingRevision{ 0 };
    std::atomic<uint32_t> highestTerminalRevision{ 0 };
    std::atomic<bool>     hasPending{ false };
    // Set by the status callback on every ResetTimer verdict, consumed by the
    // main loop to push the request deadline out. The verdict existed and its
    // comment promised "the timeout means silence rather than slowness" - but
    // nothing ever carried it to the deadline, so a transition that took nine
    // honest seconds was declared dead at eight while reporting progress every
    // two. Flag rather than timestamp: the main loop owns the clock.
    std::atomic<bool>     progressSeen{ false };
    // Set when an InProgress pulse carries stage AWAITING_USER_ACTION - the
    // tablet's explicit "my window cannot come up, wake me" - consumed by the
    // main loop to fire the shell wake immediately instead of waiting out the
    // silence timer (which plain progress pulses would otherwise disarm).
    std::atomic<bool>     wakeRequested{ false };
};

enum class StatusVerdict {
    ApplyTerminal,  // this describes the present; adopt it
    ResetTimer,     // progress on the outstanding request; keep waiting
    Drop,           // superseded; it cannot change anything
};

// Wrap-safe "a is at least b". Comparing the values directly inverts the
// ordering once the counter passes 0xFFFFFFFF, so the difference is taken as a
// signed quantity instead.
//
// int32_t(a - b) converts an out-of-range unsigned value to a signed type,
// which C++17 leaves implementation-defined rather than undefined. This
// relies on MSVC defining that conversion as a bit reinterpretation of the
// unsigned result (two's-complement wraparound) -- the behavior every
// mainstream toolchain uses in practice, but not one the standard guarantees.
// A port to another toolchain would need to re-verify this holds there too.
inline bool RevisionAtLeast(uint32_t a, uint32_t b) {
    return int32_t(a - b) >= 0;
}

// One rule, with its cases derived from it: a status is accepted when it
// describes the present, and dropped only when a newer revision has already
// been answered.
inline StatusVerdict JudgeStatus(const MirrorTracker& tracker, const MirrorStatus& status) {
    // IN_PROGRESS must be checked before the unsolicited branch, not after
    // it -- the previous order had this backwards, on the reasoning that
    // the tablet only ever sent unsolicited with Applied, so the two
    // branches could never actually collide. Task 7 shipped exactly the
    // collision that reasoning assumed away: ReverseCaptureService sends
    // unsolicited IN_PROGRESS for the tablet-initiated "Mirror to PC"
    // toggle. Checking `unsolicited` first meant that pulse returned
    // ApplyTerminal, and the caller installed it as the present -- zeroed
    // width/height/fps/quarterTurns over whatever was actually still
    // running, un-rotating a live camera picture on screen for the length
    // of the consent wait.
    //
    // IN_PROGRESS reports on work, not on the present, whether or not it
    // was solicited: an unsolicited pulse is still not a reply to a
    // specific PC revision, but it is still progress, so it is judged by
    // the same "does this name the revision currently pending" test as a
    // solicited one -- accepted (and resets the timer) only then, dropped
    // otherwise. The unsolicited flag has no bearing on this branch; it
    // only distinguishes the terminal branches below.
    if (status.result == MIRROR_RESULT_IN_PROGRESS) {
        // TCP orders each direction separately, so progress for a request
        // the user has already moved past can still arrive; letting it
        // through would restart the wrong wait and describe the wrong
        // request.
        const bool isPending = tracker.hasPending && status.revision == tracker.pendingRevision;
        return isPending ? StatusVerdict::ResetTimer : StatusVerdict::Drop;
    }
    // A terminal (non-IN_PROGRESS) unsolicited status is always accepted:
    // it is not a reply to anything, so it is never compared against a
    // pending revision.
    if (status.unsolicited) return StatusVerdict::ApplyTerminal;
    if (!RevisionAtLeast(status.revision, tracker.highestTerminalRevision)) {
        return StatusVerdict::Drop;
    }
    return StatusVerdict::ApplyTerminal;
}

} // namespace superclone

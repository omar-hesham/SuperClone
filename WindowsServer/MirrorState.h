#pragma once

#include "Protocol.h"
#include <cstdint>

namespace superclone {

// Which of the PC's revisions have been answered, and which is outstanding.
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
    // Unsolicited must be checked before anything else, including
    // IN_PROGRESS: it is not a reply to anything, so it is never compared
    // against a pending revision. The tablet only ever sends unsolicited
    // with Applied today, so this order is unreachable in practice -- but
    // Task 7 adds tablet-side progress reporting, and an unsolicited
    // IN_PROGRESS checked against pendingRevision below would get dropped
    // for describing the wrong request when it isn't a reply to any
    // request at all. Do not reorder this beneath the IN_PROGRESS branch.
    if (status.unsolicited) return StatusVerdict::ApplyTerminal;
    if (status.result == MIRROR_RESULT_IN_PROGRESS) {
        // Progress reports on work, not on the present. TCP orders each
        // direction separately, so progress for a request the user has already
        // moved past can still arrive; letting it through would restart the
        // wrong wait and describe the wrong request.
        const bool isPending = tracker.hasPending && status.revision == tracker.pendingRevision;
        return isPending ? StatusVerdict::ResetTimer : StatusVerdict::Drop;
    }
    if (!RevisionAtLeast(status.revision, tracker.highestTerminalRevision)) {
        return StatusVerdict::Drop;
    }
    return StatusVerdict::ApplyTerminal;
}

} // namespace superclone

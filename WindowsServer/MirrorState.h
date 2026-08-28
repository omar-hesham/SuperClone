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

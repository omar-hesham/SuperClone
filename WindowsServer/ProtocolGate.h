#pragma once

#include "Protocol.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace superclone {

struct ReverseGateSinkStats {
    uint64_t decoded = 0;
    uint64_t presented = 0;
    uint64_t decoderErrors = 0;
    uint64_t presentationErrors = 0;
};

// End-to-end loopback gate: a synthetic tablet sends 240 pen samples/s on the
// forward session and production-encoded H.264 on the independent reverse
// session. The real receiver/decoder/renderer supplies the final sink stats.
class ProtocolGate {
public:
    using SinkStatsProvider = std::function<ReverseGateSinkStats()>;
    ~ProtocolGate();

    bool Start(uint16_t usbPort, unsigned durationSeconds, SinkStatsProvider sinkStats);
    void Stop();
    void RecordReverseFrame(size_t len);
    void RecordForwardInput();
    void RecordForwardEncodeSample(uint64_t microseconds);

    bool Finished() const { return m_Finished.load(); }
    bool Passed() const { return m_Passed.load(); }

private:
    void Run(uint16_t usbPort, unsigned durationSeconds, SinkStatsProvider sinkStats);

    std::thread m_Thread;
    std::atomic<bool> m_RunWorkers{ false };
    std::atomic<bool> m_Finished{ false };
    std::atomic<bool> m_Passed{ false };
    std::atomic<uint64_t> m_ReverseFrames{ 0 };
    std::atomic<uint64_t> m_ReverseBytes{ 0 };
    std::atomic<uint64_t> m_ForwardInputs{ 0 };
    std::atomic<uint64_t> m_LastInputTick{ 0 };
    std::atomic<uint64_t> m_WorstInputGapMs{ 0 };
    std::mutex m_EncodeMutex;
    std::vector<uint64_t> m_ForwardEncodeSamplesUs;
};

} // namespace superclone

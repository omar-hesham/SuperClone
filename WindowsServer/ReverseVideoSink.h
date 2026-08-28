#pragma once

#include "Protocol.h"
#include "ReverseRenderer.h"
#include "ReverseVideoReceiver.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace superclone {

struct ReverseSinkStats {
    uint64_t enqueued = 0;
    uint64_t dropped = 0;
    uint64_t decoded = 0;
    uint64_t presented = 0;
    uint64_t decoderErrors = 0;
    uint64_t presentationErrors = 0;
    uint64_t receivedBytes = 0;
};

// Socket callbacks only copy complete AUs into this bounded queue. Decoder,
// VideoProcessor, swapchain, and Win32 message pumping all live on m_Worker.
class ReverseVideoSink {
public:
    ReverseVideoSink() = default;
    ~ReverseVideoSink();

    bool Start(const std::wstring& forbiddenMonitor = L"");
    void Stop();
    void Enqueue(uint8_t flags, uint32_t sequence, const uint8_t* data, size_t len);
    void OnControl(uint8_t reason, const std::string& detail);
    void SetSessionConnected(bool connected, const std::string& reason = "Tablet disconnected");
    void SetForbiddenMonitor(const std::wstring& deviceName);
    ReverseSinkStats Stats() const;
    void SetIdrRequester(std::function<void()> fn);

    // Wires the tablet-window mouse as a control pointer source.
    void SetPointerSink(std::function<void(uint8_t type, float nx, float ny,
                                            float pressure, bool stylus)> fn);

    // K2 keyboard: wires the tablet-window key/text capture as control sources.
    // Non-character keys and Ctrl/Alt combos go as keyCodes; printable text
    // goes as TYPE_TEXT.
    void SetKeySink(std::function<void(uint16_t keyCode, uint8_t action, uint8_t meta)> fn);
    void SetTextSink(std::function<void(const std::wstring&)> fn);

    // Offers every presented frame to Windows as a camera device as well as to
    // the window. Null leaves the picture here, which is what happens when
    // softcam is not installed.
    void SetVirtualCamera(VirtualCamera* camera) { m_Renderer.SetVirtualCamera(camera); }

    // Quarter turns the tablet says its picture needs; a camera's sensor angle.
    void SetRotation(unsigned quarterTurns) { m_Renderer.SetRotation(quarterTurns); }

private:
    struct AccessUnit {
        uint8_t flags = 0;
        uint32_t sequence = 0;
        std::vector<uint8_t> data;
    };
    void WorkerLoop();
    void RequestIdr();
    void LogDiagnostics();
    static bool IsResumeBoundary(uint8_t flags) {
        return (flags & (FLAG_VIDEO_CONFIG | FLAG_VIDEO_KEYFRAME)) != 0;
    }

    // Four access units is 133 ms at 30 fps, and adb delivers in bursts rather
    // than a smooth stream - so an ordinary USB hiccup overflowed the queue and
    // cost whole frames. Ten gives a burst somewhere to land. It is a ceiling,
    // not a target: the queue sits near empty whenever the link keeps up, so
    // this buys tolerance rather than latency.
    static constexpr size_t MAX_QUEUED_AUS = 10;
    mutable std::mutex m_Mutex;
    std::condition_variable m_Wake;
    std::deque<AccessUnit> m_Queue;
    std::thread m_Worker;
    bool m_Running = false;
    bool m_InitDone = false;
    bool m_InitOk = false;
    bool m_Connected = false;
    bool m_StateChanged = false;
    bool m_WaitingForIdr = true;
    std::string m_DisconnectReason = "Tablet disconnected";
    std::wstring m_ForbiddenMonitor;
    ReverseRenderer m_Renderer;
    ReverseVideoReceiver m_Receiver;
    std::atomic<uint64_t> m_Enqueued{ 0 };
    std::atomic<uint64_t> m_Dropped{ 0 };
    // Queued frames a fresh keyframe made pointless to send. Routine, and kept
    // apart from m_Dropped so the "link is not keeping up" warning means it.
    std::atomic<uint64_t> m_Superseded{ 0 };
    std::atomic<uint64_t> m_PresentationErrors{ 0 };
    std::atomic<uint64_t> m_ReceivedBytes{ 0 };
    // Deepest the queue got since the last diagnostic line. A burst that filled
    // it and drained before the next sample would otherwise leave no trace.
    size_t m_QueueHighWater = 0;
    uint32_t m_LastFedSequence = 0;
    uint64_t m_LastDecoderErrors = 0;
    std::chrono::steady_clock::time_point m_LastDiagLog{};
    uint64_t m_LastDiagDecoded = 0;
    uint64_t m_LastDiagPresented = 0;
    uint64_t m_LastDiagDropped = 0;
    uint64_t m_LastDiagSuperseded = 0;
    std::function<void()> m_RequestIdr;
    std::chrono::steady_clock::time_point m_LastIdrRequest{};
};

} // namespace superclone

#pragma once

#include "ReverseRenderer.h"
#include "ReverseVideoReceiver.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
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

private:
    struct AccessUnit {
        uint8_t flags = 0;
        uint32_t sequence = 0;
        std::vector<uint8_t> data;
    };
    void WorkerLoop();

    static constexpr size_t MAX_QUEUED_AUS = 4;
    mutable std::mutex m_Mutex;
    std::condition_variable m_Wake;
    std::deque<AccessUnit> m_Queue;
    std::thread m_Worker;
    bool m_Running = false;
    bool m_InitDone = false;
    bool m_InitOk = false;
    bool m_Connected = false;
    bool m_StateChanged = false;
    std::string m_DisconnectReason = "Tablet disconnected";
    std::wstring m_ForbiddenMonitor;
    ReverseRenderer m_Renderer;
    ReverseVideoReceiver m_Receiver;
    std::atomic<uint64_t> m_Enqueued{ 0 };
    std::atomic<uint64_t> m_Dropped{ 0 };
    std::atomic<uint64_t> m_PresentationErrors{ 0 };
};

} // namespace superclone

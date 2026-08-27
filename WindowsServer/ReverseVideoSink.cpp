#include "ReverseVideoSink.h"
#include "Protocol.h"

#include <algorithm>
#include <chrono>
#include <iostream>

namespace superclone {

ReverseVideoSink::~ReverseVideoSink() {
    Stop();
}

bool ReverseVideoSink::Start(const std::wstring& forbiddenMonitor) {
    std::unique_lock<std::mutex> lock(m_Mutex);
    if (m_Running || m_Worker.joinable()) return false;
    m_Running = true;
    m_InitDone = false;
    m_InitOk = false;
    m_ForbiddenMonitor = forbiddenMonitor;
    m_Worker = std::thread(&ReverseVideoSink::WorkerLoop, this);
    if (!m_Wake.wait_for(lock, std::chrono::seconds(10), [this] { return m_InitDone; })) {
        m_Running = false;
        lock.unlock();
        m_Wake.notify_all();
        if (m_Worker.joinable()) m_Worker.join();
        return false;
    }
    return m_InitOk;
}

void ReverseVideoSink::Stop() {
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Running = false;
        m_Queue.clear();
    }
    m_Wake.notify_all();
    if (m_Worker.joinable()) m_Worker.join();
}

void ReverseVideoSink::Enqueue(
        uint8_t flags, uint32_t sequence, const uint8_t* data, size_t len) {
    if (!data || len == 0 || (flags & FLAG_VIDEO_SYNTHETIC) != 0) return;
    AccessUnit unit;
    unit.flags = flags;
    unit.sequence = sequence;
    unit.data.assign(data, data + len);
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (!m_Running) return;
        if ((flags & FLAG_VIDEO_CONFIG) != 0) {
            m_Dropped += m_Queue.size();
            m_Queue.clear();
        } else if (m_Queue.size() >= MAX_QUEUED_AUS) {
            const auto nonIdr = std::find_if(m_Queue.begin(), m_Queue.end(), [](const AccessUnit& queued) {
                return (queued.flags & FLAG_VIDEO_CONFIG) == 0;
            });
            if (nonIdr != m_Queue.end()) m_Queue.erase(nonIdr);
            else m_Queue.pop_front();
            ++m_Dropped;
        }
        m_Queue.push_back(std::move(unit));
        ++m_Enqueued;
    }
    m_Wake.notify_one();
}

void ReverseVideoSink::OnControl(uint8_t reason, const std::string& detail) {
    const std::string message = detail.empty()
        ? "Tablet ended reverse capture (reason " + std::to_string(reason) + ")"
        : detail;
    SetSessionConnected(false, message);
}

void ReverseVideoSink::SetSessionConnected(bool connected, const std::string& reason) {
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Connected == connected && (!m_StateChanged || connected)) return;
        m_Connected = connected;
        if (!connected) {
            m_DisconnectReason = reason.empty() ? "Tablet disconnected" : reason;
            m_Queue.clear();
        }
        m_StateChanged = true;
    }
    m_Wake.notify_one();
}

void ReverseVideoSink::SetForbiddenMonitor(const std::wstring& deviceName) {
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_ForbiddenMonitor = deviceName;
    }
    m_Renderer.SetForbiddenMonitor(deviceName);
}

ReverseSinkStats ReverseVideoSink::Stats() const {
    ReverseSinkStats stats;
    stats.enqueued = m_Enqueued.load();
    stats.dropped = m_Dropped.load();
    stats.decoded = m_Receiver.DecodedFrames();
    stats.presented = m_Renderer.PresentedFrames();
    stats.decoderErrors = m_Receiver.DecoderErrors();
    stats.presentationErrors = m_PresentationErrors.load();
    return stats;
}

void ReverseVideoSink::WorkerLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // Software decode is deliberate on this Gen9 Intel host so it cannot
    // contend with the forward Quick Sync encoder. Keep it below the forward
    // pipeline in the CPU scheduler as well; the queue is explicitly droppable.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::wstring forbidden;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        forbidden = m_ForbiddenMonitor;
    }
    bool initialized = m_Renderer.Initialize(GetModuleHandleW(nullptr), forbidden);
    if (initialized) {
        initialized = m_Receiver.Initialize(
            m_Renderer.Device(),
            m_Renderer.Context(),
            [this](ID3D11Texture2D* texture, UINT subresource, UINT width, UINT height) {
                const bool presented = m_Renderer.PresentNv12(texture, subresource, width, height);
                if (!presented) ++m_PresentationErrors;
                return presented;
            });
    }
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_InitOk = initialized;
        m_InitDone = true;
        if (!initialized) m_Running = false;
    }
    m_Wake.notify_all();
    if (!initialized) {
        m_Receiver.Cleanup();
        m_Renderer.Shutdown();
        CoUninitialize();
        return;
    }

    bool displayedConnected = false;
    while (true) {
        AccessUnit unit;
        bool haveUnit = false;
        bool connected = false;
        bool stateChanged = false;
        std::string disconnectReason;
        {
            std::unique_lock<std::mutex> lock(m_Mutex);
            m_Wake.wait_for(lock, std::chrono::milliseconds(5), [this] {
                return !m_Running || !m_Queue.empty() || m_StateChanged;
            });
            if (!m_Running) break;
            connected = m_Connected;
            stateChanged = m_StateChanged;
            disconnectReason = m_DisconnectReason;
            m_StateChanged = false;
            if (!m_Queue.empty()) {
                // Consume the newest complete AU on backlog. Preserve an older
                // config+IDR only when it is the decoder's required bootstrap.
                if (m_Queue.size() > 1 && (m_Queue.front().flags & FLAG_VIDEO_CONFIG) == 0) {
                    m_Dropped += m_Queue.size() - 1;
                    unit = std::move(m_Queue.back());
                    m_Queue.clear();
                } else {
                    unit = std::move(m_Queue.front());
                    m_Queue.pop_front();
                }
                haveUnit = true;
            }
        }
        if (stateChanged && !connected) {
            m_Renderer.ShowDisconnected(disconnectReason);
            displayedConnected = false;
        }
        if (haveUnit) {
            m_Receiver.FeedAccessUnit(
                unit.data.data(), unit.data.size(),
                (unit.flags & FLAG_VIDEO_CONFIG) != 0,
                unit.sequence);
            displayedConnected = true;
        } else {
            m_Receiver.Pump();
        }
        m_Renderer.PumpMessages();
    }

    m_Receiver.Cleanup();
    m_Renderer.Shutdown();
    CoUninitialize();
}

} // namespace superclone

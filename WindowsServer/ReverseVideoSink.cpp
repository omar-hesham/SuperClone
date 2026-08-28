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
            // A new keyframe supersedes whatever is still queued: it can be
            // decoded on its own, so anything ahead of it is now pointless to
            // send through. Counted apart from overflow because it is routine -
            // it happens once a second at this GOP length, and folding it into
            // the shed counter made the health warning fire constantly on a
            // link that was perfectly fine.
            m_Superseded += m_Queue.size();
            m_Queue.clear();
        } else if (m_Queue.size() >= MAX_QUEUED_AUS) {
            // Shed forward to the next keyframe rather than lifting one access
            // unit out of the middle. Erasing a P-frame leaves the frames that
            // reference it behind, and the decoder cannot make a picture from
            // them - so the drop costs the rest of the group either way, minus
            // the corruption on the way there.
            auto nextIdr = std::find_if(
                m_Queue.begin() + 1, m_Queue.end(), [](const AccessUnit& queued) {
                    return IsResumeBoundary(queued.flags);
                });
            const size_t shed = (nextIdr != m_Queue.end())
                              ? size_t(std::distance(m_Queue.begin(), nextIdr))
                              : m_Queue.size();
            m_Queue.erase(m_Queue.begin(), m_Queue.begin() + shed);
            m_Dropped += shed;
            if (nextIdr == m_Queue.end()) {
                // Nothing decodable was left to fall back on; ask for a fresh
                // start rather than feeding the decoder a headless group.
                m_WaitingForIdr = true;
            }
        }
        m_Queue.push_back(std::move(unit));
        ++m_Enqueued;
        m_ReceivedBytes += len;
        if (m_Queue.size() > m_QueueHighWater) m_QueueHighWater = m_Queue.size();
    }
    m_Wake.notify_one();
}

void ReverseVideoSink::OnControl(uint8_t reason, const std::string& detail) {
    // The tablet names its reason; the window used to show the raw number, so
    // "reason 1" was the whole explanation for a revoked permission. The
    // constants existed for this and nothing was reading them.
    const char* named = nullptr;
    switch (reason) {
    case REV_STOP_PROJECTION_REVOKED: named = "Screen sharing permission was withdrawn"; break;
    case REV_STOP_USER:               named = "Mirror stopped on the tablet"; break;
    case REV_STOP_ACTIVITY:           named = "The tablet app closed"; break;
    case REV_STOP_CAPTURE_ERROR:      named = "The tablet could not keep capturing"; break;
    default: break;
    }
    const std::string message = !detail.empty() ? detail
        : named ? std::string(named)
                : "Tablet ended reverse capture (reason " + std::to_string(reason) + ")";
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

void ReverseVideoSink::SetIdrRequester(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_RequestIdr = std::move(fn);
}

void ReverseVideoSink::SetPointerSink(
        std::function<void(uint8_t type, float nx, float ny, float pressure, bool stylus)> fn) {
    m_Renderer.SetPointerSink(
        [this, fn = std::move(fn)](uint8_t type, float nx, float ny, float pressure, bool stylus) {
            if (fn) fn(type, nx, ny, pressure, stylus);
        });
}

void ReverseVideoSink::SetKeySink(
        std::function<void(uint16_t keyCode, uint8_t action, uint8_t meta)> fn) {
    m_Renderer.SetKeySink(
        [this, fn = std::move(fn)](uint16_t keyCode, uint8_t action, uint8_t meta) {
            if (fn) fn(keyCode, action, meta);
        });
}

void ReverseVideoSink::SetTextSink(std::function<void(const std::wstring&)> fn) {
    m_Renderer.SetTextSink(
        [this, fn = std::move(fn)](const std::wstring& text) {
            if (fn) fn(text);
        });
}

void ReverseVideoSink::RequestIdr() {
    const auto now = std::chrono::steady_clock::now();
    if (now - m_LastIdrRequest < std::chrono::milliseconds(300)) return;
    std::function<void()> requester;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        requester = m_RequestIdr;
        m_LastIdrRequest = now;
    }
    if (requester) requester();
}

ReverseSinkStats ReverseVideoSink::Stats() const {
    ReverseSinkStats stats;
    stats.enqueued = m_Enqueued.load();
    stats.dropped = m_Dropped.load();
    stats.decoded = m_Receiver.DecodedFrames();
    stats.presented = m_Renderer.PresentedFrames();
    stats.decoderErrors = m_Receiver.DecoderErrors();
    stats.presentationErrors = m_PresentationErrors.load();
    stats.receivedBytes = m_ReceivedBytes.load();
    return stats;
}

void ReverseVideoSink::LogDiagnostics() {
    const auto now = std::chrono::steady_clock::now();
    const double elapsed =
        std::chrono::duration<double>(now - m_LastDiagLog).count();
    if (elapsed < 1.0) return;
    const uint64_t decoded = m_Receiver.DecodedFrames();
    const uint64_t presented = m_Renderer.PresentedFrames();
    const uint64_t dropped = m_Dropped.load();
    const uint64_t superseded = m_Superseded.load();
    size_t queued = 0;
    size_t highWater = 0;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        queued = m_Queue.size();
        highWater = m_QueueHighWater;
        m_QueueHighWater = m_Queue.size();
    }
    const uint64_t decoderErrors = m_Receiver.DecoderErrors();
    const int decodedRate = int((decoded - m_LastDiagDecoded) / elapsed + 0.5);
    const int presentedRate = int((presented - m_LastDiagPresented) / elapsed + 0.5);
    const int droppedRate = int((dropped - m_LastDiagDropped) / elapsed + 0.5);
    const int supersededRate = int((superseded - m_LastDiagSuperseded) / elapsed + 0.5);
    std::cout << "[reverse] decoded=" << decodedRate
              << " presented=" << presentedRate
              << " dropped=" << droppedRate
              << " superseded=" << supersededRate
              << " queue=" << queued
              << " peak=" << highWater << "/" << MAX_QUEUED_AUS
              << " decoderErrors=" << decoderErrors << std::endl;
    // Say it out loud when the link is shedding, so a burst is a reported fact
    // rather than something to be inferred from a number that looks low.
    if (droppedRate > 0 && decodedRate > 0 && droppedRate * 20 > decodedRate) {
        std::cerr << "[reverse] shedding " << droppedRate << " AU/s against "
                  << decodedRate << " decoded - the link is not keeping up"
                  << std::endl;
    }
    m_LastDiagLog = now;
    m_LastDiagDecoded = decoded;
    m_LastDiagPresented = presented;
    m_LastDiagDropped = dropped;
    m_LastDiagSuperseded = superseded;
}

void ReverseVideoSink::WorkerLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // The reverse receiver now prefers the hardware H.264 decoder (bound to the
    // renderer's shared D3D11 device). That is safe here because the Tablet->PC
    // mirror pauses the forward Quick Sync encoder, so there is no device
    // contention. The software MFT remains an explicit fallback. Keep this worker
    // below the forward pipeline in the CPU scheduler; the queue is droppable.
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

    m_LastDiagLog = std::chrono::steady_clock::now();
    m_LastDiagDecoded = m_Receiver.DecodedFrames();
    m_LastDiagPresented = m_Renderer.PresentedFrames();
    m_LastDiagDropped = m_Dropped.load();

        bool displayedConnected = false;
    while (true) {
        AccessUnit unit;
        bool haveUnit = false;
        bool needFlush = false;
        bool needRequestIdr = false;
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

            // A decoder error means the current reference chain is broken: stop
            // feeding, flush, and ask the tablet for a fresh IDR.
            const uint64_t decErr = m_Receiver.DecoderErrors();
            if (decErr > m_LastDecoderErrors) {
                m_LastDecoderErrors = decErr;
                m_WaitingForIdr = true;
                needFlush = true;
                needRequestIdr = true;
            }

            if (!m_Queue.empty()) {
                // When we're waiting for a resume boundary (the decoder has no
                // decodable state), never forward a frame that skipped over
                // dropped dependencies - find the NEWEST boundary and feed only
                // that, discarding everything older.
                if (m_WaitingForIdr) {
                    size_t newestBoundary = ~size_t(0);
                    for (size_t i = 0; i < m_Queue.size(); ++i) {
                        if (IsResumeBoundary(m_Queue[i].flags)) newestBoundary = i;
                    }
                    if (newestBoundary != ~size_t(0)) {
                        m_Dropped += newestBoundary;
                        for (size_t i = 0; i < newestBoundary; ++i) m_Queue.pop_front();
                        unit = std::move(m_Queue.front());
                        m_Queue.pop_front();
                        haveUnit = true;
                        m_WaitingForIdr = false;
                    } else {
                        // Nothing decodable in the queue - drop it all and ask
                        // for an IDR. The waiting flag stays set.
                        m_Dropped += m_Queue.size();
                        m_Queue.clear();
                        needFlush = true;
                        needRequestIdr = true;
                    }
                } else if (m_Queue.size() == MAX_QUEUED_AUS) {
                    // Genuinely backlogged. We may only skip forward to a resume
                    // boundary if one exists; otherwise the whole backlog is
                    // undecodable, so drop it, wait, and request an IDR.
                    size_t newestBoundary = ~size_t(0);
                    for (size_t i = 0; i < m_Queue.size(); ++i) {
                        if (IsResumeBoundary(m_Queue[i].flags)) newestBoundary = i;
                    }
                    if (newestBoundary != ~size_t(0)) {
                        m_Dropped += newestBoundary;
                        for (size_t i = 0; i < newestBoundary; ++i) m_Queue.pop_front();
                        unit = std::move(m_Queue.front());
                        m_Queue.pop_front();
                        haveUnit = true;
                    } else {
                        m_Dropped += m_Queue.size();
                        m_Queue.clear();
                        m_WaitingForIdr = true;
                        needFlush = true;
                        needRequestIdr = true;
                    }
                } else {
                    // Normal ordered feed while the chain is intact.
                    unit = std::move(m_Queue.front());
                    m_Queue.pop_front();
                    haveUnit = true;
                    // A sequence jump means packets were lost and this frame's
                    // references are gone - do not forward it; wait for an IDR.
                    if (!IsResumeBoundary(unit.flags) && m_LastFedSequence != 0 &&
                            unit.sequence != m_LastFedSequence + 1) {
                        haveUnit = false;
                        m_WaitingForIdr = true;
                        needFlush = true;
                        needRequestIdr = true;
                    }
                }
            }
        }
        if (needFlush) m_Receiver.Flush();
        if (needRequestIdr) RequestIdr();
        if (stateChanged && !connected) {
            m_Renderer.ShowDisconnected(disconnectReason);
            displayedConnected = false;
        }
        if (haveUnit) {
            m_Receiver.FeedAccessUnit(
                unit.data.data(), unit.data.size(),
                (unit.flags & FLAG_VIDEO_CONFIG) != 0,
                unit.sequence);
            m_LastFedSequence = unit.sequence;
            displayedConnected = true;
        } else {
            m_Receiver.Pump();
        }
        m_Renderer.PumpMessages();
        LogDiagnostics();
    }

    m_Receiver.Cleanup();
    m_Renderer.Shutdown();
    CoUninitialize();
}

} // namespace superclone

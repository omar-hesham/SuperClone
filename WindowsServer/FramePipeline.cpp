#include "FramePipeline.h"
#include "CaptureManager.h"
#include "Encoder.h"
#include "Connection/ConnectionManager.h"
#include "Protocol.h"
#include <chrono>
#include <iostream>

FramePipeline::FramePipeline() = default;

FramePipeline::~FramePipeline() {
    // The join stays: destroying a joinable std::thread calls std::terminate,
    // so detaching or skipping it would be worse than a wait. Callers must
    // stop the connection first (Main.cpp does) so a parked send() unblocks.
    RequestStop();
    JoinSender();
    ReleaseResources();
}

void FramePipeline::ReleaseResources() {
    for (int i = 0; i < POOL_SIZE; ++i) {
        if (m_Pool[i].fence) { m_Pool[i].fence->Release(); m_Pool[i].fence = nullptr; }
        if (m_Pool[i].tex) { m_Pool[i].tex->Release(); m_Pool[i].tex = nullptr; }
    }
    if (m_Context) { m_Context->Release(); m_Context = nullptr; }
}

bool FramePipeline::Start(CaptureManager& capture, Encoder& encoder,
                          superclone::ConnectionManager& conn, UINT fps) {
    m_Capture = &capture;
    m_Encoder = &encoder;
    m_Conn = &conn;
    m_Fps = fps ? fps : 60;

    ID3D11Device* device = capture.GetDevice();
    if (!device) return false;
    device->GetImmediateContext(&m_Context);

    // Pool of BGRA copy textures matching the composed capture format. Each
    // carries an EVENT query used as a fence so a texture is only reused once
    // the GPU work that reads it has actually completed.
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = capture.Width();
    desc.Height = capture.Height();
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    D3D11_QUERY_DESC qDesc{};
    qDesc.Query = D3D11_QUERY_EVENT;
    for (int i = 0; i < POOL_SIZE; ++i) {
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &m_Pool[i].tex))) {
            std::cerr << "[pipeline] pool texture creation failed" << std::endl;
            return false;
        }
        if (FAILED(device->CreateQuery(&qDesc, &m_Pool[i].fence))) {
            std::cerr << "[pipeline] fence query creation failed" << std::endl;
            return false;
        }
        m_Pool[i].state = PoolEntry::State::Free;
    }

    m_Running = true;
    m_CaptureThread = std::thread(&FramePipeline::CaptureLoop, this);
    m_EncodeThread = std::thread(&FramePipeline::EncodeLoop, this);
    m_SendThread = std::thread(&FramePipeline::SendLoop, this);
    return true;
}

void FramePipeline::RequestStop() {
    if (!m_Running.exchange(false)) {
        // Still make sure the capture/encode threads from a previous partial
        // stop are joined.
        if (m_CaptureThread.joinable()) m_CaptureThread.join();
        if (m_EncodeThread.joinable()) m_EncodeThread.join();
        return;
    }
    m_RawCv.notify_all();
    m_EncCv.notify_all();
    if (m_CaptureThread.joinable()) m_CaptureThread.join();
    if (m_EncodeThread.joinable()) m_EncodeThread.join();
}

void FramePipeline::JoinSender() {
    if (m_SendThread.joinable()) m_SendThread.join();
}

// ---------------------------------------------------------------------------
// RAW pool
// ---------------------------------------------------------------------------

void FramePipeline::ReapPool() {
    // Cooling -> Free once the fence query reports the GPU finished reading.
    // If every slot is busy the queue may need a nudge to make progress.
    bool anyFree = false;
    for (int i = 0; i < POOL_SIZE; ++i) {
        if (m_Pool[i].state == PoolEntry::State::Free) { anyFree = true; break; }
    }
    if (!anyFree) m_Context->Flush();

    for (int i = 0; i < POOL_SIZE; ++i) {
        if (m_Pool[i].state != PoolEntry::State::Cooling) continue;
        BOOL done = FALSE;
        // 0x1 == D3D11_ASYNC_GETDATA_DONOTWAIT: poll without stalling.
        if (m_Context->GetData(m_Pool[i].fence, &done, sizeof(done), 0x1) == S_OK && done) {
            m_Pool[i].state = PoolEntry::State::Free;
        }
    }
}

ID3D11Texture2D* FramePipeline::AcquirePoolTexture() {
    std::lock_guard<std::mutex> lock(m_PoolMutex);
    ReapPool();
    for (int i = 0; i < POOL_SIZE; ++i) {
        if (m_Pool[i].state == PoolEntry::State::Free) {
            m_Pool[i].state = PoolEntry::State::InFlight;
            return m_Pool[i].tex;
        }
    }
    return nullptr; // all slots pending encode/GPU: drop this RAW frame instead
}

void FramePipeline::ReturnFenced(ID3D11Texture2D* tex) {
    std::lock_guard<std::mutex> lock(m_PoolMutex);
    for (int i = 0; i < POOL_SIZE; ++i) {
        if (m_Pool[i].tex != tex) continue;
        // The BGRA->NV12 conversion reading this texture was enqueued on the
        // shared immediate context. Fence it: the slot only returns to Free
        // after the GPU signals completion, so AcquirePoolTexture can never
        // hand out a texture whose read is still in flight.
        m_Context->End(m_Pool[i].fence);
        // No Flush here: an unconditional flush per frame defeats driver
        // command batching on the shared immediate context and measured ~38%
        // of throughput on this Skylake iGPU (43fps -> 27fps). The encoder's
        // own submissions push the queue along; ReapPool flushes only when the
        // pool is actually starved.
        m_Pool[i].state = PoolEntry::State::Cooling;
        return;
    }
}

void FramePipeline::PublishRaw(ID3D11Texture2D* tex, bool forceIdr) {
    // The mailbox is guarded by m_RawMutex ALONE - it is the mutex TakeRaw
    // waits on. Touching mailbox state under m_PoolMutex instead was a data
    // race that could wipe a freshly published frame and recycle a texture
    // the encoder was still reading.
    ID3D11Texture2D* displaced = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_RawMutex);
        if (m_RawOccupied && m_RawTex) displaced = m_RawTex;
        m_RawTex = tex;
        // OR the flag in: an overwritten frame's keyframe request must not be
        // lost just because a newer frame arrived first.
        m_RawForceIdr = forceIdr || (m_RawOccupied && m_RawForceIdr);
        m_RawOccupied = true;
    }
    if (displaced) {
        // Nobody ever took it through the mailbox, so no GPU read of it was
        // enqueued by the encoder - it can go straight back to Free.
        std::lock_guard<std::mutex> lock(m_PoolMutex);
        for (int i = 0; i < POOL_SIZE; ++i) {
            if (m_Pool[i].tex == displaced) { m_Pool[i].state = PoolEntry::State::Free; break; }
        }
    }
    m_RawCv.notify_one();
}

bool FramePipeline::TakeRaw(ID3D11Texture2D** outTex, bool* outForceIdr, unsigned timeoutMs) {
    std::unique_lock<std::mutex> lock(m_RawMutex);
    if (!m_RawCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                          [&] { return m_RawOccupied || !m_Running.load(); })) {
        return false;
    }
    if (!m_RawOccupied) return false;
    *outTex = m_RawTex;
    *outForceIdr = m_RawForceIdr;
    m_RawTex = nullptr;
    m_RawOccupied = false;
    return true;
}

// ---------------------------------------------------------------------------
// Stage 1: capture (owns CaptureManager)
// ---------------------------------------------------------------------------

void FramePipeline::CaptureLoop() {
    const auto frameInterval = std::chrono::microseconds(1000000 / m_Fps);
    auto lastEncode = std::chrono::steady_clock::now() - frameInterval;
    bool pendingDirty = false;  // a captured change still waiting for the fps gate

    bool hadSession = false;
    while (m_Running) {
        if (!m_Conn->HasActiveSession()) {
            // No client: do not burn CPU capturing or encoding.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            lastEncode = std::chrono::steady_clock::now();
            hadSession = false;
            continue;
        }
        if (!hadSession) {
            // A client just arrived. Without this a static desktop stays black
            // until the 500ms keepalive, because nothing is "dirty" yet.
            hadSession = true;
            pendingDirty = true;
        }

        ID3D11Texture2D* frame = m_Capture->AcquireLatestFrame(8);
        if (frame) {
            // A change arrived. If the fps gate suppresses it we must NOT
            // forget it: duplication is change-driven, so the suppressed
            // frame would otherwise wait for the 500ms keepalive - the
            // single worst source of perceived lag.
            pendingDirty = true;
        } else {
            // A cursor moving over an otherwise static desktop produces no
            // duplication frame at all - repaint it ourselves so the mirror
            // does not look frozen.
            if (m_Capture->RefreshCursorOnly()) pendingDirty = true;
            frame = m_Capture->LatestFrame();
        }

        // An encode-stage failure means the last published change was never
        // encoded - re-arm dirty so the next gated slot retries it.
        if (m_LastEncodeFailed.exchange(false)) pendingDirty = true;

        if (frame) {
            auto now = std::chrono::steady_clock::now();
            const bool due = now - lastEncode >= frameInterval - std::chrono::milliseconds(2);
            const bool keepalive = !pendingDirty &&
                now - lastEncode >= std::chrono::milliseconds(500);
            if ((pendingDirty && due) || keepalive) {
                ID3D11Texture2D* pub = AcquirePoolTexture();
                if (pub) {
                    // Consumed only once the frame is really entering the
                    // pipeline - a pool-exhausted drop used to swallow a new
                    // session's IDR request and leave the tablet black.
                    const bool force = m_Conn->ConsumeKeyframeRequest();
                    // Hand ownership of a private copy to the encoder stage:
                    // m_ComposedTex stays free for the next capture/cursor
                    // update while the encoder reads the pooled copy.
                    m_Context->CopyResource(pub, frame);
                    PublishRaw(pub, force);
                    pendingDirty = false;
                    lastEncode = now; // once the frame is queued for the encoder
                }
                // Pool exhausted = encoder behind: drop the RAW frame here,
                // keep dirty so the next gate slot retries (the only place a
                // frame may be dropped).
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Stage 2: encode (owns Encoder)
// ---------------------------------------------------------------------------

void FramePipeline::EncodeLoop() {
    while (m_Running) {
        ID3D11Texture2D* tex = nullptr;
        bool forceIdr = false;
        if (!TakeRaw(&tex, &forceIdr, 100)) continue;

        bool force = forceIdr || m_ForceIdrSend.exchange(false);
        std::vector<uint8_t> accessUnit;
        bool isKeyframe = false;
        const bool ok = m_Encoder->EncodeFrame(tex, force, accessUnit, isKeyframe);
        ReturnFenced(tex); // encode's GPU read is enqueued; fence before reuse

        if (!ok) {
            m_LastEncodeFailed = true; // capture will retry the same content
            continue;
        }
        if (accessUnit.empty()) continue; // still pipelining inside the MFT

        // NEVER drop an individual AU here: H.264 P-frames are reference
        // frames. The backlog bound lives in the send stage, which discards
        // the whole chain and forces an IDR instead.
        {
            std::lock_guard<std::mutex> lock(m_EncMutex);
            EncodedAu au;
            au.data = std::move(accessUnit);
            au.isKeyframe = isKeyframe;
            m_Encoded.push_back(std::move(au));
        }
        m_EncCv.notify_one();
    }
}

// ---------------------------------------------------------------------------
// Stage 3: send (owns the blocking socket writes)
// ---------------------------------------------------------------------------

void FramePipeline::SendLoop() {
    while (true) {
        EncodedAu au;
        {
            std::unique_lock<std::mutex> lock(m_EncMutex);
            m_EncCv.wait_for(lock, std::chrono::milliseconds(100), [&] {
                return !m_Encoded.empty() || !m_Running.load();
            });
            if (m_Encoded.empty()) {
                if (!m_Running.load()) return;
                continue;
            }
            if (m_Encoded.size() > MAX_SEND_BACKLOG) {
                // Sender stalled (network hiccup). Dropping a single P-frame
                // would corrupt everything until the next IDR, so discard the
                // WHOLE pending chain and recover with a forced keyframe -
                // same principle as Encoder's internal m_ForceIdrNext.
                m_Encoded.clear();
                m_ForceIdrSend = true;
                // The MFT is pipelined: the next AUs still reference frames we
                // just discarded. Swallow them until a real IDR arrives.
                m_WaitingForIdr = true;
                continue;
            }
            au = std::move(m_Encoded.front());
            m_Encoded.pop_front();
            if (m_WaitingForIdr) {
                if (!au.isKeyframe) continue;   // orphaned P-frame, drop it
                m_WaitingForIdr = false;
            }
        }

        const uint8_t flags = au.isKeyframe ? superclone::FLAG_VIDEO_CONFIG : 0;
        if (m_Conn->SendVideoFrame(au.data.data(), au.data.size(), flags)) {
            m_StatFrames.fetch_add(1, std::memory_order_relaxed);
            m_StatBytes.fetch_add(uint64_t(au.data.size()), std::memory_order_relaxed);
        }
    }
}

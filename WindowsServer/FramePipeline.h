#pragma once
#include <windows.h>
#include <d3d11.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

class CaptureManager;
class Encoder;
namespace superclone { class ConnectionManager; }

// Three-stage video pipeline replacing the old single serial loop:
//
//   capture thread -> single-slot RAW mailbox -> encode thread -> bounded AU
//   chain -> sender thread
//
// - RAW frames live in a small pool of BGRA copy textures with explicit
//   ownership handoff: the capture stage copies the composed desktop into a
//   pooled texture and gives up ownership; the encode stage returns it only
//   after the GPU read has been enqueued AND fenced, so the capture stage can
//   never overwrite a texture the encoder is still reading.
// - Encoded access units are NEVER dropped individually (P-frames are H.264
//   reference frames). If the sender backlog exceeds a small bound the whole
//   pending chain is discarded and an IDR is forced instead - mirroring how
//   Encoder recovers from its own internal backlog.
class FramePipeline {
public:
    FramePipeline();
    ~FramePipeline();

    // Creates the copy-texture pool and spawns the three stages. The caller
    // must have initialized capture + encoder; neither is touched afterwards
    // by any thread other than its owning stage.
    bool Start(CaptureManager& capture, Encoder& encoder,
               superclone::ConnectionManager& conn, UINT fps);

    // Signals all stages to exit and joins the capture + encoder threads.
    // The sender thread may still be parked inside a blocking send(); join it
    // with JoinSender() AFTER tearing down the connection (closing the session
    // socket unblocks send()). Safe to call once.
    void RequestStop();
    void JoinSender();

    // Bytes/AUs actually handed to the network (for the [video] stats line).
    // Read-and-zero in one step: a plain load-then-store loses every send
    // that lands in between.
    void SnapshotAndResetStats(uint64_t& frames, uint64_t& bytes) {
        frames = m_StatFrames.exchange(0, std::memory_order_relaxed);
        bytes = m_StatBytes.exchange(0, std::memory_order_relaxed);
    }

private:
    void CaptureLoop();
    void EncodeLoop();
    void SendLoop();

    // --- RAW frame pool + single-slot mailbox -----------------------------
    ID3D11Texture2D* AcquirePoolTexture();     // claim a writable texture (or null)
    void ReturnFenced(ID3D11Texture2D* tex);   // encode done: fence the GPU read, park slot
    void ReapPool();                           // promote fence-signaled slots back to Free
    void ReleaseResources();                   // free pool textures/queries/context
    void PublishRaw(ID3D11Texture2D* tex, bool forceIdr); // overwrite mailbox slot
    bool TakeRaw(ID3D11Texture2D** outTex, bool* outForceIdr, unsigned timeoutMs);

    CaptureManager* m_Capture = nullptr;   // owned by the capture thread
    Encoder* m_Encoder = nullptr;          // owned by the encode thread
    superclone::ConnectionManager* m_Conn = nullptr;
    UINT m_Fps = 60;
    ID3D11DeviceContext* m_Context = nullptr;  // shared immediate context (multithread-protected)

    // Copy-texture pool with ownership handoff.
    static constexpr int POOL_SIZE = 4;
    struct PoolEntry {
        ID3D11Texture2D* tex = nullptr;
        ID3D11Query* fence = nullptr;      // D3D11_QUERY_EVENT
        enum class State { Free, InFlight, Cooling } state = State::Free;
    };
    PoolEntry m_Pool[POOL_SIZE];
    std::mutex m_PoolMutex;

    // Single-slot latest-frame mailbox (overwrite, never queue).
    std::mutex m_RawMutex;
    std::condition_variable m_RawCv;
    ID3D11Texture2D* m_RawTex = nullptr;
    bool m_RawForceIdr = false;
    bool m_RawOccupied = false;

    // Bounded chain of encoded access units.
    static constexpr size_t MAX_SEND_BACKLOG = 6;  // ~100ms at 60fps
    struct EncodedAu { std::vector<uint8_t> data; bool isKeyframe; };
    std::mutex m_EncMutex;
    std::condition_variable m_EncCv;
    std::deque<EncodedAu> m_Encoded;

    std::thread m_CaptureThread;
    std::thread m_EncodeThread;
    std::thread m_SendThread;
    std::atomic<bool> m_Running{ false };

    std::atomic<bool> m_ForceIdrSend{ false };  // set on backlog overflow, consumed by encode stage
    // After a backlog drop the MFT is still pipelining P-frames that reference
    // discarded frames; they must be swallowed until a real IDR emerges.
    bool m_WaitingForIdr = false;               // guarded by m_EncMutex
    std::atomic<bool> m_LastEncodeFailed{ false }; // tell capture to re-mark dirty

    std::atomic<uint64_t> m_StatFrames{ 0 };
    std::atomic<uint64_t> m_StatBytes{ 0 };
};

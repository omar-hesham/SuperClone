#pragma once
#include <atomic>
#include <mutex>
#include <string>

// What the pipeline knows and the window shows.
//
// Deliberately a dumb shared struct rather than a callback: the capture loop
// must never block on the UI, and the UI must never reach into the pipeline.
// The loop writes whenever it already has the numbers; the window reads on its
// own timer and is free to miss an update.
struct StatusBoard {
    // --- pipeline -> UI ---
    std::atomic<bool>  clientConnected{ false };
    std::atomic<double> fps{ 0.0 };
    std::atomic<double> encodeMs{ 0.0 };
    std::atomic<double> mbits{ 0.0 };
    // Reverse-mirror (tablet -> PC) live stats, populated from reverseSink.
    std::atomic<double> revFps{ 0.0 };
    std::atomic<double> revMbits{ 0.0 };
    std::atomic<unsigned> width{ 0 };
    std::atomic<unsigned> height{ 0 };

    // --- UI -> pipeline ---
    // Paused means "keep the session alive but stop sending frames", which is
    // what someone actually wants when they step away - not a teardown.
    std::atomic<bool> pauseRequested{ false };
    std::atomic<bool> quitRequested{ false };

    // Reverse-mirror (tablet screen -> PC window) direction control.
    //
    // Three values, because conflating them is what let the window claim a
    // mirror that was not running. A click is a *request*; the tablet deciding
    // it is capturing is the *applied* state; and only the applied state may
    // pause forward encoding.
    //
    //   directionRequest : -1 none, 0 request stop, 1 request start. The UI
    //                      thread stores a request here; Main's loop sends it
    //                      (no networking from the UI thread) and resets it.
    //   mirrorDesired    : the last request we actually got onto the wire.
    //   mirrorState      : 0 stopped, 1 capturing - confirmed by the tablet.
    //   mirrorPending    : a request is in flight and unconfirmed. The window
    //                      shows this rather than pretending the click landed.
    //   mirrorRequestId  : increments per request, so the log can tell two
    //                      requests apart. It is NOT echoed by the tablet -
    //                      staleness is handled by mirrorPending and its
    //                      timeout, which close over one request at a time.
    std::atomic<int>  mirrorState{ 0 };
    std::atomic<int>  mirrorDesired{ 0 };
    std::atomic<bool> mirrorPending{ false };
    std::atomic<unsigned> mirrorRequestId{ 0 };
    std::atomic<int>  directionRequest{ -1 };

    // What the tablet should capture and how. mirrorSource picks the screen or
    // one of the cameras - the tablet as a webcam is the same pipeline with a
    // different source. mirrorProfile is the quality; see MIRROR_PROFILE_*.
    //
    // The applied* values are what the tablet reported back, which is not
    // always what was asked: the encoder falls back when a profile does not
    // fit, and showing the request instead of the result is how the dashboard
    // came to display a resolution that was never encoded.
    std::atomic<int>  mirrorSource{ 0 };
    std::atomic<int>  mirrorProfile{ 0 };
    std::atomic<int>  appliedSource{ 0 };
    std::atomic<int>  appliedProfile{ 0 };
    std::atomic<unsigned> appliedWidth{ 0 };
    std::atomic<unsigned> appliedHeight{ 0 };
    std::atomic<unsigned> appliedFps{ 0 };
    // Quarter turns the reverse picture needs; non-zero only for a camera.
    std::atomic<unsigned> appliedRotation{ 0 };
    // Set when a click changed source/profile on a running mirror, so the loop
    // sends a reconfigure rather than a start.
    std::atomic<bool> mirrorConfigRequest{ false };

    // Settings the user can change while it runs. Applying them means rebuilding
    // the encoder, so the pipeline waits for applyRequested rather than reacting
    // to every click, and reuses the same teardown path the hot-plug watchdog
    // already uses instead of inventing a second one.
    std::atomic<int>  quality{ 0 };        // 0 sharp, 1 balanced, 2 smooth
    std::atomic<int>  mode{ 0 };           // 0 drawing (bits to spare), 1 viewing
    // Logical target shared by the Windows UI and tablet protocol:
    // 0 drawing/auto-virtual, 1 first physical output, 2 second physical output.
    std::atomic<int>  displayTarget{ 0 };
    // Which transport may serve sessions: 0 Auto (USB outranks Wi-Fi, the
    // historical rule), 1 USB only, 2 Wi-Fi only. Applied live by
    // ConnectionManager::SetTransportPolicy - no encoder rebuild involved -
    // and persisted by Settings as "transport".
    std::atomic<int>  transportPolicy{ 0 };
    std::atomic<bool> applyRequested{ false };

    void SetText(std::string* slot, const std::string& v) {
        std::lock_guard<std::mutex> lock(m_Mutex);
        *slot = v;
    }
    std::string GetText(const std::string* slot) const {
        std::lock_guard<std::mutex> lock(m_Mutex);
        return *slot;
    }

    std::string transport;      // "USB" / "Wi-Fi" / ""
    std::string displayName;    // "\\.\DISPLAY24"
    std::string showingTarget;  // "Drawing display" / "Screen 1" / "Screen 2"
    std::string encoderName;    // "Intel Quick Sync"
    std::string note;           // whatever the user most needs to read right now

private:
    mutable std::mutex m_Mutex;
};

StatusBoard& Status();

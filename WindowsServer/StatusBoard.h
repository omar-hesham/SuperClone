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
    // What the forward encoder was actually built at, which is not the display
    // size whenever Balanced or Smooth is chosen. Without this the window can
    // report a quality change only as a bitrate that drifted, and a bitrate
    // that drifted is indistinguishable from a scene that got simpler - the
    // reason three visibly different profiles read as "no difference".
    std::atomic<unsigned> encodeWidth{ 0 };
    std::atomic<unsigned> encodeHeight{ 0 };

    // Set when a window appears that would cover the dashboard, and consumed
    // once by the UI thread. Only the owning process can raise its own window
    // past the foreground lock, so the request has to travel inward like this.
    std::atomic<bool> raiseDashboardOnce{ false };

    // Whether the tablet-mirror preview window should exist on screen. Off
    // means the reverse frames go only to the virtual camera: the preview's
    // whole render path (two video-processor blits, a present, the DRM scan)
    // is skipped per frame, which is the difference between Zoom getting
    // every frame and Zoom splitting them with a window nobody is watching.
    std::atomic<bool> mirrorPreviewVisible{ true };

    // --- UI -> pipeline ---
    // Paused means "keep the session alive but stop sending frames", which is
    // what someone actually wants when they step away - not a teardown.
    std::atomic<bool> pauseRequested{ false };
    std::atomic<bool> quitRequested{ false };

    // The reverse pipeline, as one state.
    //
    // Direction and source used to be separate fields with separate messages
    // and separate apply paths, and nothing owned the combination - which is
    // where every defect came from. A single mode cannot hold a contradiction.
    //
    //   modeRequest    : -1 none, else the mode the UI thread wants. The UI
    //                    never touches the network; Main's loop picks this up.
    //   desired*       : what we asked for, and the revision we asked it under.
    //   applied*       : what the tablet says is running. The window renders
    //                    this and nothing else.
    //   mirrorPending  : a request the tablet has not answered. Shown as
    //                    pending rather than as fact.
    std::atomic<int>      modeRequest{ -1 };
    std::atomic<int>      desiredMode{ 0 };
    std::atomic<int>      desiredProfile{ 0 };
    std::atomic<unsigned> desiredRevision{ 0 };
    std::atomic<int>      appliedMode{ 0 };
    std::atomic<int>      appliedProfile{ 0 };
    std::atomic<unsigned> appliedWidth{ 0 };
    std::atomic<unsigned> appliedHeight{ 0 };
    std::atomic<unsigned> appliedFps{ 0 };
    std::atomic<unsigned> appliedRotation{ 0 };
    std::atomic<int>      appliedResult{ 0 };
    std::atomic<int>      appliedReason{ 0 };
    std::atomic<bool>     mirrorPending{ false };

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

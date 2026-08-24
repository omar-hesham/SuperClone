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
    std::atomic<bool>  streaming{ false };      // false while paused by the user
    std::atomic<double> fps{ 0.0 };
    std::atomic<double> encodeMs{ 0.0 };
    std::atomic<double> mbits{ 0.0 };
    std::atomic<unsigned> width{ 0 };
    std::atomic<unsigned> height{ 0 };

    // --- UI -> pipeline ---
    // Paused means "keep the session alive but stop sending frames", which is
    // what someone actually wants when they step away - not a teardown.
    std::atomic<bool> pauseRequested{ false };
    std::atomic<bool> quitRequested{ false };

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
    std::string encoderName;    // "Intel Quick Sync"
    std::string note;           // whatever the user most needs to read right now

private:
    mutable std::mutex m_Mutex;
};

StatusBoard& Status();

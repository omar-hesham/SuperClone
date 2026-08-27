#pragma once

#include "Protocol.h"
#include <atomic>
#include <cstdint>
#include <thread>

namespace superclone {

// Hidden loopback load gate for the protocol foundation. It behaves like one
// tablet with independent forward and reverse sockets, drives pen-rate hooks,
// and sends reverse payload at 8 Mbit/s without involving ADB or an APK.
class ProtocolGate {
public:
    ~ProtocolGate();

    bool Start(uint16_t usbPort, unsigned durationSeconds);
    void Stop();
    void RecordReverseFrame(size_t len);
    void RecordForwardInput();

    bool Finished() const { return m_Finished.load(); }
    bool Passed() const { return m_Passed.load(); }

private:
    void Run(uint16_t usbPort, unsigned durationSeconds);

    std::thread m_Thread;
    std::atomic<bool> m_RunWorkers{ false };
    std::atomic<bool> m_Finished{ false };
    std::atomic<bool> m_Passed{ false };
    std::atomic<uint64_t> m_ReverseFrames{ 0 };
    std::atomic<uint64_t> m_ReverseBytes{ 0 };
    std::atomic<uint64_t> m_ForwardInputs{ 0 };
};

} // namespace superclone

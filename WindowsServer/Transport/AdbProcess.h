#pragma once
#include <string>
#include <cstdint>

namespace superclone {

struct AdbResult {
    bool launched = false;   // process was created at all
    bool timedOut = false;
    int  exitCode = -1;
    std::string output;      // merged stdout+stderr (empty when captureOutput=false)
};

// Runs "<adbPath> <args>" hidden, with a hard timeout (the process is
// terminated on expiry). Never blocks forever.
//
// captureOutput=false routes the child's stdio to NUL. Use it for commands
// that may spawn the persistent adb server daemon (start-server): the daemon
// inherits the pipe write handle and would otherwise keep our ReadFile from
// ever seeing EOF (the classic adb-CI hang). For capture=true runs the same
// daemon-inheritance case is defused by CancelSynchronousIo on the reader.
AdbResult RunAdbCommand(const std::wstring& adbPath, const std::wstring& args,
                        uint32_t timeoutMs, bool captureOutput = true);

} // namespace superclone

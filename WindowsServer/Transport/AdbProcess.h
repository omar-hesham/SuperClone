#pragma once
#include <string>
#include <cstdint>

namespace superclone {

struct AdbResult {
    bool launched = false;   // process was created at all
    bool timedOut = false;
    int  exitCode = -1;
    std::string output;      // merged stdout+stderr
};

// Runs "<adbPath> <args>" hidden, with merged output capture and a hard
// timeout (the process is terminated on expiry). Never blocks forever.
AdbResult RunAdbCommand(const std::wstring& adbPath, const std::wstring& args, uint32_t timeoutMs);

} // namespace superclone

#include "AdbProcess.h"
#include <windows.h>
#include <thread>

namespace superclone {

AdbResult RunAdbCommand(const std::wstring& adbPath, const std::wstring& args, uint32_t timeoutMs) {
    AdbResult result;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return result;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmdLine = L"\"" + adbPath + L"\" " + args;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    si.hStdInput = INVALID_HANDLE_VALUE;

    PROCESS_INFORMATION pi{};
    // CreateProcessW may modify the command line buffer
    std::wstring mutableCmd = cmdLine;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe); // child owns its copy; ours must close so reads see EOF

    if (!ok) {
        CloseHandle(readPipe);
        return result;
    }
    result.launched = true;

    // Drain the pipe on a separate thread so a chatty child never fills it and deadlocks.
    std::string output;
    std::thread reader([readPipe, &output]() {
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(readPipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
            output.append(buf, got);
        }
    });

    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    if (wait == WAIT_TIMEOUT) {
        result.timedOut = true;
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
    }

    DWORD exitCode = DWORD(-1);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    result.exitCode = int(exitCode);

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    reader.join(); // pipe write end is closed once the child dies, so this terminates
    CloseHandle(readPipe);

    result.output = std::move(output);
    return result;
}

} // namespace superclone

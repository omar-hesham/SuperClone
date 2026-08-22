#include "AdbProcess.h"
#include <windows.h>
#include <thread>
#include <atomic>

namespace superclone {

AdbResult RunAdbCommand(const std::wstring& adbPath, const std::wstring& args,
                        uint32_t timeoutMs, bool captureOutput) {
    AdbResult result;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr, writePipe = nullptr;
    HANDLE nulHandle = INVALID_HANDLE_VALUE;

    if (captureOutput) {
        if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return result;
        SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    } else {
        nulHandle = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa,
                                OPEN_EXISTING, 0, nullptr);
        if (nulHandle == INVALID_HANDLE_VALUE) return result;
    }

    std::wstring cmdLine = L"\"" + adbPath + L"\" " + args;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = captureOutput ? writePipe : nulHandle;
    si.hStdError = captureOutput ? writePipe : nulHandle;
    si.hStdInput = INVALID_HANDLE_VALUE;

    PROCESS_INFORMATION pi{};
    // CreateProcessW may modify the command line buffer
    std::wstring mutableCmd = cmdLine;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (captureOutput) {
        CloseHandle(writePipe); // child owns its copy; ours must close so reads see EOF
    } else {
        CloseHandle(nulHandle);
    }

    if (!ok) {
        if (readPipe) CloseHandle(readPipe);
        return result;
    }
    result.launched = true;

    std::string output;
    std::thread reader;
    std::atomic<bool> readerDone{ false };
    if (captureOutput) {
        // Drain the pipe on a separate thread so a chatty child never fills it and deadlocks.
        reader = std::thread([readPipe, &output, &readerDone]() {
            char buf[4096];
            DWORD got = 0;
            while (ReadFile(readPipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
                output.append(buf, got);
            }
            readerDone = true;
        });
    }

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

    if (captureOutput) {
        // If the child spawned the persistent adb server daemon, the daemon
        // inherited our write handle and ReadFile will never see EOF. Give the
        // reader a short grace period, then cancel its blocking read.
        for (int i = 0; i < 30 && !readerDone.load(); ++i) Sleep(50);
        while (!readerDone.load()) {
            CancelSynchronousIo(reader.native_handle());
            Sleep(50);
        }
        reader.join();
        CloseHandle(readPipe);
        result.output = std::move(output);
    }
    return result;
}

} // namespace superclone

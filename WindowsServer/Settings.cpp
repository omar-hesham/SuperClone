#include "Settings.h"
#include "StatusBoard.h"

#include <windows.h>
#include <shlobj.h>
#include <fstream>
#include <string>

#pragma comment(lib, "Shell32.lib")

namespace settings {
namespace {

// %LOCALAPPDATA%\SuperClone\settings.ini, creating the folder on the way.
std::wstring SettingsPath(bool createDir) {
    PWSTR base = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) return L"";
    std::wstring dir(base);
    CoTaskMemFree(base);
    dir += L"\\SuperClone";
    if (createDir) CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\settings.ini";
}

int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

} // namespace

void Load() {
    const std::wstring path = SettingsPath(false);
    if (path.empty()) return;
    std::ifstream in(path);
    if (!in) return;   // first run

    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        if (val.empty()) continue;

        try {
            const int n = std::stoi(val);
            if (key == "quality")      Status().quality.store(ClampInt(n, 0, 2));
            else if (key == "mode")    Status().mode.store(ClampInt(n, 0, 1));
            // -1 means auto-virtual; anything else is a display index and is
            // validated later by the capture attempt, not here - the monitor
            // list can legitimately change between runs.
            else if (key == "display") Status().displayChoice.store(n < 0 ? -1 : n);
        } catch (...) {
            // A hand-edited or truncated file should not stop the program
            // starting; the compiled-in default is always a safe answer.
        }
    }
}

void Save() {
    const std::wstring path = SettingsPath(true);
    if (path.empty()) return;
    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    out << "quality=" << Status().quality.load() << "\n"
        << "mode="    << Status().mode.load()    << "\n"
        << "display=" << Status().displayChoice.load() << "\n";
}

} // namespace settings

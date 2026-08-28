#include "Settings.h"
#include "StatusBoard.h"

#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <array>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>

#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Bcrypt.lib")

namespace settings {
namespace {

std::array<uint8_t, 16> g_PairingToken{};
std::mutex g_SettingsMutex;

// %LOCALAPPDATA%\SuperClone\settings.ini, creating the folder on the way.
std::wstring SettingsPath(bool createDir) {
    wchar_t testPath[32768]{};
    const DWORD testPathLen = GetEnvironmentVariableW(
        L"SUPERCLONE_TEST_SETTINGS", testPath, DWORD(std::size(testPath)));
    if (testPathLen > 0 && testPathLen < std::size(testPath)) return testPath;

    PWSTR base = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) return L"";
    std::wstring dir(base);
    CoTaskMemFree(base);
    dir += L"\\SuperClone";
    if (createDir) CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\settings.ini";
}

int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

bool DecodeToken(const std::string& text, std::array<uint8_t, 16>& token) {
    if (text.size() != token.size() * 2) return false;
    std::array<uint8_t, 16> decoded{};
    for (size_t i = 0; i < decoded.size(); ++i) {
        unsigned int byte = 0;
        std::istringstream in(text.substr(i * 2, 2));
        in >> std::hex >> byte;
        if (!in || !in.eof() || byte > 0xFF) return false;
        decoded[i] = uint8_t(byte);
    }
    token = decoded;
    return true;
}

std::string EncodeToken(const std::array<uint8_t, 16>& token) {
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (uint8_t byte : token) out << std::setw(2) << unsigned(byte);
    return out.str();
}

bool IsZeroToken(const std::array<uint8_t, 16>& token) {
    for (uint8_t byte : token) if (byte != 0) return false;
    return true;
}

void MintToken() {
    do {
        if (BCryptGenRandom(nullptr, g_PairingToken.data(), ULONG(g_PairingToken.size()),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
            // The system RNG is expected on every supported Windows version.
            // Refuse an all-zero trust token if it ever fails.
            g_PairingToken.fill(0);
            return;
        }
    } while (IsZeroToken(g_PairingToken));
}

void SaveLocked() {
    const std::wstring path = SettingsPath(true);
    if (path.empty() || IsZeroToken(g_PairingToken)) return;
    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    out << "quality=" << Status().quality.load() << "\n"
        << "mode=" << Status().mode.load() << "\n"
        << "displayTarget=" << Status().displayTarget.load() << "\n"
        << "transport=" << Status().transportPolicy.load() << "\n"
        << "mirrorMode=" << Status().desiredMode.load() << "\n"
        << "mirrorProfile=" << Status().desiredProfile.load() << "\n"
        << "pairingToken=" << EncodeToken(g_PairingToken) << "\n";
}

} // namespace

void Load() {
    std::lock_guard<std::mutex> lock(g_SettingsMutex);
    const std::wstring path = SettingsPath(false);
    if (!path.empty()) {
        std::ifstream in(path);
        std::string line;
        while (in && std::getline(in, line)) {
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = line.substr(0, eq);
            const std::string val = line.substr(eq + 1);
            if (val.empty()) continue;

            if (key == "pairingToken") {
                DecodeToken(val, g_PairingToken);
                continue;
            }
            try {
                const int n = std::stoi(val);
                if (key == "quality")      Status().quality.store(ClampInt(n, 0, 2));
                else if (key == "mode")    Status().mode.store(ClampInt(n, 0, 1));
                else if (key == "displayTarget") Status().displayTarget.store(ClampInt(n, 0, 2));
                // 0 Auto, 1 USB only, 2 Wi-Fi only. ConnectionManager enforces it.
                else if (key == "transport") Status().transportPolicy.store(ClampInt(n, 0, 2));
                else if (key == "mirrorMode") Status().desiredMode.store(ClampInt(n, 0, 3));
                else if (key == "mirrorProfile") Status().desiredProfile.store(ClampInt(n, 0, 2));
            } catch (...) {
                // Hand-edited values leave the compiled-in default intact.
            }
        }
    }
    if (IsZeroToken(g_PairingToken)) {
        MintToken();
        SaveLocked();
    }
}

void Save() {
    std::lock_guard<std::mutex> lock(g_SettingsMutex);
    SaveLocked();
}

const std::array<uint8_t, 16>& PairingToken() {
    return g_PairingToken;
}

} // namespace settings

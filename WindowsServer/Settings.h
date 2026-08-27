#pragma once
#include <array>
#include <cstdint>

// The choices Omar made last time.
//
// Kept in %LOCALAPPDATA%\SuperClone\settings.ini rather than next to the exe,
// so the package folder stays something you can delete and rebuild without
// losing preferences, and so it works if this ever lands in Program Files.
//
// Deliberately not a config system: three values, plain key=value, no parser to
// go wrong. Anything richer can come when there is something richer to store.
namespace settings {

// Reads the file into the StatusBoard. Missing file or missing key just leaves
// the compiled-in default, so a first run and a corrupt file behave the same.
void Load();

// Writes the current StatusBoard choices back. Called after every change the
// user makes, because a setting that only survives a clean exit is a setting
// that does not survive.
void Save();

// Stable secret provisioned by physical USB trust. Load() creates and persists
// it once when settings.ini has no valid token.
const std::array<uint8_t, 16>& PairingToken();

} // namespace settings

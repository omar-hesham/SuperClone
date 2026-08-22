#pragma once
#include <windows.h>
#include "Protocol.h"

namespace superclone {

// Injects tablet touch/stylus events into Windows as synthetic PEN input
// (Windows Ink pointer with pressure), so pen-aware apps like Adobe Fresco
// see a real drawing device rather than a mouse.
class InputInjector {
public:
    bool Initialize();
    // ev coordinates are normalized 0..1 relative to the streamed video area.
    void Inject(const InputEvent& ev, UINT screenWidth, UINT screenHeight);
    void Shutdown();

private:
    HSYNTHETICPOINTERDEVICE m_Device = nullptr;
    bool m_InContact = false;
};

} // namespace superclone

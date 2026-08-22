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
    // originX/originY are the captured monitor's top-left on the VIRTUAL
    // desktop - required so an extended display gets the stroke, not the primary.
    void Inject(const InputEvent& ev, UINT screenWidth, UINT screenHeight,
                LONG originX = 0, LONG originY = 0);
    void Shutdown();

private:
    HSYNTHETICPOINTERDEVICE m_Device = nullptr;
    bool m_InContact = false;
};

} // namespace superclone

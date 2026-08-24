#include "InputInjector.h"
#include <iostream>
#include <algorithm>

namespace superclone {

bool InputInjector::Initialize() {
    m_Device = CreateSyntheticPointerDevice(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
    if (!m_Device) {
        std::cerr << "[input] CreateSyntheticPointerDevice failed: " << GetLastError() << std::endl;
        return false;
    }
    // Clear any pointer the SYSTEM still thinks is down. Force-killing this
    // process (which happened dozens of times during development) never runs
    // DestroySyntheticPointerDevice, and a pen left mid-stroke wedges the
    // injection path: Windows keeps returning TRUE and moving nothing.
    POINTER_TYPE_INFO info{};
    info.type = PT_PEN;
    POINTER_PEN_INFO& pen = info.penInfo;
    pen.pointerInfo.pointerType = PT_PEN;
    pen.pointerInfo.pointerId = 0;
    pen.pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
    InjectSyntheticPointerInput(m_Device, &info, 1);

    std::cout << "[input] Synthetic pen device ready (pressure-capable)" << std::endl;
    return true;
}

void InputInjector::Inject(const InputEvent& ev, UINT screenWidth, UINT screenHeight,
                           LONG originX, LONG originY) {
    if (!m_Device) return;

    const float nx = std::min(1.0f, std::max(0.0f, ev.x));
    const float ny = std::min(1.0f, std::max(0.0f, ev.y));

    POINTER_TYPE_INFO info{};
    info.type = PT_PEN;
    POINTER_PEN_INFO& pen = info.penInfo;
    pen.pointerInfo.pointerType = PT_PEN;
    // ptPixelLocation is measured from the top-left of the VIRTUAL DESKTOP, not
    // from the primary monitor. Those are the same point only while every
    // display sits at a non-negative coordinate. The moment Omar dragged the
    // virtual display to the LEFT of his primary, the desktop origin became
    // (-1640, 0) and every injection landed 1640px off - y stayed exact, x was
    // out by precisely the virtual display's width, which is what gave it away.
    const LONG vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const LONG vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    pen.pointerInfo.ptPixelLocation.x = originX + LONG(nx * (screenWidth - 1)) - vx;
    pen.pointerInfo.ptPixelLocation.y = originY + LONG(ny * (screenHeight - 1)) - vy;

    POINTER_FLAGS flags;
    switch (ev.action) {
    case 0: // ACTION_DOWN
        flags = POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_PRIMARY;
        m_InContact = true;
        break;
    case 2: // ACTION_MOVE
        flags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_PRIMARY;
        if (m_InContact) flags |= POINTER_FLAG_INCONTACT;
        break;
    case 1: // ACTION_UP
        flags = POINTER_FLAG_UP | POINTER_FLAG_PRIMARY;
        m_InContact = false;
        break;
    case 3: // ACTION_CANCEL
        flags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
        m_InContact = false;
        break;
    case ACTION_HOVER:
        // In range but not touching: Windows Ink moves the brush cursor and
        // apps like Fresco show the brush outline under the pen tip.
        flags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_PRIMARY;
        m_InContact = false;
        break;
    case ACTION_HOVER_EXIT:
        flags = POINTER_FLAG_UPDATE | POINTER_FLAG_PRIMARY;  // drops INRANGE
        m_InContact = false;
        break;
    default:
        return; // multi-pointer secondary actions: single-pen MVP ignores them
    }
    pen.pointerInfo.pointerFlags = flags;

    // Barrel and eraser must reach Windows Ink as PEN FLAGS, not as a
    // different button: Fresco switches tool on the eraser flag alone.
    pen.penFlags = PEN_FLAG_NONE;
    if (ev.pointerId & PENBIT_BARREL) pen.penFlags |= PEN_FLAG_BARREL;
    if (ev.pointerId & PENBIT_ERASER) pen.penFlags |= PEN_FLAG_ERASER | PEN_FLAG_INVERTED;
    pen.penMask = PEN_MASK_PRESSURE;
    const float pressure = std::min(1.0f, std::max(0.0f, ev.pressure));
    // Windows pen pressure range is 0..1024; contactless events carry 0.
    const bool contactless = ev.action == 1 || ev.action == 3 ||
                             ev.action == ACTION_HOVER || ev.action == ACTION_HOVER_EXIT;
    pen.pressure = contactless ? 0 : UINT32(pressure * 1024.0f);

    const BOOL ok = InjectSyntheticPointerInput(m_Device, &info, 1);
    if (ev.action == 0) { // pen-down only: enough to verify placement, no spam
        // Where the pointer ACTUALLY landed, not just where we asked. Windows can
        // accept an injection, return TRUE, and put it somewhere else - or nowhere.
        POINT actual{};
        GetCursorPos(&actual);
        std::cout << "[pen] down at (" << pen.pointerInfo.ptPixelLocation.x
                  << "," << pen.pointerInfo.ptPixelLocation.y
                  << ") pressure=" << pen.pressure << (ok ? "" : " FAILED")
                  << " | cursor now (" << actual.x << "," << actual.y << ")" << std::endl;
    }
    if (!ok) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::cerr << "[input] InjectSyntheticPointerInput failed: " << GetLastError()
                      << " (elevated target window?)" << std::endl;
        }
    }
}

void InputInjector::Shutdown() {
    if (m_Device) {
        DestroySyntheticPointerDevice(m_Device);
        m_Device = nullptr;
    }
}

} // namespace superclone

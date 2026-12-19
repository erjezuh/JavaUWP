#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "launcher_mouse.h"
#include "mouse_support_api.h"

namespace {
typedef int (*PollFrameFn)(MouseSupportFrame*);
typedef unsigned int (*LastActivityFn)(void);
typedef int (*NativeAvailableFn)(void);
typedef void (*SetHostStateFn)(const MouseSupportHostState*);
// A leftover of more than a few notches after a spin is thrown away instead of
// being queued, so the list never keeps gliding after the wheel stopped.
constexpr float kMaxWheelResidual = 6.0f;
constexpr int kCursorModeNormal = 0x00034001;
constexpr float kProtocolWidth = 1920.0f;
constexpr float kProtocolHeight = 1080.0f;
}

LauncherMouse::LauncherMouse() {
    HMODULE handle = LoadPackagedLibrary(L"mouse_support.dll", 0);
    if (handle) {
        module_ = handle;
        pollProc_ = reinterpret_cast<void*>(GetProcAddress(handle, "MouseSupport_PollFrame"));
        activityProc_ = reinterpret_cast<void*>(GetProcAddress(handle, "MouseSupport_LastActivityTickMs"));
        setHostProc_ = reinterpret_cast<void*>(GetProcAddress(handle, "MouseSupport_SetHostState"));
        nativeProc_ = reinterpret_cast<void*>(GetProcAddress(handle, "MouseSupport_NativeMouseAvailable"));
        available_ = pollProc_ != nullptr;
    }
}

LauncherMouse::~LauncherMouse() {
}

void LauncherMouse::PushHostState(float renderWidth, float renderHeight) {
    if (!setHostProc_) {
        return;
    }
    // launcher ui always wants a visible cursor, so report menu mode; the dll
    // otherwise keeps its gameplay default and the relay never shows the cursor
    MouseSupportHostState state;
    state.windowWidth = static_cast<int>(renderWidth);
    state.windowHeight = static_cast<int>(renderHeight);
    state.menuWidth = static_cast<int>(renderWidth);
    state.menuHeight = static_cast<int>(renderHeight);
    state.cursorMode = kCursorModeNormal;
    state.menuCursorX = x_;
    state.menuCursorY = y_;
    reinterpret_cast<SetHostStateFn>(setHostProc_)(&state);
}

void LauncherMouse::Update(float renderWidth, float renderHeight) {
    if (!available_ || renderWidth <= 1.0f || renderHeight <= 1.0f) {
        return;
    }

    // Publish the host state even before the first sample arrives. Without this
    // the dll keeps its 1920x1080 gameplay defaults, the launcher never reports
    // menu mode, and an absolute-tracking relay aims at the wrong resolution.
    PushHostState(renderWidth, renderHeight);

    // A mouse is present if the DLL has ever seen one. The old check also required
    // input in the last three seconds, so the launcher hid the pointer (and
    // stopped reading buttons) whenever the mouse rested for a moment, and the
    // first sample after that re-seeded it in the middle of the screen.
    connected_ = sawMouse_;
    if (!connected_ && nativeProc_) {
        NativeAvailableFn nativeAvailable = reinterpret_cast<NativeAvailableFn>(nativeProc_);
        if (nativeAvailable() != 0) {
            connected_ = true;
            sawMouse_ = true;
        }
    }
    if (!connected_ && activityProc_) {
        LastActivityFn activity = reinterpret_cast<LastActivityFn>(activityProc_);
        if (activity() != 0) {
            connected_ = true;
            sawMouse_ = true;
        }
    }

    if (!connected_) {
        seeded_ = false;
        clickLatched_ = false;
        prevLeftDown_ = false;
        wheel_ = 0.0f;
        wheelResidual_ = 0.0f;
        return;
    }

    if (!seeded_) {
        x_ = renderWidth * 0.5f;
        y_ = renderHeight * 0.5f;
        seeded_ = true;
    }

    MouseSupportFrame frame;
    PollFrameFn poll = reinterpret_cast<PollFrameFn>(pollProc_);
    if (poll(&frame)) {
        if (frame.hasAbsolute) {
            if (frame.absoluteWindow) {
                x_ = static_cast<float>(frame.absX);
                y_ = static_cast<float>(frame.absY);
            } else {
                x_ = static_cast<float>(frame.absX) * (renderWidth / kProtocolWidth);
                y_ = static_cast<float>(frame.absY) * (renderHeight / kProtocolHeight);
            }
        } else {
            x_ += static_cast<float>(frame.dx) * (renderWidth / kProtocolWidth);
            y_ += static_cast<float>(frame.dy) * (renderHeight / kProtocolHeight);
        }
        if (x_ < 0.0f) x_ = 0.0f;
        if (y_ < 0.0f) y_ = 0.0f;
        if (x_ > renderWidth) x_ = renderWidth;
        if (y_ > renderHeight) y_ = renderHeight;

        // frame.wheel already arrives in detents, fractional included
        wheel_ += static_cast<float>(frame.wheel);

        // The mailbox only reports edges for changes, so every press event here
        // is a real new press. Requiring prevLeftDown_ to be false used to drop
        // a click whenever the release edge was consumed by another reader.
        for (int i = 0; i < frame.buttonCount; ++i) {
            if (frame.buttons[i].button != 0) {
                continue;
            }
            if (frame.buttons[i].action != 0) {
                clickLatched_ = true;
                prevLeftDown_ = true;
            } else {
                prevLeftDown_ = false;
            }
        }
    }
}

bool LauncherMouse::TakeClick() {
    if (clickLatched_) {
        clickLatched_ = false;
        return true;
    }
    return false;
}

float LauncherMouse::TakeWheel() {
    float value = wheel_;
    wheel_ = 0.0f;
    wheelResidual_ = 0.0f;
    return value;
}

int LauncherMouse::TakeWheelNotches(int maxPerFrame) {
    const float pending = wheel_ + wheelResidual_;
    wheel_ = 0.0f;
    wheelResidual_ = 0.0f;
    if (maxPerFrame < 1) maxPerFrame = 1;

    const float magnitude = pending < 0.0f ? -pending : pending;
    int notches = (int)magnitude;
    if (notches > maxPerFrame) notches = maxPerFrame;
    if (pending < 0.0f) notches = -notches;

    float residual = pending - (float)notches;
    if (residual > kMaxWheelResidual) residual = kMaxWheelResidual;
    if (residual < -kMaxWheelResidual) residual = -kMaxWheelResidual;
    wheelResidual_ = residual;
    return notches;
}

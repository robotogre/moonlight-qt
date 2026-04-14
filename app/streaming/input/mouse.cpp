#include "input.h"
#include "streaming/session.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include "streaming/streamutils.h"

#ifdef Q_OS_DARWIN
#include "rawinput_mac.h"
#endif

#include <cmath>

Uint32 SdlInputHandler::gamepadResetTimerCallback(Uint32 interval, void* param)
{
    SdlInputHandler* me = reinterpret_cast<SdlInputHandler*>(param);

    // Send centered stick event (all zeros)
    LiSendMultiControllerEvent(
        me->m_VirtualGamepadIndex,
        0x1,
        0, 0, 0, 0, 0, 0, 0);

    me->m_GamepadResetTimer = 0;
    return 0; // Don't repeat
}

void SdlInputHandler::handleMouseButtonEvent(SDL_MouseButtonEvent* event)
{
    int button;

#ifdef Q_OS_DARWIN
    // Pressing/releasing the trackpad shifts the finger slightly.
    // Reset raw trackpad tracking so the displacement is absorbed.
    // Also zero the fractional accumulators so any displacement deltas
    // already drained by the timer (sitting in the accumulators waiting
    // to be sent as mouse moves) are discarded.
    if (m_RawTrackpad) {
        m_DeaccelXAccum = 0.0;
        m_DeaccelYAccum = 0.0;
        m_RawTrackpad->resetTracking();
    }
#endif

    if (m_MouseForwardingDisabled && !m_GamepadModeEnabled) {
        return;
    }

    if (m_GamepadModeEnabled) {
        if (event->which == SDL_TOUCH_MOUSEID) {
            return;
        }

        unsigned char lt = 0, rt = 0;

        if (event->button == SDL_BUTTON_LEFT) {
            rt = (event->state == SDL_PRESSED) ? 0xFF : 0x00;
        }
        else if (event->button == SDL_BUTTON_RIGHT) {
            lt = (event->state == SDL_PRESSED) ? 0xFF : 0x00;
        }
        else {
            // Pass other buttons through as normal mouse buttons
            goto normal_mouse_button;
        }

        LiSendMultiControllerEvent(
            m_VirtualGamepadIndex,
            0x1,
            0,      // no buttons
            lt, rt,
            0, 0,   // left stick centered
            0, 0);  // right stick centered
        return;
    }

    normal_mouse_button:

    if (event->which == SDL_TOUCH_MOUSEID) {
        // Ignore synthetic mouse events
        return;
    }
    else if (!isCaptureActive()) {
        if (event->button == SDL_BUTTON_LEFT && event->state == SDL_RELEASED &&
                isMouseInVideoRegion(event->x, event->y)) {
            // Capture the mouse again if clicked when unbound.
            // We start capture on left button released instead of
            // pressed to avoid sending an errant mouse button released
            // event to the host when clicking into our window (since
            // the pressed event was consumed by this code).
            setCaptureActive(true);
        }

        // Not capturing
        return;
    }
    else if (m_AbsoluteMouseMode && !isMouseInVideoRegion(event->x, event->y) && event->state == SDL_PRESSED) {
        // Ignore button presses outside the video region, but allow button releases
        return;
    }

    switch (event->button)
    {
        case SDL_BUTTON_LEFT:
            button = BUTTON_LEFT;
            break;
        case SDL_BUTTON_MIDDLE:
            button = BUTTON_MIDDLE;
            break;
        case SDL_BUTTON_RIGHT:
            button = BUTTON_RIGHT;
            break;
        case SDL_BUTTON_X1:
            button = BUTTON_X1;
            break;
        case SDL_BUTTON_X2:
            button = BUTTON_X2;
            break;
        default:
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Unhandled button event: %d",
                        event->button);
            return;
    }

    if (m_SwapMouseButtons) {
        if (button == BUTTON_RIGHT)
            button = BUTTON_LEFT;
        else if (button == BUTTON_LEFT)
            button = BUTTON_RIGHT;
    }

    LiSendMouseButtonEvent(event->state == SDL_PRESSED ?
                               BUTTON_ACTION_PRESS :
                               BUTTON_ACTION_RELEASE,
                           button);
}

void SdlInputHandler::handleMouseMotionEvent(SDL_MouseMotionEvent* event)
{
    if (m_MouseForwardingDisabled && !m_GamepadModeEnabled) {
        return;
    }

    if (!isCaptureActive()) {
        // Not capturing
        return;
    }
    else if (event->which == SDL_TOUCH_MOUSEID) {
        // Ignore synthetic mouse events
        return;
    }

    // Batch all pending mouse motion events to save CPU time
    Sint32 x = event->x, y = event->y, xrel = event->xrel, yrel = event->yrel;
    SDL_Event nextEvent;
    while (SDL_PeepEvents(&nextEvent, 1, SDL_GETEVENT, SDL_MOUSEMOTION, SDL_MOUSEMOTION) > 0) {
        event = &nextEvent.motion;

        // Ignore synthetic mouse events
        if (event->which != SDL_TOUCH_MOUSEID) {
            x = event->x;
            y = event->y;
            xrel += event->xrel;
            yrel += event->yrel;
        }
    }

    // We should not reference the original event anymore
    event = nullptr;

    if (m_GamepadModeEnabled) {
        // Convert mouse delta to right-stick deflection.
        // sensitivity = pixels of mouse delta for full stick deflection.
        // Trackpad deltas range from ~3 (slow) to ~300 (fast swipe),
        // so 200 gives good analog range: slow=~5%, medium=~20%, fast=100%.
        const float sensitivity = 200.0f;

        short rsX = (short)SDL_clamp((int)(xrel * (32767.0f / sensitivity)), -32768, 32767);
        short rsY = (short)SDL_clamp((int)(yrel * (32767.0f / sensitivity)), -32768, 32767);

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "GAMEPAD: xrel=%d yrel=%d -> rsX=%d rsY=%d",
                    xrel, yrel, rsX, rsY);

        LiSendMultiControllerEvent(
            m_VirtualGamepadIndex,
            0x1,        // active mask
            0,          // no buttons
            0, 0,       // triggers
            0, 0,       // left stick centered
            rsX, rsY);  // right stick = mouse delta

        // Reset timer: when no new motion arrives within 16ms,
        // snap the stick back to center.
        if (m_GamepadResetTimer != 0) {
            SDL_RemoveTimer(m_GamepadResetTimer);
        }
        // Mouse events stream at ~125Hz while finger moves. A 150ms gap
        // means the finger has stopped — snap stick back to center.
        m_GamepadResetTimer = SDL_AddTimer(150, gamepadResetTimerCallback, this);
        return;
    }

    if (m_AbsoluteMouseMode) {
        int windowWidth, windowHeight;
        SDL_GetWindowSize(m_Window, &windowWidth, &windowHeight);

        SDL_Rect src, dst;
        bool mouseInVideoRegion;

        src.x = src.y = 0;
        src.w = m_StreamWidth;
        src.h = m_StreamHeight;

        dst.x = dst.y = 0;
        dst.w = windowWidth;
        dst.h = windowHeight;

        // Use the stream and window sizes to determine the video region
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        mouseInVideoRegion = isMouseInVideoRegion(x, y, windowWidth, windowHeight);

        // Clamp motion to the video region
        x = qMin(qMax(x - dst.x, 0), dst.w);
        y = qMin(qMax(y - dst.y, 0), dst.h);

        // Send the mouse position update if one of the following is true:
        // a) it is in the video region now
        // b) it just left the video region (to ensure the mouse is clamped to the video boundary)
        // c) a mouse button is still down from before the cursor left the video region (to allow smooth dragging)
        Uint32 buttonState = SDL_GetMouseState(nullptr, nullptr);
        if (buttonState == 0) {
            if (m_PendingMouseButtonsAllUpOnVideoRegionLeave) {
                // Stop capturing the mouse now
                SDL_CaptureMouse(SDL_FALSE);
                m_PendingMouseButtonsAllUpOnVideoRegionLeave = false;
            }
        }
        if (mouseInVideoRegion || m_MouseWasInVideoRegion || m_PendingMouseButtonsAllUpOnVideoRegionLeave) {
            LiSendMousePositionEvent((short)x, (short)y, dst.w, dst.h);
        }

        // Adjust the cursor visibility if applicable
        if (mouseInVideoRegion ^ m_MouseWasInVideoRegion) {
            SDL_ShowCursor((mouseInVideoRegion && m_MouseCursorCapturedVisibilityState == SDL_DISABLE) ? SDL_DISABLE : SDL_ENABLE);
            if (!mouseInVideoRegion && buttonState != 0) {
                // If we still have a button pressed on leave, wait for that to come up
                // before we stop sending mouse position events.
                m_PendingMouseButtonsAllUpOnVideoRegionLeave = true;
            }
        }

        m_MouseWasInVideoRegion = mouseInVideoRegion;
    }
    else {
#ifdef Q_OS_DARWIN
        // When raw trackpad is active, trackpad deltas are sent via the
        // timer-driven sendRawTrackpadDeltas() path instead. Discard the
        // SDL event's trackpad deltas to avoid double-sending.
        if (m_RawTrackpad && m_RawTrackpad->isActive()) {
            return;
        }
#endif

        // Apply de-acceleration curve to counteract macOS trackpad acceleration.
        // Formula: output = sensitivity * sign(delta) * pow(abs(delta), exponent)
        // exponent < 1.0 compresses large deltas (counteracts OS acceleration)
        // exponent = 1.0 is linear (sensitivity scaling only)
        // Default: sensitivity=1.0, exponent=0.5 (square root curve)
        if (m_MouseAccelExponent != 1.0f || m_MouseSensitivity != 1.0f) {
            double dx = (double)xrel;
            double dy = (double)yrel;

            double absDx = std::abs(dx);
            double absDy = std::abs(dy);

            if (absDx > 0.0) {
                dx = std::copysign(std::pow(absDx, (double)m_MouseAccelExponent), dx) * (double)m_MouseSensitivity;
            }
            if (absDy > 0.0) {
                dy = std::copysign(std::pow(absDy, (double)m_MouseAccelExponent), dy) * (double)m_MouseSensitivity;
            }

            // Accumulate fractional remainders so small movements aren't lost
            m_DeaccelXAccum += dx;
            m_DeaccelYAccum += dy;
            xrel = (int)m_DeaccelXAccum;
            yrel = (int)m_DeaccelYAccum;
            m_DeaccelXAccum -= xrel;
            m_DeaccelYAccum -= yrel;
        }

        // When F is held, zoom is 4x so halve mouse sensitivity to compensate.
        if (Session::get()->isZoomActive()) {
            static double xAccum = 0.0, yAccum = 0.0;
            xAccum += xrel * 0.5;
            yAccum += yrel * 0.5;
            xrel = (int)xAccum;
            yrel = (int)yAccum;
            xAccum -= xrel;
            yAccum -= yrel;
        }

        LiSendMouseMoveEvent(xrel, yrel);
    }
}

void SdlInputHandler::sendRawTrackpadDeltas()
{
#ifdef Q_OS_DARWIN
    if (!m_RawTrackpad || !isCaptureActive() || m_AbsoluteMouseMode || m_GamepadModeEnabled) {
        return;
    }

    double rawDx, rawDy;
    if (m_RawTrackpad->drainDeltas(rawDx, rawDy)) {
        rawDx *= (double)m_MouseSensitivity;
        rawDy *= (double)m_MouseSensitivity;

        m_DeaccelXAccum += rawDx;
        m_DeaccelYAccum += rawDy;
        short xrel = (short)m_DeaccelXAccum;
        short yrel = (short)m_DeaccelYAccum;
        m_DeaccelXAccum -= xrel;
        m_DeaccelYAccum -= yrel;

        if (xrel != 0 || yrel != 0) {
            LiSendMouseMoveEvent(xrel, yrel);
        }
    }
#endif
}

void SdlInputHandler::handleMouseWheelEvent(SDL_MouseWheelEvent* event)
{
    if (m_MouseForwardingDisabled && !m_GamepadModeEnabled) {
        return;
    }

    if (!isCaptureActive()) {
        // Not capturing
        return;
    }
    else if (event->which == SDL_TOUCH_MOUSEID) {
        // Ignore synthetic mouse events
        return;
    }

    if (m_AbsoluteMouseMode) {
        int mouseX, mouseY;
        SDL_GetMouseState(&mouseX, &mouseY);
        if (!isMouseInVideoRegion(mouseX, mouseY)) {
            // Ignore scroll events outside the video region
            return;
        }
    }

#if SDL_VERSION_ATLEAST(2, 0, 18)
    if (event->preciseY != 0.0f) {
        // Invert the scroll direction if needed
        if (m_ReverseScrollDirection) {
            event->preciseY = -event->preciseY;
        }

#ifdef Q_OS_DARWIN
        // HACK: Clamp the scroll values on macOS to prevent OS scroll acceleration
        // from generating wild scroll deltas when scrolling quickly.
        event->preciseY = SDL_clamp(event->preciseY, -1.0f, 1.0f);
#endif

        LiSendHighResScrollEvent((short)(event->preciseY * 120)); // WHEEL_DELTA
    }

    if (event->preciseX != 0.0f) {
        // Invert the scroll direction if needed
        if (m_ReverseScrollDirection) {
            event->preciseX = -event->preciseY;
        }

#ifdef Q_OS_DARWIN
        // HACK: Clamp the scroll values on macOS to prevent OS scroll acceleration
        // from generating wild scroll deltas when scrolling quickly.
        event->preciseX = SDL_clamp(event->preciseX, -1.0f, 1.0f);
#endif

        LiSendHighResHScrollEvent((short)(event->preciseX * 120)); // WHEEL_DELTA
    }
#else
    if (event->y != 0) {
        // Invert the scroll direction if needed
        if (m_ReverseScrollDirection) {
            event->y = -event->y;
        }

#ifdef Q_OS_DARWIN
        // See comment above
        event->y = SDL_clamp(event->y, -1, 1);
#endif

        LiSendScrollEvent((signed char)event->y);
    }

    if (event->x != 0) {
        // Invert the scroll direction if needed
        if (m_ReverseScrollDirection) {
            event->x = -event->x;
        }

#ifdef Q_OS_DARWIN
        // See comment above
        event->x = SDL_clamp(event->x, -1, 1);
#endif

        LiSendHScrollEvent((signed char)event->x);
    }
#endif
}

bool SdlInputHandler::isMouseInVideoRegion(int mouseX, int mouseY, int windowWidth, int windowHeight)
{
    SDL_Rect src, dst;

    if (windowWidth < 0 || windowHeight < 0) {
        SDL_GetWindowSize(m_Window, &windowWidth, &windowHeight);
    }

    src.x = src.y = 0;
    src.w = m_StreamWidth;
    src.h = m_StreamHeight;

    dst.x = dst.y = 0;
    dst.w = windowWidth;
    dst.h = windowHeight;

    // Use the stream and window sizes to determine the video region
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    return (mouseX >= dst.x && mouseX <= dst.x + dst.w) &&
           (mouseY >= dst.y && mouseY <= dst.y + dst.h);
}

void SdlInputHandler::updatePointerRegionLock()
{
    // Pointer region lock is irrelevant in relative mouse mode
    if (SDL_GetRelativeMouseMode()) {
        return;
    }

    // Our pointer lock behavior tracks with the fullscreen mode unless the user has
    // toggled it themselves using the keyboard shortcut. If that's the case, they
    // have full control over it and we don't touch it anymore.
    if (!m_PointerRegionLockToggledByUser) {
        // Lock the pointer in true full-screen mode or in any fullscreen mode when only a single monitor is present
        Uint32 fullscreenFlags = SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
        m_PointerRegionLockActive = (fullscreenFlags == SDL_WINDOW_FULLSCREEN) ||
                                    (fullscreenFlags != 0 && SDL_GetNumVideoDisplays() == 1);
    }

    // If region lock is enabled, grab the cursor so it can't accidentally leave our window.
    if (isCaptureActive() && m_PointerRegionLockActive) {
#if SDL_VERSION_ATLEAST(2, 0, 18)
        SDL_Rect src, dst;

        src.x = src.y = 0;
        src.w = m_StreamWidth;
        src.h = m_StreamHeight;

        dst.x = dst.y = 0;
        SDL_GetWindowSize(m_Window, &dst.w, &dst.h);

        // Use the stream and window sizes to determine the video region
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        // SDL 2.0.18 lets us lock the cursor to a specific region
        SDL_SetWindowMouseRect(m_Window, &dst);
#elif SDL_VERSION_ATLEAST(2, 0, 15)
        // SDL 2.0.15 only lets us lock the cursor to the whole window
        SDL_SetWindowMouseGrab(m_Window, SDL_TRUE);
#else
        SDL_SetWindowGrab(m_Window, SDL_TRUE);
#endif
    }
    else {
        // Allow the cursor to leave the bounds of our video region or window
#if SDL_VERSION_ATLEAST(2, 0, 18)
        SDL_SetWindowMouseRect(m_Window, nullptr);
#elif SDL_VERSION_ATLEAST(2, 0, 15)
        SDL_SetWindowMouseGrab(m_Window, SDL_FALSE);
#else
        SDL_SetWindowGrab(m_Window, SDL_FALSE);
#endif
    }
}

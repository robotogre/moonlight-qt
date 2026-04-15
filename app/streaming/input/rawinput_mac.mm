#include "rawinput_mac.h"

#ifdef __APPLE__

#include <CoreGraphics/CoreGraphics.h>
#include <atomic>
#include <mutex>

#include "SDL_compat.h"

// Must match session.cpp
#define SDL_CODE_RAW_TRACKPAD_POLL 106

// CGEvent field IDs for unaccelerated pointer movement (macOS 10.15+, SDK headers)
static constexpr CGEventField kUnaccelX = (CGEventField)170; // kCGEventUnacceleratedPointerMovementX
static constexpr CGEventField kUnaccelY = (CGEventField)171; // kCGEventUnacceleratedPointerMovementY

struct MacRawTrackpad::Impl {
    CFMachPortRef eventTap = nullptr;
    CFRunLoopSourceRef runLoopSource = nullptr;
    CFRunLoopRef tapRunLoop = nullptr;

    std::mutex deltaMutex;
    double accumX = 0.0;
    double accumY = 0.0;
    bool hasDelta = false;

    // EMA filter state for denoising raw deltas
    double filteredDx = 0.0;
    double filteredDy = 0.0;

    bool active = false;
    SDL_TimerID pollTimer = 0;
    double scaleFactor = 1.0;
    std::atomic<bool> resetRequested{false};

    static Impl* s_instance;

    static CGEventRef eventCallback(CGEventTapProxy proxy, CGEventType type,
                                     CGEventRef event, void* userInfo);
    static Uint32 pollTimerCallback(Uint32 interval, void* param);
};

MacRawTrackpad::Impl* MacRawTrackpad::Impl::s_instance = nullptr;

CGEventRef MacRawTrackpad::Impl::eventCallback(CGEventTapProxy proxy, CGEventType type,
                                                CGEventRef event, void* userInfo)
{
    (void)proxy;
    (void)userInfo;

    Impl* self = s_instance;
    if (!self) return event;

    // Re-enable the tap if macOS disabled it due to timeout
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (self->eventTap) {
            CGEventTapEnable(self->eventTap, true);
        }
        return event;
    }

    // If a click reset was requested, zero filter state and skip this delta
    if (self->resetRequested.exchange(false)) {
        self->filteredDx = 0.0;
        self->filteredDy = 0.0;
        return event;
    }

    // Read unaccelerated deltas (points, not normalized)
    double rawDx = CGEventGetDoubleValueField(event, kUnaccelX);
    double rawDy = CGEventGetDoubleValueField(event, kUnaccelY);

    // Warn once if fields 170/171 return zero — may not be populated for trackpad
    if (rawDx == 0.0 && rawDy == 0.0) {
        // Check if the regular deltas are non-zero (meaning there IS movement,
        // but the unaccelerated fields aren't populated)
        double regDx = CGEventGetDoubleValueField(event, kCGMouseEventDeltaX);
        double regDy = CGEventGetDoubleValueField(event, kCGMouseEventDeltaY);
        if (regDx != 0.0 || regDy != 0.0) {
            static bool warned = false;
            if (!warned) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Raw trackpad: CGEvent fields 170/171 (unaccelerated) "
                            "returned 0 but regular deltas are non-zero (%.1f, %.1f). "
                            "Unaccelerated deltas may not be available for this input device.",
                            regDx, regDy);
                warned = true;
            }
        }
        return event;
    }

    // EMA (Exponential Moving Average) denoising of raw trackpad deltas.
    //
    // Formula: filtered = alpha * raw + (1 - alpha) * previous_filtered
    //
    // This smooths high-frequency jitter without introducing acceleration:
    // - Linear filter with fixed alpha — large and small deltas get identical
    //   proportional treatment, unlike 1-Euro which varies alpha with speed.
    // - Unity DC gain: total displacement is preserved. During ramp-up the
    //   filter under-reports (lags), during ramp-down it over-reports (releases
    //   stored energy). The integral over a complete gesture is unchanged —
    //   swipe from A to B always arrives at B.
    // - Group delay at 125Hz: alpha=0.5 → ~8ms, alpha=0.3 → ~19ms.
    //   Human perception of mouse latency starts around 20-30ms.
    //
    // Tuning:
    //   alpha = 1.0  → passthrough (no smoothing, equivalent to raw input)
    //   alpha = 0.5  → light smoothing, ~8ms delay
    //   alpha = 0.3  → heavier smoothing, ~19ms delay
    static constexpr double kSmoothingAlpha = 0.3;
    self->filteredDx = kSmoothingAlpha * rawDx + (1.0 - kSmoothingAlpha) * self->filteredDx;
    self->filteredDy = kSmoothingAlpha * rawDy + (1.0 - kSmoothingAlpha) * self->filteredDy;

    double scaledDx = self->filteredDx * self->scaleFactor;
    double scaledDy = self->filteredDy * self->scaleFactor;

    {
        std::lock_guard<std::mutex> lock(self->deltaMutex);
        self->accumX += scaledDx;
        self->accumY += scaledDy;
        self->hasDelta = true;
    }

    return event;
}

Uint32 MacRawTrackpad::Impl::pollTimerCallback(Uint32 interval, void* param)
{
    (void)param;
    Impl* self = s_instance;
    if (!self) return interval;

    std::lock_guard<std::mutex> lock(self->deltaMutex);
    if (self->hasDelta) {
        SDL_Event event = {};
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_RAW_TRACKPAD_POLL;
        SDL_PushEvent(&event);
    }
    return interval;
}

MacRawTrackpad::MacRawTrackpad()
    : m_impl(new Impl())
{
}

MacRawTrackpad::~MacRawTrackpad()
{
    stop();
    delete m_impl;
}

bool MacRawTrackpad::start()
{
    if (m_impl->active) return true;

    // Request Input Monitoring permission (prompts user if not yet granted)
    CGRequestListenEventAccess();

    // Create a listen-only event tap for mouse movement events.
    // kCGEventTapOptionListenOnly requires Input Monitoring (not Accessibility).
    CGEventMask mask = CGEventMaskBit(kCGEventMouseMoved)
                     | CGEventMaskBit(kCGEventLeftMouseDragged)
                     | CGEventMaskBit(kCGEventRightMouseDragged)
                     | CGEventMaskBit(kCGEventOtherMouseDragged);

    m_impl->eventTap = CGEventTapCreate(
        kCGHIDEventTap,
        kCGHeadInsertEventTap,
        kCGEventTapOptionListenOnly,
        mask,
        Impl::eventCallback,
        nullptr);

    if (!m_impl->eventTap) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Raw trackpad: CGEventTapCreate failed — Input Monitoring "
                    "permission may be denied. Falling back to SDL (accelerated).");
        return false;
    }

    // Set up singleton for callback routing
    Impl::s_instance = m_impl;

    // Add the event tap to the current run loop
    m_impl->runLoopSource = CFMachPortCreateRunLoopSource(kCFAllocatorDefault,
                                                          m_impl->eventTap, 0);
    m_impl->tapRunLoop = CFRunLoopGetCurrent();
    CFRunLoopAddSource(m_impl->tapRunLoop, m_impl->runLoopSource,
                       kCFRunLoopCommonModes);
    CGEventTapEnable(m_impl->eventTap, true);

    m_impl->active = true;

    // Start a 125Hz poll timer to push SDL_USEREVENT when deltas are pending
    m_impl->pollTimer = SDL_AddTimer(8, Impl::pollTimerCallback, nullptr);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Raw trackpad: CGEventTap started (scale=%.1f)", m_impl->scaleFactor);
    return true;
}

void MacRawTrackpad::stop()
{
    if (!m_impl->active) return;

    if (m_impl->pollTimer) {
        SDL_RemoveTimer(m_impl->pollTimer);
        m_impl->pollTimer = 0;
    }

    if (m_impl->eventTap) {
        CGEventTapEnable(m_impl->eventTap, false);
    }

    if (m_impl->runLoopSource && m_impl->tapRunLoop) {
        CFRunLoopRemoveSource(m_impl->tapRunLoop, m_impl->runLoopSource,
                              kCFRunLoopCommonModes);
    }

    if (m_impl->runLoopSource) {
        CFRelease(m_impl->runLoopSource);
        m_impl->runLoopSource = nullptr;
    }

    if (m_impl->eventTap) {
        CFRelease(m_impl->eventTap);
        m_impl->eventTap = nullptr;
    }

    m_impl->tapRunLoop = nullptr;
    Impl::s_instance = nullptr;
    m_impl->active = false;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Raw trackpad: stopped");
}

bool MacRawTrackpad::drainDeltas(double& dx, double& dy)
{
    std::lock_guard<std::mutex> lock(m_impl->deltaMutex);
    if (!m_impl->hasDelta) {
        dx = 0.0;
        dy = 0.0;
        return false;
    }

    dx = m_impl->accumX;
    dy = m_impl->accumY;
    m_impl->accumX = 0.0;
    m_impl->accumY = 0.0;
    m_impl->hasDelta = false;
    return true;
}

void MacRawTrackpad::resetTracking()
{
    {
        std::lock_guard<std::mutex> lock(m_impl->deltaMutex);
        m_impl->accumX = 0.0;
        m_impl->accumY = 0.0;
        m_impl->hasDelta = false;
        m_impl->filteredDx = 0.0;
        m_impl->filteredDy = 0.0;
    }
    // Tell the callback to skip one delta, absorbing click displacement
    m_impl->resetRequested = true;
}

bool MacRawTrackpad::isActive() const
{
    return m_impl->active;
}

void MacRawTrackpad::setScaleFactor(double scale)
{
    m_impl->scaleFactor = scale;
}

#endif // __APPLE__

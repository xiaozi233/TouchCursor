#include "mod/TouchBridge.h"

#include "mc/deps/input/Mouse.h"
#include "mc/deps/input/MouseAction.h"
#include "mc/deps/input/MouseDevice.h"
#include "mc/deps/input/Multitouch.h"

#include <windows.h>

#include <algorithm>

using namespace touch_cursor::detail;

namespace touch_cursor {

namespace {

struct FlagGuard {
    std::atomic_flag& flag;
    ~FlagGuard() { flag.clear(std::memory_order_release); }
};

struct InjectionScope {
    std::atomic_bool& flag;
    bool              previous;
    explicit InjectionScope(std::atomic_bool& f) : flag(f), previous(f.exchange(true, std::memory_order_acq_rel)) {}
    ~InjectionScope() { flag.store(previous, std::memory_order_release); }
    InjectionScope(InjectionScope const&)            = delete;
    InjectionScope& operator=(InjectionScope const&) = delete;
};

} // namespace

void TouchBridge::request(bool on) {
    if (on) {
        mRequested.store(true, std::memory_order_release);
        return;
    }
    mRequested.store(false, std::memory_order_release);
    if (mEffective.load(std::memory_order_acquire)) {
        mCleanupPending.store(true, std::memory_order_release);
    } else {
        mReason.store(TouchModeReason::Disabled, std::memory_order_release);
    }
}

void TouchBridge::toggle() { request(!mRequested.load(std::memory_order_acquire)); }

void TouchBridge::resetLocalState() {
    mRequested.store(false, std::memory_order_release);
    mEffective.store(false, std::memory_order_release);
    mCleanupPending.store(false, std::memory_order_release);
    mTransitionPending.store(false, std::memory_order_release);
    mUserPointerDown.store(false, std::memory_order_release);
    mAnchorDown.store(false, std::memory_order_release);
    mOverflow.store(false, std::memory_order_release);
    mReason.store(TouchModeReason::Disabled, std::memory_order_release);
    mPhysicalEvents.reset();
    mPollGen              = 0;
    mPollWasDown          = false;
    mPollHasPosition      = false;
    mPollLastX            = 0;
    mPollLastY            = 0;
    mConsumerGen          = 0;
    mHasDelayedUp         = false;
    mUserHeartbeatPending = false;
    mUserDownTimeMs       = 0;
    bumpGeneration();
}

void TouchBridge::bumpGeneration() { mGeneration.fetch_add(1, std::memory_order_acq_rel); }

bool TouchBridge::tryBeginTransition() {
    bool expected = false;
    return mTransitionPending.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
}

bool TouchBridge::onMouseFeed(void const* self, bool injectingInput) {
    // Pass physical touchscreens (Multitouch::_pointers) and our own internal
    // feeds straight through; only swallow real Mouse::_instance() while active
    // so MouseMapper does not steal InputMode back to Mouse.
    if (self != &Mouse::_instance()) return false;
    if (!mEffective.load(std::memory_order_acquire)) return false;
    return !injectingInput;
}

void TouchBridge::queuePhysical(TouchPointerEvent const& event) {
    if (!mPhysicalEvents.push(event)) mOverflow.store(true, std::memory_order_release);
}

void TouchBridge::pollMouse() {
    if (!mEffective.load(std::memory_order_acquire)) return;
    HWND const window = GetForegroundWindow();
    if (!window) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid != GetCurrentProcessId()) return;
    POINT cursor{};
    if (!GetCursorPos(&cursor) || !ScreenToClient(window, &cursor)) return;
    auto const x    = static_cast<std::int16_t>(std::clamp<LONG>(cursor.x, -32768L, 32767L));
    auto const y    = static_cast<std::int16_t>(std::clamp<LONG>(cursor.y, -32768L, 32767L));
    bool const down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;

    auto const gen = mGeneration.load(std::memory_order_acquire);
    if (mPollGen != gen) {
        // Mirror physical LMB state on the first frame of a new session so an
        // already-held button during toggle does not fire a spurious tap.
        mPollGen         = gen;
        mPollWasDown     = down;
        mPollHasPosition = true;
        mPollLastX       = x;
        mPollLastY       = y;
        mLastX.store(x, std::memory_order_relaxed);
        mLastY.store(y, std::memory_order_relaxed);
        return;
    }

    bool const moved = !mPollHasPosition || x != mPollLastX || y != mPollLastY;
    mPollLastX       = x;
    mPollLastY       = y;
    mLastX.store(x, std::memory_order_relaxed);
    mLastY.store(y, std::memory_order_relaxed);

    TouchPointerEvent event;
    event.x          = x;
    event.y          = y;
    event.pointerId  = kTouchModeUserSlot;
    event.generation = static_cast<std::uint32_t>(gen);
    if (down && !mPollWasDown) {
        event.action = TouchPointerAction::Down;
        queuePhysical(event);
    } else if (!down && mPollWasDown) {
        event.action = TouchPointerAction::Up;
        queuePhysical(event);
    } else if (down && moved) {
        event.action = TouchPointerAction::Move;
        queuePhysical(event);
    }
    mPollWasDown     = down;
    mPollHasPosition = true;
}

bool TouchBridge::applyPointer(std::uint8_t slot, TouchPointerAction action, std::int16_t x, std::int16_t y) {
    if (slot >= kTouchModePointerSlots) return false;
    char const        mouseAction = action == TouchPointerAction::Move ? 0 : 1;
    signed char const data        = action == TouchPointerAction::Down ? 1 : 0;
    try {
        MouseAction record{};
        record.x                      = x;
        record.y                      = y;
        record.dx                     = 0;
        record.dy                     = 0;
        record.action                 = mouseAction;
        record.data                   = data;
        record.pointerId              = slot;
        record.forceMotionlessPointer = false;
        Multitouch::_inputs().push_back(record);
        auto&          device = Multitouch::_pointers()[slot];
        InjectionScope injecting(mInjecting);
        device.feed(mouseAction, data, x, y, 0, 0, false);
    } catch (...) {
        return false;
    }

    if (action == TouchPointerAction::Down) {
        Multitouch::_wasPressed()[slot]           = true;
        Multitouch::_wasPressedThisUpdate()[slot] = true;
        Multitouch::_wasEdgeTouch()[slot]         = false;
    } else if (action == TouchPointerAction::Up) {
        Multitouch::_wasReleased()[slot]           = true;
        Multitouch::_wasReleasedThisUpdate()[slot] = true;
    }
    return true;
}

bool TouchBridge::start(std::uint64_t expectedGeneration) {
    if (expectedGeneration != mGeneration.load(std::memory_order_acquire)) return false;
    if (mEffective.load(std::memory_order_acquire)) return true;
    try {
        auto& global = Multitouch::_inputs();
        global.clear();
        global.reserve(64);
        for (std::uint8_t slot : {kTouchModeUserSlot, kTouchModeAnchorSlot}) {
            auto& device = Multitouch::_pointers()[slot];
            device._inputs.get().clear();
            device._inputs.get().reserve(64);
            device._index = -1;
            std::fill_n(device._buttonStates, std::size(device._buttonStates), 0);
            Multitouch::_wasEdgeTouch()[slot]          = false;
            Multitouch::_wasPressed()[slot]            = false;
            Multitouch::_wasPressedThisUpdate()[slot]  = false;
            Multitouch::_wasReleased()[slot]           = false;
            Multitouch::_wasReleasedThisUpdate()[slot] = false;
        }
    } catch (...) {
        mReason.store(TouchModeReason::InjectionFailed, std::memory_order_release);
        mRequested.store(false, std::memory_order_release);
        return false;
    }
    if (!applyPointer(kTouchModeAnchorSlot, TouchPointerAction::Down, kTouchModeAnchorX, kTouchModeAnchorY)) {
        stop();
        mReason.store(TouchModeReason::InjectionFailed, std::memory_order_release);
        mRequested.store(false, std::memory_order_release);
        return false;
    }
    mAnchorDown.store(true, std::memory_order_release);
    mEffective.store(true, std::memory_order_release);
    mCleanupPending.store(false, std::memory_order_release);
    return true;
}

void TouchBridge::finishActivation() {
    if (mAnchorDown.exchange(false, std::memory_order_acq_rel)) {
        applyPointer(kTouchModeAnchorSlot, TouchPointerAction::Up, kTouchModeAnchorX, kTouchModeAnchorY);
    }
}

bool TouchBridge::releasePointers() {
    mEffective.store(false, std::memory_order_release);
    bumpGeneration();
    bool emittedUp = false;
    if (mUserPointerDown.exchange(false, std::memory_order_acq_rel)) {
        emittedUp = applyPointer(
                        kTouchModeUserSlot,
                        TouchPointerAction::Up,
                        static_cast<std::int16_t>(mLastX.load(std::memory_order_relaxed)),
                        static_cast<std::int16_t>(mLastY.load(std::memory_order_relaxed))
                    )
                 || emittedUp;
    }
    if (mAnchorDown.exchange(false, std::memory_order_acq_rel)) {
        emittedUp = applyPointer(kTouchModeAnchorSlot, TouchPointerAction::Up, kTouchModeAnchorX, kTouchModeAnchorY)
                 || emittedUp;
    }
    return emittedUp;
}

void TouchBridge::finishStop() {
    Multitouch::reset();
    for (std::uint8_t slot = 0; slot < kTouchModePointerSlots; ++slot) {
        Multitouch::_wasEdgeTouch()[slot]          = false;
        Multitouch::_wasPressedThisUpdate()[slot]  = false;
        Multitouch::_wasReleasedThisUpdate()[slot] = false;
    }
    mEffective.store(false, std::memory_order_release);
    mCleanupPending.store(false, std::memory_order_release);
    mOverflow.store(false, std::memory_order_release);
}

void TouchBridge::stop() {
    releasePointers();
    finishStop();
}

bool TouchBridge::onFrame(std::uint64_t nowMs) {
    if (!mEffective.load(std::memory_order_acquire)) return false;
    if (mInFrame.test_and_set(std::memory_order_acquire)) return false;
    FlagGuard inFrameGuard{mInFrame};

    auto const          gen    = mGeneration.load(std::memory_order_acquire);
    std::uint32_t const genTag = static_cast<std::uint32_t>(gen);
    std::uint32_t const holdMs = mMinTapHoldMs.load(std::memory_order_relaxed);
    if (mConsumerGen != gen) {
        mConsumerGen          = gen;
        mHasDelayedUp         = false;
        mUserHeartbeatPending = false;
        mUserDownTimeMs       = 0;
    }

    bool changed = false;
    auto apply   = [&](TouchPointerEvent const& event) {
        std::uint8_t const slot = event.pointerId < kTouchModePointerSlots ? event.pointerId : kTouchModeUserSlot;
        if (!applyPointer(slot, event.action, event.x, event.y)) return false;
        if (event.action == TouchPointerAction::Down) {
            mUserPointerDown.store(true, std::memory_order_release);
            mUserHeartbeatPending = true;
            mUserDownTimeMs       = nowMs;
        } else if (event.action == TouchPointerAction::Up) {
            mUserPointerDown.store(false, std::memory_order_release);
            mUserHeartbeatPending = false;
        }
        changed = true;
        return true;
    };

    auto abortOnFail = [&] {
        mRequested.store(false, std::memory_order_release);
        mReason.store(TouchModeReason::InjectionFailed, std::memory_order_release);
        stop();
    };

    if (mHasDelayedUp) {
        if (nowMs >= mUserDownTimeMs && nowMs - mUserDownTimeMs < holdMs) return changed;
        if (!apply(mDelayedUp)) {
            abortOnFail();
            return changed;
        }
        mHasDelayedUp = false;
    }
    if (mOverflow.exchange(false, std::memory_order_acq_rel)) {
        mHasDelayedUp         = false;
        mUserHeartbeatPending = false;
        if (mUserPointerDown.exchange(false, std::memory_order_acq_rel)) {
            TouchPointerEvent up;
            up.x          = static_cast<std::int16_t>(mLastX.load(std::memory_order_relaxed));
            up.y          = static_cast<std::int16_t>(mLastY.load(std::memory_order_relaxed));
            up.action     = TouchPointerAction::Up;
            up.pointerId  = kTouchModeUserSlot;
            up.generation = genTag;
            if (!apply(up)) {
                abortOnFail();
                return changed;
            }
        }
        mPhysicalEvents.clear();
    }

    auto popNext = [&](TouchPointerEvent& out) {
        while (mPhysicalEvents.pop(out)) {
            if (out.generation == genTag) return true;
        }
        return false;
    };

    TouchPointerEvent event;
    bool              appliedDown = false;
    while (popNext(event)) {
        if (event.action == TouchPointerAction::Up && mUserPointerDown.load(std::memory_order_acquire)
            && nowMs >= mUserDownTimeMs && nowMs - mUserDownTimeMs < holdMs) {
            mDelayedUp    = event;
            mHasDelayedUp = true;
            break;
        }
        if (!apply(event)) {
            abortOnFail();
            return changed;
        }
        if (event.action == TouchPointerAction::Down) appliedDown = true;
        if (event.action != TouchPointerAction::Move) break; // Keep taps visible for one input frame.
    }
    if (!appliedDown && mUserHeartbeatPending && mUserPointerDown.load(std::memory_order_acquire)) {
        mUserHeartbeatPending = false;
        TouchPointerEvent move;
        move.x          = static_cast<std::int16_t>(mLastX.load(std::memory_order_relaxed));
        move.y          = static_cast<std::int16_t>(mLastY.load(std::memory_order_relaxed));
        move.action     = TouchPointerAction::Move;
        move.pointerId  = kTouchModeUserSlot;
        move.generation = genTag;
        if (!apply(move)) {
            abortOnFail();
            return changed;
        }
    }
    return changed;
}

} // namespace touch_cursor

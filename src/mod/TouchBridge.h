#pragma once

#include "mod/TouchModeModel.h"

#include <atomic>
#include <cstdint>

namespace touch_cursor {

class TouchBridge {
public:
    explicit TouchBridge(std::atomic_bool& injecting) : mInjecting(injecting) {}

    void setMinTapHoldMs(std::uint32_t ms) { mMinTapHoldMs.store(ms, std::memory_order_relaxed); }

    void request(bool on);
    void toggle();
    void resetLocalState();
    void bumpGeneration();
    void setReason(detail::TouchModeReason reason) { mReason.store(reason, std::memory_order_release); }
    void setPhase(detail::TouchModePhase phase) { mPhase.store(phase, std::memory_order_release); }

    bool start();
    void pollMouse();
    // Phase 1 of stop: bump generation, move to ExitingPointers, and synthesize
    // UP if a pointer is held. Returns true if an UP was emitted and should be
    // flushed into MinecraftInputHandler::tick before finishStop().
    bool releasePointers();
    // Phase 2 of stop: reset Multitouch globals and set phase to Inactive.
    void finishStop();
    void stop();
    bool onFrame(std::uint64_t nowMs);

    bool                    requested() const { return mRequested.load(std::memory_order_acquire); }
    detail::TouchModePhase  phase() const { return mPhase.load(std::memory_order_acquire); }
    bool                    effective() const { return phase() == detail::TouchModePhase::Active; }
    detail::TouchModeReason reason() const { return mReason.load(std::memory_order_acquire); }
    std::uint64_t           generation() const { return mGeneration.load(std::memory_order_acquire); }
    int                     lastX() const { return mLastX.load(std::memory_order_relaxed); }
    int                     lastY() const { return mLastY.load(std::memory_order_relaxed); }

private:
    bool applyPointer(std::uint8_t slot, detail::TouchPointerAction action, std::int16_t x, std::int16_t y);
    void queuePhysical(detail::TouchPointerEvent const& event);

    std::atomic_bool&                    mInjecting;
    std::atomic_bool                     mRequested{false};
    std::atomic<detail::TouchModePhase>  mPhase{detail::TouchModePhase::Inactive};
    std::atomic_bool                     mUserPointerDown{false};
    std::atomic_bool                     mOverflow{false};
    std::atomic<detail::TouchModeReason> mReason{detail::TouchModeReason::Disabled};
    std::atomic<std::uint64_t>           mGeneration{1};
    std::atomic<std::uint32_t>           mMinTapHoldMs{detail::kDefaultMinTapHoldMs};
    std::atomic<int>                     mLastX{0}, mLastY{0};
    std::atomic_flag                     mInFrame = ATOMIC_FLAG_INIT;

    // Strictly single-producer (UI render thread pollMouse) / single-consumer
    // (client input thread onFrame) fixed-capacity ring.
    detail::TouchPointerRing<> mPhysicalEvents;

    // Producer-local state owned strictly by pollMouse().
    std::uint64_t mPollGen         = 0;
    bool          mPollWasDown     = false;
    bool          mPollHasPosition = false;
    std::int16_t  mPollLastX       = 0;
    std::int16_t  mPollLastY       = 0;

    // Consumer-local state owned strictly by onFrame().
    std::uint64_t             mConsumerGen = 0;
    detail::TouchPointerEvent mDelayedUp{};
    bool                      mHasDelayedUp         = false;
    bool                      mUserHeartbeatPending = false;
    std::uint64_t             mUserDownTimeMs       = 0;
};

} // namespace touch_cursor

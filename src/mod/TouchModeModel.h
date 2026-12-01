#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace touch_cursor::detail {

enum class TouchModeReason : std::uint8_t {
    None,
    Disabled,
    NotRunning,
    NotInWorld,
    Background,
    UiScreen,
    HotbarOnlyTouch,
    InjectionFailed,
};

inline char const* touchModeReasonName(TouchModeReason reason) {
    constexpr char const* names[] = {
        "none",
        "disabled",
        "not_running",
        "not_in_world",
        "background",
        "ui_screen",
        "hotbar_only_touch",
        "injection_failed",
    };
    auto const index = static_cast<unsigned>(reason);
    return index < std::size(names) ? names[index] : "unknown";
}

struct TouchModeGate {
    bool desired         = false;
    bool running         = false;
    bool inWorld         = false;
    bool foreground      = false;
    bool uiScreen        = false;
    bool hotbarOnlyTouch = false;
};

constexpr TouchModeReason evaluateTouchMode(TouchModeGate const& gate) {
    if (!gate.desired) return TouchModeReason::Disabled;
    if (!gate.running) return TouchModeReason::NotRunning;
    if (!gate.inWorld) return TouchModeReason::NotInWorld;
    if (!gate.foreground) return TouchModeReason::Background;
    if (gate.uiScreen) return TouchModeReason::UiScreen;
    if (gate.hotbarOnlyTouch) return TouchModeReason::HotbarOnlyTouch;
    return TouchModeReason::None;
}

enum class TouchPointerAction : std::uint8_t { Move = 0, Down = 1, Up = 2 };

struct TouchPointerEvent {
    std::int16_t       x = 0, y = 0;
    TouchPointerAction action     = TouchPointerAction::Move;
    std::uint8_t       pointerId  = 0;
    std::uint32_t      generation = 0;
};

// Strictly single-producer / single-consumer fixed-capacity ring.
template <std::size_t Capacity = 256>
class TouchPointerRing {
    static_assert(Capacity > 1);

public:
    bool push(TouchPointerEvent event) {
        auto const tail = mTail.load(std::memory_order_acquire);
        auto const head = mHead.load(std::memory_order_relaxed);
        if (head - tail >= Capacity) return false;
        mEntries[head % Capacity] = event;
        mHead.store(head + 1, std::memory_order_release);
        return true;
    }

    bool pop(TouchPointerEvent& event) {
        auto const tail = mTail.load(std::memory_order_relaxed);
        if (tail == mHead.load(std::memory_order_acquire)) return false;
        event = mEntries[tail % Capacity];
        mTail.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer-only fast drain.
    void clear() { mTail.store(mHead.load(std::memory_order_acquire), std::memory_order_release); }

    // Single-threaded teardown only.
    void reset() {
        mHead.store(0, std::memory_order_release);
        mTail.store(0, std::memory_order_release);
    }

    std::size_t pending() const {
        return static_cast<std::size_t>(mHead.load(std::memory_order_acquire) - mTail.load(std::memory_order_acquire));
    }

private:
    std::array<TouchPointerEvent, Capacity> mEntries{};
    std::atomic<std::size_t>                mHead{0}, mTail{0};
};

constexpr std::int16_t  kTouchModeAnchorX       = 1;
constexpr std::int16_t  kTouchModeAnchorY       = 1;
constexpr std::uint8_t  kTouchModeUserSlot      = 0;
constexpr std::uint8_t  kTouchModeAnchorSlot    = 1;
constexpr std::uint8_t  kTouchModePointerSlots  = 12;
constexpr int           kDefaultHotkey          = 0x77; // VK_F8
constexpr std::uint32_t kDefaultMinTapHoldMs    = 80;
constexpr std::uint32_t kDefaultCursorRefreshMs = 250;

} // namespace touch_cursor::detail

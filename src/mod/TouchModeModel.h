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
    bool desired                = false;
    bool running                = false;
    bool inWorld                = false;
    bool foreground             = false;
    bool uiScreen               = false;
    bool hotbarOnlyTouch        = false;
    bool inControlCustomization = false;
};

constexpr TouchModeReason evaluateTouchMode(TouchModeGate const& gate) {
    bool const wantActive = gate.desired || gate.inControlCustomization;
    if (!wantActive) return TouchModeReason::Disabled;
    if (!gate.running) return TouchModeReason::NotRunning;
    if (!gate.inWorld) return TouchModeReason::NotInWorld;
    if (!gate.foreground) return TouchModeReason::Background;
    if (gate.uiScreen && !gate.inControlCustomization) return TouchModeReason::UiScreen;
    if (gate.hotbarOnlyTouch) return TouchModeReason::HotbarOnlyTouch;
    return TouchModeReason::None;
}

enum class TouchModePhase : std::uint8_t {
    Inactive,
    Active,
    ExitingPointers,
};

enum class TouchTickAction : std::uint8_t {
    None,
    Enter,
    ActivePump,
    ExitStep1Release,
    ExitImmediate,
};

enum class MouseFeedAction : std::uint8_t {
    Pass,
    ZeroDelta,
    Drop,
};

constexpr bool shouldSuppressMouseCaptureAndTurn(TouchModePhase phase, TouchModeGate const& gate) {
    if (!gate.running || !gate.inWorld || !gate.foreground || gate.hotbarOnlyTouch) {
        return false;
    }
    return gate.desired || gate.inControlCustomization || phase == TouchModePhase::Active;
}

constexpr bool shouldInterceptMouseAndCursor(TouchModePhase phase, TouchModeGate const& gate) {
    if (!shouldSuppressMouseCaptureAndTurn(phase, gate)) {
        return false;
    }
    return !gate.uiScreen || gate.inControlCustomization;
}

constexpr TouchTickAction planInputTick(TouchModePhase phase, TouchModeGate const& gate) {
    bool const shouldBeActive = (evaluateTouchMode(gate) == TouchModeReason::None);
    if (shouldBeActive) {
        switch (phase) {
        case TouchModePhase::Inactive:
            return TouchTickAction::Enter;
        case TouchModePhase::Active:
            return TouchTickAction::ActivePump;
        case TouchModePhase::ExitingPointers:
            return TouchTickAction::ExitImmediate;
        }
        return TouchTickAction::None;
    }
    switch (phase) {
    case TouchModePhase::Active:
        return TouchTickAction::ExitStep1Release;
    case TouchModePhase::ExitingPointers:
        return TouchTickAction::ExitImmediate;
    case TouchModePhase::Inactive:
        return TouchTickAction::None;
    }
    return TouchTickAction::None;
}

constexpr int kInputModeUndefined = 0;
constexpr int kInputModeMouse     = 1;
constexpr int kInputModeTouch     = 2;
constexpr int kInputModeGamePad   = 3;

constexpr bool isRestorableInputMode(int mode) { return mode == kInputModeMouse || mode == kInputModeGamePad; }

// Synthetic touch injection leaves InputHandler's current mode at Touch until a
// real mouse/gamepad event arrives. While touch mode is off that stale mode
// keeps the native touch HUD on screen, so report the saved pre-touch mode.
constexpr int reportRestoredInputMode(int savedMode, int realMode, bool requested) {
    if (requested || !isRestorableInputMode(savedMode)) return kInputModeUndefined;
    if (realMode != kInputModeTouch) return kInputModeUndefined;
    return savedMode;
}

// Make MouseMapper report activity once so InputHandler switches back to the
// saved mode through its own (event-publishing) transition path.
constexpr bool shouldForceMouseModeTransition(int savedMode, bool requested, bool running, bool inWorld) {
    return isRestorableInputMode(savedMode) && !requested && running && inWorld;
}

constexpr bool isSettingsInputModeScene(std::uint32_t sceneTypeBits, bool hudScene) {
    constexpr std::uint32_t kSettingsBit = 1u << 5;
    constexpr std::uint32_t kOreUiBit    = 1u << 12;
    constexpr std::uint32_t kPauseBit    = 1u << 15;
    constexpr std::uint32_t kHudBit      = 1u << 18;
    if (hudScene || (sceneTypeBits & kHudBit) != 0) return false;
    return (sceneTypeBits & (kSettingsBit | kOreUiBit | kPauseBit)) != 0;
}

constexpr float kDefaultTouchCircleScale = 1.0f;

constexpr int computeTouchCircleDpi(float screenWidth, float screenHeight, float scale = kDefaultTouchCircleScale) {
    if (screenWidth <= 0.0f || screenHeight <= 0.0f) return 0;
    float const clampedScale = scale < 0.5f ? 0.5f : (scale > 2.0f ? 2.0f : scale);
    float const minDim       = screenWidth < screenHeight ? screenWidth : screenHeight;
    float const targetDiamPx = minDim * 0.13f * clampedScale;
    int const   dpi          = static_cast<int>(targetDiamPx / 1.10225f + 0.5f);
    if (dpi < 32) return 32;
    if (dpi > 255) return 255;
    return dpi;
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

constexpr std::uint8_t  kTouchModeUserSlot      = 0;
constexpr std::uint8_t  kTouchModePointerSlots  = 12;
constexpr char const*   kToggleKeyName          = "toggle"; // -> key.TouchCursor.toggle
constexpr int           kDefaultHotkey          = 0x77;     // VK_F8
constexpr std::uint32_t kDefaultMinTapHoldMs    = 80;
constexpr std::uint32_t kDefaultCursorRefreshMs = 250;

} // namespace touch_cursor::detail

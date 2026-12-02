#include "mod/TouchModeModel.h"

#include <cassert>
#include <cstdlib>
#include <new>
#include <string_view>
#include <thread>

using namespace touch_cursor::detail;

std::atomic<unsigned> gAllocations{0};

void* operator new(std::size_t size) {
    ++gAllocations;
    if (auto p = std::malloc(size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

void testGates() {
    TouchModeGate gate;
    gate.desired = true;
    assert(evaluateTouchMode(gate) == TouchModeReason::NotRunning);
    gate.running = true;
    assert(evaluateTouchMode(gate) == TouchModeReason::NotInWorld);
    gate.inWorld = true;
    assert(evaluateTouchMode(gate) == TouchModeReason::Background);
    gate.foreground = true;
    gate.uiScreen   = true;
    assert(evaluateTouchMode(gate) == TouchModeReason::UiScreen);
    gate.uiScreen        = false;
    gate.hotbarOnlyTouch = true;
    assert(evaluateTouchMode(gate) == TouchModeReason::HotbarOnlyTouch);
    gate.hotbarOnlyTouch = false;
    assert(evaluateTouchMode(gate) == TouchModeReason::None);
    gate.desired = false;
    assert(evaluateTouchMode(gate) == TouchModeReason::Disabled);
    gate.inControlCustomization = true;
    assert(evaluateTouchMode(gate) == TouchModeReason::None);
    gate.uiScreen = true;
    assert(evaluateTouchMode(gate) == TouchModeReason::None);
    gate.hotbarOnlyTouch = true;
    assert(evaluateTouchMode(gate) == TouchModeReason::HotbarOnlyTouch);
    gate.hotbarOnlyTouch = false;
    gate.foreground      = false;
    assert(evaluateTouchMode(gate) == TouchModeReason::Background);
    gate.foreground = true;
    gate.inWorld    = false;
    assert(evaluateTouchMode(gate) == TouchModeReason::NotInWorld);
    gate.inWorld = true;
    gate.running = false;
    assert(evaluateTouchMode(gate) == TouchModeReason::NotRunning);
    assert(std::string_view(touchModeReasonName(TouchModeReason::UiScreen)) == "ui_screen");
}

void testRingOrderingAndZeroAlloc() {
    TouchPointerRing<4> ring;
    auto const          before = gAllocations.load();
    assert(ring.push({10, 20, TouchPointerAction::Down, kTouchModeUserSlot, 1}));
    assert(ring.push({11, 21, TouchPointerAction::Move, kTouchModeUserSlot, 1}));
    assert(ring.push({12, 22, TouchPointerAction::Move, kTouchModeUserSlot, 1}));
    assert(ring.push({13, 23, TouchPointerAction::Up, kTouchModeUserSlot, 1}));
    assert(ring.pending() == 4);
    assert(!ring.push({14, 24, TouchPointerAction::Move, kTouchModeUserSlot, 1}));

    TouchPointerEvent ev;
    assert(ring.pop(ev) && ev.action == TouchPointerAction::Down && ev.x == 10 && ev.generation == 1);
    assert(ring.pop(ev) && ev.action == TouchPointerAction::Move && ev.x == 11 && ev.y == 21);
    assert(ring.pop(ev) && ev.action == TouchPointerAction::Move && ev.x == 12 && ev.y == 22);
    assert(ring.pop(ev) && ev.action == TouchPointerAction::Up && ev.x == 13);
    assert(!ring.pop(ev));
    assert(gAllocations.load() == before);

    ring.reset();
    assert(ring.pending() == 0);
}

void testConcurrentSpsc() {
    TouchPointerRing<128> ring;
    constexpr unsigned    count = 100000;
    std::atomic_bool      done{false};
    unsigned              consumed = 0;
    std::thread           consumer([&] {
        TouchPointerEvent ev;
        while (!done.load(std::memory_order_acquire)) {
            if (ring.pop(ev)) ++consumed;
        }
        while (ring.pop(ev)) ++consumed;
    });
    for (unsigned i = 0; i < count; ++i) {
        TouchPointerEvent ev{static_cast<std::int16_t>(i), 0, TouchPointerAction::Down, kTouchModeUserSlot, 1};
        while (!ring.push(ev)) {}
    }
    done.store(true, std::memory_order_release);
    consumer.join();
    assert(consumed == count);
}

void testShouldInterceptMouseAndCursor() {
    TouchModeGate gate;
    gate.desired         = true;
    gate.running         = true;
    gate.inWorld         = true;
    gate.foreground      = true;
    gate.uiScreen        = false;
    gate.hotbarOnlyTouch = false;

    // UI open NEVER intercepts, even while active.
    gate.uiScreen = true;
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::ExitingPointers, gate));
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));

    // Closing UI immediately begins interception even before input tick activates Active.
    gate.uiScreen = false;
    assert(shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));
    assert(shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));

    // Background / HotbarOnly / NotRunning / NotInWorld never intercept.
    gate.foreground = false;
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));
    gate.foreground      = true;
    gate.hotbarOnlyTouch = true;
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));
    gate.hotbarOnlyTouch = false;
    gate.inWorld         = false;
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));
    gate.inWorld = true;
    gate.running = false;
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));

    // Disabling desired while still Active keeps intercepting until Exit stops it.
    gate.running = true;
    gate.desired = false;
    assert(shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::ExitingPointers, gate));
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));

    // Control customization activates interception even when desired is false and uiScreen is true.
    gate.desired                = false;
    gate.uiScreen               = true;
    gate.inControlCustomization = true;
    assert(shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));
    assert(shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));
    gate.inControlCustomization = false;
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));
}

void testShouldSuppressMouseCaptureAndTurn() {
    TouchModeGate gate;
    gate.desired         = true;
    gate.running         = true;
    gate.inWorld         = true;
    gate.foreground      = true;
    gate.uiScreen        = true;
    gate.hotbarOnlyTouch = false;

    // desired=true, uiScreen=true -> passes clicks (shouldInterceptMouseAndCursor == false)
    // yet suppresses cursor grab/hide and mouse camera deltas (shouldSuppressMouseCaptureAndTurn == true).
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));
    assert(shouldSuppressMouseCaptureAndTurn(TouchModePhase::Inactive, gate));
    assert(shouldSuppressMouseCaptureAndTurn(TouchModePhase::Active, gate));

    // desired=true, uiScreen=false -> both true.
    gate.uiScreen = false;
    assert(shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));
    assert(shouldSuppressMouseCaptureAndTurn(TouchModePhase::Inactive, gate));
    assert(shouldInterceptMouseAndCursor(TouchModePhase::Active, gate));
    assert(shouldSuppressMouseCaptureAndTurn(TouchModePhase::Active, gate));

    // desired=false, inControlCustomization=true, uiScreen=true -> both true.
    gate.desired                = false;
    gate.uiScreen               = true;
    gate.inControlCustomization = true;
    assert(shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));
    assert(shouldSuppressMouseCaptureAndTurn(TouchModePhase::Inactive, gate));

    // desired=false, inControlCustomization=false, phase=Inactive -> both false.
    gate.inControlCustomization = false;
    assert(!shouldInterceptMouseAndCursor(TouchModePhase::Inactive, gate));
    assert(!shouldSuppressMouseCaptureAndTurn(TouchModePhase::Inactive, gate));

    // desired=false, phase=Active -> suppress stays true until exit completes.
    assert(shouldSuppressMouseCaptureAndTurn(TouchModePhase::Active, gate));
    assert(!shouldSuppressMouseCaptureAndTurn(TouchModePhase::ExitingPointers, gate));
    assert(!shouldSuppressMouseCaptureAndTurn(TouchModePhase::Inactive, gate));

    // Any invalid environment gate disables suppression.
    gate.desired    = true;
    gate.foreground = false;
    assert(!shouldSuppressMouseCaptureAndTurn(TouchModePhase::Active, gate));
    gate.foreground      = true;
    gate.hotbarOnlyTouch = true;
    assert(!shouldSuppressMouseCaptureAndTurn(TouchModePhase::Active, gate));
    gate.hotbarOnlyTouch = false;
    gate.inWorld         = false;
    assert(!shouldSuppressMouseCaptureAndTurn(TouchModePhase::Active, gate));
    gate.inWorld = true;
    gate.running = false;
    assert(!shouldSuppressMouseCaptureAndTurn(TouchModePhase::Active, gate));
}

void testPlanInputTickAndRapidUiTransitions() {
    TouchModeGate gate;
    gate.desired         = true;
    gate.running         = true;
    gate.inWorld         = true;
    gate.foreground      = true;
    gate.uiScreen        = false;
    gate.hotbarOnlyTouch = false;

    // 1. Inactive + desired + HUD -> Enter.
    assert(planInputTick(TouchModePhase::Inactive, gate) == TouchTickAction::Enter);

    // 2. Active + HUD -> ActivePump.
    assert(planInputTick(TouchModePhase::Active, gate) == TouchTickAction::ActivePump);

    // 3. UI open -> ExitStep1Release.
    gate.uiScreen = true;
    assert(planInputTick(TouchModePhase::Active, gate) == TouchTickAction::ExitStep1Release);
    assert(planInputTick(TouchModePhase::ExitingPointers, gate) == TouchTickAction::ExitImmediate);
    assert(planInputTick(TouchModePhase::Inactive, gate) == TouchTickAction::None);

    // 4. Rapid UI close while ExitingPointers -> finishes cleanup first, then enters next tick (never dropped).
    gate.uiScreen = false;
    assert(planInputTick(TouchModePhase::ExitingPointers, gate) == TouchTickAction::ExitImmediate);
    assert(planInputTick(TouchModePhase::Inactive, gate) == TouchTickAction::Enter);

    // 5. Simulate rapid open/close oscillation sequence.
    TouchModePhase phase = TouchModePhase::Inactive;
    auto           step  = [&](bool uiOpen) {
        gate.uiScreen  = uiOpen;
        auto const act = planInputTick(phase, gate);
        switch (act) {
        case TouchTickAction::Enter:
            phase = TouchModePhase::Active;
            break;
        case TouchTickAction::ExitStep1Release:
            phase = TouchModePhase::ExitingPointers;
            break;
        case TouchTickAction::ExitImmediate:
            phase = TouchModePhase::Inactive;
            break;
        case TouchTickAction::ActivePump:
        case TouchTickAction::None:
            break;
        }
    };
    step(false); // HUD -> Active
    assert(phase == TouchModePhase::Active);
    step(true); // Pause open -> ExitingPointers
    assert(phase == TouchModePhase::ExitingPointers);
    step(false); // Rapid resume before ExitImmediate completed -> Inactive
    assert(phase == TouchModePhase::Inactive);
    step(false); // Next tick -> deterministically Active again
    assert(phase == TouchModePhase::Active);
    step(true);
    step(true);
    assert(phase == TouchModePhase::Inactive);

    // 6. Control customization lifecycle with desired == false (uiScreen true or false).
    gate.desired                = false;
    gate.uiScreen               = true;
    gate.inControlCustomization = true;
    assert(planInputTick(phase, gate) == TouchTickAction::Enter);
    phase = TouchModePhase::Active;
    assert(planInputTick(phase, gate) == TouchTickAction::ActivePump);
    gate.inControlCustomization = false;
    assert(planInputTick(phase, gate) == TouchTickAction::ExitStep1Release);
    phase = TouchModePhase::ExitingPointers;
    assert(planInputTick(phase, gate) == TouchTickAction::ExitImmediate);
    phase = TouchModePhase::Inactive;
    assert(planInputTick(phase, gate) == TouchTickAction::None);
}

void testComputeTouchCircleDpi() {
    assert(computeTouchCircleDpi(0.0f, 1080.0f) == 0);
    assert(computeTouchCircleDpi(1920.0f, 0.0f) == 0);

    int const dpi720  = computeTouchCircleDpi(1280.0f, 720.0f);
    int const dpi1080 = computeTouchCircleDpi(1920.0f, 1080.0f);
    int const dpi1440 = computeTouchCircleDpi(2560.0f, 1440.0f);
    int const dpi4k   = computeTouchCircleDpi(3840.0f, 2160.0f);

    assert(dpi720 >= 80 && dpi720 <= 90);
    assert(dpi1080 >= 120 && dpi1080 <= 135);
    assert(dpi1440 >= 165 && dpi1440 <= 175);
    assert(dpi4k == 255);
    assert(dpi720 < dpi1080 && dpi1080 < dpi1440 && dpi1440 < dpi4k);

    int const halfScale = computeTouchCircleDpi(1920.0f, 1080.0f, 0.5f);
    int const tooLow    = computeTouchCircleDpi(1920.0f, 1080.0f, 0.1f);
    assert(halfScale == tooLow && halfScale >= 60 && halfScale <= 68);

    int const doubleScale = computeTouchCircleDpi(1920.0f, 1080.0f, 2.0f);
    int const tooHigh     = computeTouchCircleDpi(1920.0f, 1080.0f, 5.0f);
    assert(doubleScale == tooHigh && doubleScale == 255);

    int const tiny = computeTouchCircleDpi(200.0f, 150.0f, 0.5f);
    assert(tiny == 32);
}

void testIsSettingsInputModeScene() {
    constexpr std::uint32_t kDefaultBit  = 1u << 0;
    constexpr std::uint32_t kSettingsBit = 1u << 5;
    constexpr std::uint32_t kOreUiBit    = 1u << 12;
    constexpr std::uint32_t kPauseBit    = 1u << 15;
    constexpr std::uint32_t kHudBit      = 1u << 18;

    assert(isSettingsInputModeScene(kSettingsBit, false));
    assert(isSettingsInputModeScene(kOreUiBit, false));
    assert(isSettingsInputModeScene(kPauseBit, false));
    assert(isSettingsInputModeScene(kSettingsBit | kOreUiBit, false));

    // HUD never reports Settings/Touch input mode.
    assert(!isSettingsInputModeScene(kHudBit, false));
    assert(!isSettingsInputModeScene(kOreUiBit | kHudBit, false));
    assert(!isSettingsInputModeScene(kSettingsBit, true));

    // Non-settings/default/none scenes return false.
    assert(!isSettingsInputModeScene(0u, false));
    assert(!isSettingsInputModeScene(kDefaultBit, false));
}

void testRestoredInputMode() {
    // While touch mode is requested, never override the reported mode.
    assert(reportRestoredInputMode(kInputModeMouse, kInputModeTouch, true) == kInputModeUndefined);
    assert(!shouldForceMouseModeTransition(kInputModeMouse, true, true, true));

    // Touch mode is off and InputHandler is still stuck at Touch: report the
    // pre-touch mode immediately.
    assert(reportRestoredInputMode(kInputModeMouse, kInputModeTouch, false) == kInputModeMouse);
    assert(reportRestoredInputMode(kInputModeGamePad, kInputModeTouch, false) == kInputModeGamePad);
    assert(shouldForceMouseModeTransition(kInputModeMouse, false, true, true));

    // Once the real mode left Touch (or was never Touch), stop overriding.
    assert(reportRestoredInputMode(kInputModeMouse, kInputModeMouse, false) == kInputModeUndefined);
    assert(reportRestoredInputMode(kInputModeMouse, kInputModeGamePad, false) == kInputModeUndefined);

    // Touch/Undefined saved modes are not restorable; they are ignored.
    assert(!isRestorableInputMode(kInputModeUndefined));
    assert(!isRestorableInputMode(kInputModeTouch));
    assert(reportRestoredInputMode(kInputModeTouch, kInputModeTouch, false) == kInputModeUndefined);
    assert(reportRestoredInputMode(kInputModeUndefined, kInputModeTouch, false) == kInputModeUndefined);
    assert(!shouldForceMouseModeTransition(kInputModeTouch, false, true, true));

    // Forcing the mode transition requires the mod to be running in a world.
    assert(!shouldForceMouseModeTransition(kInputModeMouse, false, false, true));
    assert(!shouldForceMouseModeTransition(kInputModeMouse, false, true, false));
}

int main() {
    testGates();
    testRingOrderingAndZeroAlloc();
    testConcurrentSpsc();
    testShouldInterceptMouseAndCursor();
    testShouldSuppressMouseCaptureAndTurn();
    testPlanInputTickAndRapidUiTransitions();
    testComputeTouchCircleDpi();
    testIsSettingsInputModeScene();
    testRestoredInputMode();
    return 0;
}

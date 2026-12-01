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

int main() {
    testGates();
    testRingOrderingAndZeroAlloc();
    testConcurrentSpsc();
    return 0;
}

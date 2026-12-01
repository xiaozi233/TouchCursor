#include "mod/TouchCursorMod.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/client/ClientExitLevelEvent.h"
#include "ll/api/event/client/ClientJoinLevelEvent.h"
#include "ll/api/event/render/UIRenderEvent.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/TargetedBedrock.h"
#include "ll/api/thread/GlobalThreadPauser.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/client/input/MinecraftInputHandler.h"
#include "mc/client/options/IOptionRegistry.h"
#include "mc/deps/application/AppPlatform.h"
#include "mc/deps/input/ControllerIDtoClientMap.h"
#include "mc/deps/input/Mouse.h"
#include "mc/deps/input/MouseAction.h"
#include "mc/deps/input/MouseDevice.h"
#include "mc/deps/input/win/HIDControllerGameCoreDesktop.h"

#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <string>

namespace touch_cursor {

namespace {

using detail::CallbackDomain;
using detail::CallbackLifecycle;
using detail::TouchModeGate;
using detail::TouchModeReason;

bool isFatalSehCode(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_STACK_OVERFLOW:
        return true;
    default:
        return false;
    }
}

template <class Fn>
__declspec(noinline) bool guardedCall(Fn const& fn) {
    __try {
        fn();
        return true;
    } __except (isFatalSehCode(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool isGameForeground() {
    HWND const foreground = GetForegroundWindow();
    if (!foreground) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(foreground, &pid);
    return pid == GetCurrentProcessId();
}

struct InjectionScope {
    std::atomic_bool& flag;
    bool              previous;
    explicit InjectionScope(std::atomic_bool& f) : flag(f), previous(f.exchange(true, std::memory_order_acq_rel)) {}
    ~InjectionScope() { flag.store(previous, std::memory_order_release); }
    InjectionScope(InjectionScope const&)            = delete;
    InjectionScope& operator=(InjectionScope const&) = delete;
};

// Keep the calling thread's Win32 ShowCursor display counter >= 0 without
// inflating it above its current non-negative value.
int ensureCursorVisibleAtZero(int(WINAPI* fn)(BOOL)) {
    auto call  = fn ? fn : &::ShowCursor;
    int  count = call(TRUE);
    if (count > 0) return call(FALSE);
    for (int i = 0; i < 16 && count < 0; ++i) {
        count = call(TRUE);
    }
    return count;
}

ll::memory::FuncPtr gClipCursorTarget = nullptr;
ll::memory::FuncPtr gOrigClipCursor   = nullptr;
ll::memory::FuncPtr gShowCursorTarget = nullptr;
ll::memory::FuncPtr gOrigShowCursor   = nullptr;
bool                gClipCursorHooked = false;
bool                gShowCursorHooked = false;
bool                gGrabMouseHooked  = false;

constexpr UINT kTouchCursorMessage = WM_APP + 0x4C51;

BOOL WINAPI detourClipCursor(RECT const* lpRect) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    auto                     orig    = reinterpret_cast<BOOL(WINAPI*)(RECT const*)>(gOrigClipCursor);
    bool const               blocked = lpRect != nullptr && scope.admitted() && !mod.allowCursorClip();
    if (scope.admitted()) mod.noteClipCursorThread(lpRect != nullptr);
    if (blocked) {
        if (orig) orig(nullptr);
        return TRUE;
    }
    return orig ? orig(lpRect) : TRUE;
}

int WINAPI detourShowCursor(BOOL show) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    auto                     orig   = reinterpret_cast<int(WINAPI*)(BOOL)>(gOrigShowCursor);
    bool const               forced = scope.admitted() && !show && !mod.allowCursorHide();
    if (scope.admitted()) mod.noteShowCursorThread(!show);
    if (forced) return orig ? ensureCursorVisibleAtZero(orig) : 0;
    return orig ? orig(show) : (show ? 0 : -1);
}

LRESULT CALLBACK touchCursorHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    if (scope.admitted() && nCode >= 0 && wParam == HC_ACTION) {
        auto* message = reinterpret_cast<MSG*>(lParam);
        if (message && message->message == kTouchCursorMessage) {
            ClipCursor(nullptr);
            ensureCursorVisibleAtZero(reinterpret_cast<int(WINAPI*)(BOOL)>(gOrigShowCursor));
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

bool stackOutsideModule(CONTEXT context, std::uintptr_t begin, std::uintptr_t end) noexcept {
    __try {
        for (unsigned n = 0; n < 512 && context.Rip; ++n) {
            if (context.Rip >= begin && context.Rip < end) return false;
            auto const oldSp = context.Rsp;
            DWORD64    image = 0;
            if (auto entry = RtlLookupFunctionEntry(context.Rip, &image, nullptr)) {
                PVOID   data  = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, context.Rip, entry, &context, &data, &frame, nullptr);
            } else {
                SIZE_T read = 0;
                if (!ReadProcessMemory(
                        GetCurrentProcess(),
                        reinterpret_cast<void*>(context.Rsp),
                        &context.Rip,
                        sizeof(context.Rip),
                        &read
                    )
                    || read != sizeof(context.Rip)) {
                    return true;
                }
                context.Rsp += sizeof(context.Rip);
            }
            if (context.Rsp <= oldSp) break;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool moduleBounds(std::uintptr_t& begin, std::uintptr_t& end) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&touchCursorHookProc),
            &module
        )
        || !module) {
        return false;
    }
    auto const* dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(module);
    auto const* nt =
        reinterpret_cast<IMAGE_NT_HEADERS const*>(reinterpret_cast<std::uint8_t const*>(module) + dos->e_lfanew);
    begin = reinterpret_cast<std::uintptr_t>(module);
    end   = begin + nt->OptionalHeader.SizeOfImage;
    return end > begin;
}

bool callbackReturnsComplete(bool entryFence) {
    std::uintptr_t begin = 0, end = 0;
    if (!moduleBounds(begin, end)) return false;
    DWORD const  pid      = GetCurrentProcessId();
    DWORD const  selfTid  = GetCurrentThreadId();
    HANDLE const snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    bool ok      = true;
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == selfTid) continue;
            HANDLE thread = OpenThread(
                THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                FALSE,
                entry.th32ThreadID
            );
            if (!thread) {
                ok = GetLastError() == ERROR_INVALID_PARAMETER;
                if (!ok) break;
                continue;
            }
            auto const suspendCount = SuspendThread(thread);
            if (suspendCount == static_cast<DWORD>(-1)) {
                DWORD exitCode = STILL_ACTIVE;
                ok             = GetExitCodeThread(thread, &exitCode) && exitCode != STILL_ACTIVE;
            } else {
                CONTEXT context{};
                context.ContextFlags = CONTEXT_FULL;
                ok                   = GetThreadContext(thread, &context);
                if (ok) {
                    ok = entryFence ? suspendCount > 0 && !(context.Rip >= begin && context.Rip < end)
                                    : stackOutsideModule(context, begin, end);
                }
                if (ResumeThread(thread) == static_cast<DWORD>(-1)) ok = false;
            }
            CloseHandle(thread);
            if (!ok) break;
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return ok;
}

} // namespace

LL_TYPE_INSTANCE_HOOK(
    KeyDownHook,
    ll::memory::HookPriority::Normal,
    HIDControllerGameCoreDesktop,
    &HIDControllerGameCoreDesktop::$onKeyDown,
    void,
    int                                                 keyCode,
    Bedrock::Input::KeyboardEventProcessor::InputOrigin inputOrigin
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Key);
    if (scope.admitted()
        && mod.handleHotkey(
            keyCode,
            true,
            inputOrigin == Bedrock::Input::KeyboardEventProcessor::InputOrigin::Hardware
        )) {
        return;
    }
    origin(keyCode, inputOrigin);
};

LL_TYPE_INSTANCE_HOOK(
    KeyUpHook,
    ll::memory::HookPriority::Normal,
    HIDControllerGameCoreDesktop,
    &HIDControllerGameCoreDesktop::$onKeyUp,
    void,
    int keyCode
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Key);
    if (scope.admitted()) mod.handleHotkey(keyCode, false, false);
    origin(keyCode);
};

LL_TYPE_INSTANCE_HOOK(
    MouseFeedHook,
    ll::memory::HookPriority::Normal,
    MouseDevice,
    &MouseDevice::feed,
    void,
    char  actionButtonId,
    schar buttonData,
    short x,
    short y,
    short dx,
    short dy,
    bool  forceMotionlessPointer
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Mouse);
    if (scope.admitted() && mod.handleMouseFeed(this)) {
        return;
    }
    origin(actionButtonId, buttonData, x, y, dx, dy, forceMotionlessPointer);
};

LL_TYPE_INSTANCE_HOOK(
    InputTickHook,
    ll::memory::HookPriority::Normal,
    MinecraftInputHandler,
    static_cast<void (MinecraftInputHandler::*)(
        IMinecraftGame&,
        Bedrock::NotNullNonOwnerPtr<IClientInstance> const&,
        Bedrock::NotNullNonOwnerPtr<ControllerIDtoClientMap> const&,
        bool
    )>(&MinecraftInputHandler::tick),
    void,
    IMinecraftGame&                                             mcGame,
    Bedrock::NotNullNonOwnerPtr<IClientInstance> const&         primaryClient,
    Bedrock::NotNullNonOwnerPtr<ControllerIDtoClientMap> const& map,
    bool                                                        allowMultipleClients
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Tick);
    if (scope.admitted()) mod.beforeInputHandlerTick();
    origin(mcGame, primaryClient, map, allowMultipleClients);
};

LL_TYPE_INSTANCE_HOOK(
    GrabMouseHook,
    ll::memory::HookPriority::Normal,
    ClientInstance,
    &ClientInstance::$grabMouse,
    void
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    if (scope.admitted() && !mod.allowCursorClip()) {
        ClipCursor(nullptr);
        return;
    }
    origin();
};

LL_TYPE_INSTANCE_HOOK(
    FocusLostHook,
    ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::$onAppFocusLost,
    void
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Focus);
    if (scope.admitted()) mod.onAppFocusLost();
    origin();
};

TouchCursorMod& TouchCursorMod::getInstance() {
    static TouchCursorMod instance;
    return instance;
}

bool TouchCursorMod::load() {
    mConfig = loadOrCreateConfig(getSelf().getConfigDir() / "config.json");
    mBridge.setMinTapHoldMs(mConfig.minTapHoldMs);
    getSelf().getLogger().info(
        "TouchCursor loaded (hotkey=0x{:02X}, min_tap_hold_ms={}ms)",
        mConfig.hotkey,
        mConfig.minTapHoldMs
    );
    return true;
}

bool TouchCursorMod::enable() {
    mCallbacks.reopen();
    if (mRunning.exchange(true, std::memory_order_acq_rel)) return true;

    auto cleanupOnError = [&](char const* msg) {
        getSelf().getLogger().error("TouchCursor enable failed: {}", msg);
        mRunning.store(false, std::memory_order_release);
        attachListeners(false);
        mBeforeUiListener.reset();
        mAfterUiListener.reset();
        mJoinListener.reset();
        mExitListener.reset();
        releaseFreeCursorHook();
        stopAllHooks();
    };

    try {
        bool const keyOk    = setKeyHooks(true);
        bool const mouseOk  = setMouseHook(true);
        bool const inputOk  = setInputTickHook(true);
        bool const cursorOk = setCursorHooks(true);
        bool const focusOk  = setFocusHook(true);
        if (!(keyOk && mouseOk && inputOk && cursorOk && focusOk)) {
            cleanupOnError("hook installation failed");
            return false;
        }

        // Detect already-in-world state if enabled via hot-reload inside a world.
        bool alreadyInWorld = false;
        guardedCall([&] {
            if (auto client = ll::service::getClientInstance()) {
                alreadyInWorld = client->getLocalPlayer() != nullptr;
            }
        });
        mInWorld.store(alreadyInWorld, std::memory_order_release);

        auto& bus         = ll::event::EventBus::getInstance();
        mBeforeUiListener = bus.emplaceListener<ll::event::BeforeUIRenderEvent>([this](auto&) {
            CallbackLifecycle::Scope scope(mCallbacks, CallbackDomain::Event);
            if (scope.admitted()) onBeforeUiRender();
        });
        mAfterUiListener  = bus.emplaceListener<ll::event::AfterUIRenderEvent>([this](auto&) {
            CallbackLifecycle::Scope scope(mCallbacks, CallbackDomain::Event);
            if (scope.admitted()) onAfterUiRender();
        });
        mJoinListener     = bus.emplaceListener<ll::event::client::ClientJoinLevelEvent>([this](auto&) {
            CallbackLifecycle::Scope scope(mCallbacks, CallbackDomain::Event);
            if (scope.admitted()) mInWorld.store(true, std::memory_order_release);
        });
        mExitListener     = bus.emplaceListener<ll::event::client::ClientExitLevelEvent>([this](auto&) {
            CallbackLifecycle::Scope scope(mCallbacks, CallbackDomain::Event);
            if (!scope.admitted()) return;
            mInWorld.store(false, std::memory_order_release);
            requestOff();
        });
        return true;
    } catch (std::exception const& e) {
        cleanupOnError(e.what());
        return false;
    } catch (...) {
        cleanupOnError("unknown exception");
        return false;
    }
}

bool TouchCursorMod::disable() {
    std::unique_lock lock(mDisableMutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    if (!mRunning.load(std::memory_order_acquire)) return mCallbacks.closed() && mCallbacks.idle();

    bool const wasRequested = mBridge.requested();
    if (wasRequested || mBridge.effective() || mBridge.cleanupPending() || mBridge.transitionPending()) {
        mBridge.request(false);
        if (mBridge.effective() || mBridge.cleanupPending()) {
            queueTransition(false);
        }
        if (!CallbackLifecycle::insideCallback()) {
            auto const deadline = GetTickCount64() + 500;
            while ((mBridge.effective() || mBridge.cleanupPending() || mBridge.transitionPending())
                   && GetTickCount64() < deadline) {
                Sleep(5);
            }
        }
        if (mBridge.effective() || mBridge.cleanupPending() || mBridge.transitionPending()) {
            if (wasRequested) mBridge.request(true);
            return false;
        }
    }

    if (!drainCallbacks()) {
        if (wasRequested) mBridge.request(true);
        return false;
    }

    mRunning.store(false, std::memory_order_release);
    mBridge.resetLocalState();
    releaseFreeCursorHook();
    mHotkeyDown.store(false, std::memory_order_release);
    mBeforeUiListener.reset();
    mAfterUiListener.reset();
    mJoinListener.reset();
    mExitListener.reset();
    return true;
}

bool TouchCursorMod::allowCursorClip() const {
    if (!mRunning.load(std::memory_order_acquire)) return true;
    return !mBridge.effective();
}

bool TouchCursorMod::allowCursorHide() const {
    if (!mRunning.load(std::memory_order_acquire)) return true;
    return !mBridge.effective();
}

bool TouchCursorMod::handleHotkey(int keyCode, bool down, bool hardwareOrigin) {
    if (keyCode != mConfig.hotkey) return false;
    if (!down) {
        mHotkeyDown.store(false, std::memory_order_release);
        return false;
    }
    if (!hardwareOrigin || !mRunning.load(std::memory_order_acquire) || !mInWorld.load(std::memory_order_acquire)) {
        return false;
    }
    if (mHotkeyDown.exchange(true, std::memory_order_acq_rel)) return true;
    bool const enabling = !mBridge.requested();
    if (enabling && mHotbarOnlyTouch.load(std::memory_order_acquire)) {
        if (!mLoggedHotbarOnlyHint.exchange(true, std::memory_order_relaxed)) {
            getSelf().getLogger().warn(
                "TouchCursor: full touch controls require ctrl_hotbarOnlyTouch=0 in Minecraft touch settings"
            );
        }
        return true;
    }
    mLoggedHotbarOnlyHint.store(false, std::memory_order_relaxed);
    mBridge.toggle();
    return true;
}

bool TouchCursorMod::handleMouseFeed(void const* self) {
    return mBridge.onMouseFeed(self, mInjecting.load(std::memory_order_acquire));
}

void TouchCursorMod::beforeInputHandlerTick() {
    if (mBridge.effective()) mBridge.onFrame(GetTickCount64());
}

void TouchCursorMod::onAppFocusLost() {
    mHotkeyDown.store(false, std::memory_order_release);
    if (mBridge.effective()) ClipCursor(nullptr);
    if (mBridge.effective() || mBridge.cleanupPending()) queueTransition(false);
}

void TouchCursorMod::noteClipCursorThread(bool nonNull) {
    if (nonNull) mClipCursorThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

void TouchCursorMod::noteShowCursorThread(bool hide) {
    if (hide) mHideCursorThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

void TouchCursorMod::requestOff() {
    mBridge.request(false);
    mHotkeyDown.store(false, std::memory_order_release);
    if (mBridge.effective() || mBridge.cleanupPending()) queueTransition(false);
    else releaseFreeCursorHook();
}

TouchModeGate TouchCursorMod::buildGate() const {
    TouchModeGate gate;
    gate.desired         = mBridge.requested();
    gate.running         = mRunning.load(std::memory_order_acquire);
    gate.inWorld         = mInWorld.load(std::memory_order_acquire);
    gate.foreground      = isGameForeground();
    gate.uiScreen        = mUiScreenOpen.load(std::memory_order_acquire);
    gate.hotbarOnlyTouch = mHotbarOnlyTouch.load(std::memory_order_acquire);
    return gate;
}

void TouchCursorMod::onBeforeUiRender() {
    if (!mRunning.load(std::memory_order_acquire)) return;
    guardedCall([&] {
        auto client = ll::service::getClientInstance();
        if (!client) return;
        mHotbarOnlyTouch.store(client->getOptions().isHotbarOnlyTouch(), std::memory_order_release);
        // currentScreenShouldStealMouse() is true on hud_screen and false on pause/inventory/chat screens.
        mUiScreenOpen.store(!client->currentScreenShouldStealMouse(), std::memory_order_release);
    });

    TouchModeGate const   gate   = buildGate();
    TouchModeReason const reason = evaluateTouchMode(gate);
    mBridge.setReason(reason);
    if (reason == TouchModeReason::None) {
        if (!mBridge.effective()) queueTransition(true);
    } else if (mBridge.effective() || mBridge.cleanupPending()) {
        queueTransition(false);
    }
    if (gate.foreground && mBridge.effective()) {
        mBridge.pollMouse();
        std::uint64_t const now  = GetTickCount64();
        std::uint64_t       next = mNextCursorRefreshMs.load(std::memory_order_relaxed);
        if ((next == 0 || now >= next)
            && mNextCursorRefreshMs
                   .compare_exchange_strong(next, now + mConfig.cursorRefreshMs, std::memory_order_relaxed)) {
            ensureFreeCursorOnWindowThread();
        }
    }
}

void TouchCursorMod::onAfterUiRender() {
    if (!mRunning.load(std::memory_order_acquire) || !mBridge.effective() || !isGameForeground()) return;
    std::uint64_t const now  = GetTickCount64();
    std::uint64_t       next = mNextCursorRefreshMs.load(std::memory_order_relaxed);
    if ((next == 0 || now >= next)
        && mNextCursorRefreshMs
               .compare_exchange_strong(next, now + mConfig.cursorRefreshMs, std::memory_order_relaxed)) {
        ensureFreeCursorOnWindowThread();
        ClipCursor(nullptr);
    }
}

bool TouchCursorMod::queueClientTask(std::function<void()> task, std::function<void(char const*)> onFailure) {
    auto tracked = detail::trackedCallback(
        mCallbacks,
        CallbackDomain::Client,
        [this, task = std::move(task), onFailure]() mutable {
            if (!mRunning.load(std::memory_order_acquire)) return;
            if (!guardedCall([&] { task(); })) {
                if (onFailure) guardedCall([&] { onFailure("client_task_seh"); });
            }
        }
    );
    if (!tracked) {
        if (onFailure) guardedCall([&] { onFailure("quiescing"); });
        return false;
    }
    decltype(ll::service::getAppPlatform()) platform;
    if (!guardedCall([&] { platform = ll::service::getAppPlatform(); }) || !platform) {
        if (onFailure) guardedCall([&] { onFailure("no_app_platform"); });
        return false;
    }
    std::function<void()> run = std::move(*tracked);
    if (guardedCall([&] { platform->queueForMainThread_DEPRECATED(run); })) {
        return true;
    }
    if (onFailure) guardedCall([&] { onFailure("queue_failed"); });
    return false;
}

void TouchCursorMod::queueTransition(bool activate) {
    if (!mRunning.load(std::memory_order_acquire) || mBridge.transitionPending()) return;
    if (activate) {
        if (mBridge.effective() || evaluateTouchMode(buildGate()) != TouchModeReason::None) return;
    } else if (!mBridge.effective() && !mBridge.cleanupPending()) {
        return;
    }
    if (!mBridge.tryBeginTransition()) return;
    auto const generation = mBridge.generation();
    try {
        queueClientTask(
            [this, activate, generation] { applyTransition(activate, generation); },
            [this, activate](char const* reason) {
                if (activate) {
                    mBridge.request(false);
                    mBridge.setReason(TouchModeReason::InjectionFailed);
                }
                mBridge.endTransition();
                if (reason) getSelf().getLogger().warn("TouchCursor transition failed: {}", reason);
            }
        );
    } catch (...) {
        mBridge.endTransition();
        if (activate) {
            mBridge.request(false);
            mBridge.setReason(TouchModeReason::InjectionFailed);
        }
    }
}

void TouchCursorMod::applyTransition(bool activate, std::uint64_t generation) {
    if (generation != mBridge.generation()) {
        mBridge.endTransition();
        return;
    }
    if (activate) {
        TouchModeReason const reason = evaluateTouchMode(buildGate());
        if (reason != TouchModeReason::None) {
            mBridge.setReason(reason);
            mBridge.endTransition();
            return;
        }
        auto client = ll::service::getClientInstance();
        if (client) guardedCall([&] { client->releaseMouse(); });
        ClipCursor(nullptr);
        bool releasedMouseButton = false;
        guardedCall([&] {
            auto&       mouse = Mouse::_instance();
            short const x     = mouse._x;
            short const y     = mouse._y;
            if (mouse._buttonStates[1] != 0 || mouse._buttonStates[2] != 0) {
                InjectionScope injecting(mInjecting);
                if (mouse._buttonStates[1] != 0) {
                    mouse.feed(1, 0, x, y, 0, 0, true);
                    releasedMouseButton = true;
                }
                if (mouse._buttonStates[2] != 0) {
                    mouse.feed(2, 0, x, y, 0, 0, true);
                    releasedMouseButton = true;
                }
            }
        });
        if (releasedMouseButton) flushRealInput();
        guardedCall([&] {
            auto& mouse = Mouse::_instance();
            mouse._inputs.get().clear();
            std::fill_n(mouse._buttonStates, std::size(mouse._buttonStates), 0);
        });
        if (!mBridge.start(generation)) {
            if (client && mInWorld.load(std::memory_order_acquire) && isGameForeground()
                && !mUiScreenOpen.load(std::memory_order_acquire)) {
                guardedCall([&] { client->grabMouse(); });
            }
            mBridge.endTransition();
            return;
        }
        if (!mBridge.requested()) {
            if (mBridge.releasePointers()) flushRealInput();
            mBridge.finishStop();
            if (client && mInWorld.load(std::memory_order_acquire) && isGameForeground()
                && !mUiScreenOpen.load(std::memory_order_acquire)) {
                guardedCall([&] { client->grabMouse(); });
            }
            releaseFreeCursorHook();
            mBridge.endTransition();
            return;
        }
        ensureFreeCursorOnWindowThread();
        flushRealInput();
        mBridge.finishActivation();
        flushRealInput();
        mBridge.endTransition();
        return;
    }

    if (mBridge.releasePointers()) flushRealInput();
    mBridge.finishStop();
    guardedCall([&] {
        auto& mouse = Mouse::_instance();
        mouse._inputs.get().clear();
        std::fill_n(mouse._buttonStates, std::size(mouse._buttonStates), 0);
        short x = static_cast<short>(mBridge.lastX());
        short y = static_cast<short>(mBridge.lastY());
        POINT cursor{};
        if (GetCursorPos(&cursor)) {
            HWND  window = GetForegroundWindow();
            DWORD pid    = 0;
            if (window) GetWindowThreadProcessId(window, &pid);
            if (window && pid == GetCurrentProcessId() && ScreenToClient(window, &cursor)) {
                x = static_cast<short>(std::clamp<LONG>(cursor.x, -32768L, 32767L));
                y = static_cast<short>(std::clamp<LONG>(cursor.y, -32768L, 32767L));
            }
        }
        InjectionScope injecting(mInjecting);
        mouse.feed(0, 0, x, y, 0, 0, true);
    });
    flushRealInput();
    auto client = ll::service::getClientInstance();
    if (client && mInWorld.load(std::memory_order_acquire) && isGameForeground()
        && !mUiScreenOpen.load(std::memory_order_acquire)) {
        guardedCall([&] { client->grabMouse(); });
    }
    releaseFreeCursorHook();
    mBridge.endTransition();
}

void TouchCursorMod::flushRealInput() {
    if (!mInWorld.load(std::memory_order_acquire)) return;
    try {
        // Keep owning NonOwnerPointer wrappers outside raw SEH frames.
        auto client = ll::service::getClientInstance();
        if (!client) return;
        bool hasPlayer = false;
        if (!guardedCall([&] { hasPlayer = client->getLocalPlayer() != nullptr; }) || !hasPlayer) return;
        auto handler = client->getMinecraftInput();
        if (!handler) return;
        auto&                                        mcGame = client->getMinecraftGame();
        auto                                         cidMap = mcGame.retrieveCIDToClientMap();
        Bedrock::NotNullNonOwnerPtr<IClientInstance> primaryClient{
            Bedrock::NonOwnerPointer<IClientInstance>{client->mControlBlock, client}
        };
        guardedCall([&] { handler->tick(mcGame, primaryClient, cidMap, true); });
    } catch (...) {}
}

bool TouchCursorMod::ensureFreeCursorOnWindowThread() {
    HWND const window = GetForegroundWindow();
    if (!window) return false;
    DWORD       windowPid = 0;
    DWORD const windowTid = GetWindowThreadProcessId(window, &windowPid);
    if (windowTid == 0 || windowPid != GetCurrentProcessId()) return false;
    DWORD targetThread = mClipCursorThread.load(std::memory_order_relaxed);
    if (targetThread == 0) targetThread = mHideCursorThread.load(std::memory_order_relaxed);
    if (targetThread == 0) targetThread = windowTid;
    if (targetThread == 0) return false;

    HHOOK oldHook = nullptr;
    {
        std::lock_guard lock(mCursorHookMutex);
        if (mCursorHook == nullptr || mCursorThreadId != targetThread) {
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(&touchCursorHookProc),
                    &module
                )
                || !module) {
                return false;
            }
            HHOOK const nextHook = SetWindowsHookExW(WH_GETMESSAGE, &touchCursorHookProc, module, targetThread);
            if (!nextHook) return false;
            oldHook         = mCursorHook;
            mCursorHook     = nextHook;
            mCursorThreadId = targetThread;
        }
    }
    if (oldHook) UnhookWindowsHookEx(oldHook);

    bool sent = PostThreadMessageW(targetThread, kTouchCursorMessage, 0, 0) != 0;
    if (!sent) {
        sent = PostMessageW(window, kTouchCursorMessage, 0, 0) != 0;
    }
    return sent;
}

void TouchCursorMod::releaseFreeCursorHook() {
    HHOOK hook = nullptr;
    {
        std::lock_guard lock(mCursorHookMutex);
        hook            = mCursorHook;
        mCursorHook     = nullptr;
        mCursorThreadId = 0;
    }
    if (hook) UnhookWindowsHookEx(hook);
}

bool TouchCursorMod::setKeyHooks(bool on, bool suspendThreads) {
    if (on) {
        if (!mKeyDownHooked.load(std::memory_order_acquire)) {
            if (KeyDownHook::hook(suspendThreads) != 0) return false;
            mKeyDownHooked.store(true, std::memory_order_release);
        }
        if (!mKeyUpHooked.load(std::memory_order_acquire)) {
            if (KeyUpHook::hook(suspendThreads) != 0) {
                if (mKeyDownHooked.exchange(false, std::memory_order_acq_rel)) {
                    if (!KeyDownHook::unhook(suspendThreads)) mKeyDownHooked.store(true, std::memory_order_release);
                }
                return false;
            }
            mKeyUpHooked.store(true, std::memory_order_release);
        }
        return true;
    }
    bool upOk = true, downOk = true;
    if (mKeyUpHooked.exchange(false, std::memory_order_acq_rel)) {
        upOk = KeyUpHook::unhook(suspendThreads);
        if (!upOk) mKeyUpHooked.store(true, std::memory_order_release);
    }
    if (mKeyDownHooked.exchange(false, std::memory_order_acq_rel)) {
        downOk = KeyDownHook::unhook(suspendThreads);
        if (!downOk) mKeyDownHooked.store(true, std::memory_order_release);
    }
    return upOk && downOk;
}

bool TouchCursorMod::setMouseHook(bool on, bool suspendThreads) {
    if (on) {
        if (mMouseHooked.load(std::memory_order_acquire)) return true;
        if (MouseFeedHook::hook(suspendThreads) != 0) return false;
        mMouseHooked.store(true, std::memory_order_release);
        return true;
    }
    if (!mMouseHooked.exchange(false, std::memory_order_acq_rel)) return true;
    if (!MouseFeedHook::unhook(suspendThreads)) {
        mMouseHooked.store(true, std::memory_order_release);
        return false;
    }
    return true;
}

bool TouchCursorMod::setInputTickHook(bool on, bool suspendThreads) {
    if (on) {
        if (mInputTickHooked.load(std::memory_order_acquire)) return true;
        if (InputTickHook::hook(suspendThreads) != 0) return false;
        mInputTickHooked.store(true, std::memory_order_release);
        return true;
    }
    if (!mInputTickHooked.exchange(false, std::memory_order_acq_rel)) return true;
    if (!InputTickHook::unhook(suspendThreads)) {
        mInputTickHooked.store(true, std::memory_order_release);
        return false;
    }
    return true;
}

bool TouchCursorMod::setCursorHooks(bool on, bool suspendThreads) {
    if (on) {
        if (mCursorHooked.load(std::memory_order_acquire)) return true;
        if (!gClipCursorHooked) {
            if (!gClipCursorTarget) {
                if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
                    gClipCursorTarget = reinterpret_cast<ll::memory::FuncPtr>(GetProcAddress(user32, "ClipCursor"));
                }
            }
            if (!gClipCursorTarget) return false;
            if (ll::memory::hook(
                    gClipCursorTarget,
                    reinterpret_cast<ll::memory::FuncPtr>(&detourClipCursor),
                    &gOrigClipCursor,
                    ll::memory::HookPriority::Normal,
                    suspendThreads
                )
                != 0) {
                return false;
            }
            gClipCursorHooked = true;
        }
        if (!gShowCursorHooked) {
            if (!gShowCursorTarget) {
                if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
                    gShowCursorTarget = reinterpret_cast<ll::memory::FuncPtr>(GetProcAddress(user32, "ShowCursor"));
                }
            }
            if (!gShowCursorTarget
                || ll::memory::hook(
                       gShowCursorTarget,
                       reinterpret_cast<ll::memory::FuncPtr>(&detourShowCursor),
                       &gOrigShowCursor,
                       ll::memory::HookPriority::Normal,
                       suspendThreads
                   ) != 0) {
                if (gClipCursorHooked
                    && ll::memory::unhook(
                        gClipCursorTarget,
                        reinterpret_cast<ll::memory::FuncPtr>(&detourClipCursor),
                        suspendThreads
                    )) {
                    gClipCursorHooked = false;
                    gOrigClipCursor   = nullptr;
                }
                return false;
            }
            gShowCursorHooked = true;
        }
        if (!gGrabMouseHooked) {
            if (GrabMouseHook::hook(suspendThreads) != 0) {
                if (gShowCursorHooked
                    && ll::memory::unhook(
                        gShowCursorTarget,
                        reinterpret_cast<ll::memory::FuncPtr>(&detourShowCursor),
                        suspendThreads
                    )) {
                    gShowCursorHooked = false;
                    gOrigShowCursor   = nullptr;
                }
                if (gClipCursorHooked
                    && ll::memory::unhook(
                        gClipCursorTarget,
                        reinterpret_cast<ll::memory::FuncPtr>(&detourClipCursor),
                        suspendThreads
                    )) {
                    gClipCursorHooked = false;
                    gOrigClipCursor   = nullptr;
                }
                return false;
            }
            gGrabMouseHooked = true;
        }
        mCursorHooked.store(true, std::memory_order_release);
        return true;
    }

    bool ok = true;
    if (gGrabMouseHooked) {
        if (GrabMouseHook::unhook(suspendThreads)) gGrabMouseHooked = false;
        else ok = false;
    }
    if (gShowCursorHooked) {
        if (ll::memory::unhook(
                gShowCursorTarget,
                reinterpret_cast<ll::memory::FuncPtr>(&detourShowCursor),
                suspendThreads
            )) {
            gShowCursorHooked = false;
            gOrigShowCursor   = nullptr;
        } else {
            ok = false;
        }
    }
    if (gClipCursorHooked) {
        if (ll::memory::unhook(
                gClipCursorTarget,
                reinterpret_cast<ll::memory::FuncPtr>(&detourClipCursor),
                suspendThreads
            )) {
            gClipCursorHooked = false;
            gOrigClipCursor   = nullptr;
        } else {
            ok = false;
        }
    }
    if (ok) mCursorHooked.store(false, std::memory_order_release);
    return ok;
}

bool TouchCursorMod::setFocusHook(bool on, bool suspendThreads) {
    if (on) {
        if (mFocusHooked.load(std::memory_order_acquire)) return true;
        if (FocusLostHook::hook(suspendThreads) != 0) return false;
        mFocusHooked.store(true, std::memory_order_release);
        return true;
    }
    if (!mFocusHooked.exchange(false, std::memory_order_acq_rel)) return true;
    if (!FocusLostHook::unhook(suspendThreads)) {
        mFocusHooked.store(true, std::memory_order_release);
        return false;
    }
    return true;
}

bool TouchCursorMod::stopAllHooks(bool suspendThreads) {
    bool const keyOk    = setKeyHooks(false, suspendThreads);
    bool const mouseOk  = setMouseHook(false, suspendThreads);
    bool const inputOk  = setInputTickHook(false, suspendThreads);
    bool const cursorOk = setCursorHooks(false, suspendThreads);
    bool const focusOk  = setFocusHook(false, suspendThreads);
    return keyOk && mouseOk && inputOk && cursorOk && focusOk;
}

bool TouchCursorMod::attachListeners(bool on) {
    auto& bus   = ll::event::EventBus::getInstance();
    bool  ok    = true;
    auto  apply = [&](auto const& listener, auto const& eventId) {
        if (!listener) return;
        if (on) {
            if (!bus.hasListener(listener->getId(), eventId)) bus.addListener(listener, eventId);
        } else {
            bus.removeListener(listener, eventId);
        }
        ok = (bus.hasListener(listener->getId(), eventId) == on) && ok;
    };
    apply(mBeforeUiListener, ll::event::getEventId<ll::event::BeforeUIRenderEvent>);
    apply(mAfterUiListener, ll::event::getEventId<ll::event::AfterUIRenderEvent>);
    apply(mJoinListener, ll::event::getEventId<ll::event::client::ClientJoinLevelEvent>);
    apply(mExitListener, ll::event::getEventId<ll::event::client::ClientExitLevelEvent>);
    return ok;
}

bool TouchCursorMod::listenersReleased() const {
    return mBeforeUiListener.use_count() <= 1 && mAfterUiListener.use_count() <= 1 && mJoinListener.use_count() <= 1
        && mExitListener.use_count() <= 1;
}

bool TouchCursorMod::drainCallbacks() {
    if (CallbackLifecycle::insideCallback()) return false;
    if (!mCallbacks.close()) return false;

    bool const key      = mKeyDownHooked.load() || mKeyUpHooked.load();
    bool const mouse    = mMouseHooked.load();
    bool const input    = mInputTickHooked.load();
    bool const cursor   = mCursorHooked.load();
    bool const focus    = mFocusHooked.load();
    bool       detached = false;

    auto rollback = [&] {
        if (detached) {
            try {
                setKeyHooks(key);
                setMouseHook(mouse);
                setInputTickHook(input);
                setCursorHooks(cursor);
                setFocusHook(focus);
                attachListeners(true);
            } catch (...) {}
        }
        mCallbacks.reopen();
    };

    try {
        auto const deadline  = GetTickCount64() + 1500;
        auto       remaining = [&] {
            auto const now = GetTickCount64();
            return std::chrono::milliseconds(deadline > now ? deadline - now : 0);
        };
        if (!mCallbacks.wait(remaining(), [] { return true; })) {
            rollback();
            return false;
        }
        detached             = true;
        bool const listeners = attachListeners(false);
        releaseFreeCursorHook();
        bool hooks     = false;
        bool attempted = false;
        do {
            {
                ll::thread::GlobalThreadPauser pause;
                if (mCallbacks.idle() && callbackReturnsComplete(true)) {
                    attempted = true;
                    hooks     = stopAllHooks(false);
                }
            }
            if (attempted || GetTickCount64() >= deadline) break;
            Sleep(1);
        } while (true);

        bool const drained = listeners && hooks && mCallbacks.wait(remaining(), [&] {
            return listenersReleased() && callbackReturnsComplete(false);
        });
        if (!drained) {
            rollback();
            return false;
        }
        return true;
    } catch (...) {
        rollback();
        return false;
    }
}

} // namespace touch_cursor

LL_REGISTER_MOD(touch_cursor::TouchCursorMod, touch_cursor::TouchCursorMod::getInstance());

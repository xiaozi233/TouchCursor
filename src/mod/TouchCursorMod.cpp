#include "mod/TouchCursorMod.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/client/ClientExitLevelEvent.h"
#include "ll/api/event/client/ClientJoinLevelEvent.h"
#include "ll/api/event/input/KeyInputEvent.h"
#include "ll/api/event/render/UIRenderEvent.h"
#include "ll/api/input/KeyRegistry.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/TargetedBedrock.h"
#include "ll/api/thread/GlobalThreadPauser.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/client/gui/GuiData.h"
#include "mc/client/gui/SceneType.h"
#include "mc/client/gui/controls/renderers/HudProgressRenderer.h"
#include "mc/client/input/ClientInputHandler.h"
#include "mc/client/input/Keymapping.h"
#include "mc/client/input/KeyboardRemappingLayout.h"
#include "mc/client/input/MinecraftInputHandler.h"
#include "mc/client/options/IOptionRegistry.h"
#include "mc/deps/application/AppPlatform.h"
#include "mc/deps/input/ControllerIDtoClientMap.h"
#include "mc/deps/input/InputEventQueue.h"
#include "mc/deps/input/InputMode.h"
#include "mc/deps/input/Mouse.h"
#include "mc/deps/input/MouseAction.h"
#include "mc/deps/input/MouseDevice.h"
#include "mc/deps/input/MouseMapper.h"
#include "mc/deps/input/TouchMapper.h"

#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <string>
#include <string_view>

namespace touch_cursor {

namespace {

using detail::CallbackDomain;
using detail::CallbackLifecycle;
using detail::TouchModeGate;
using detail::TouchModePhase;
using detail::TouchModeReason;
using detail::TouchTickAction;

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

ll::memory::FuncPtr gClipCursorTarget              = nullptr;
ll::memory::FuncPtr gOrigClipCursor                = nullptr;
ll::memory::FuncPtr gShowCursorTarget              = nullptr;
ll::memory::FuncPtr gOrigShowCursor                = nullptr;
bool                gClipCursorHooked              = false;
bool                gShowCursorHooked              = false;
bool                gGrabMouseHooked               = false;
bool                gReleaseMouseHooked            = false;
bool                gRefocusMouseHooked            = false;
bool                gMcGameGrabMouseHooked         = false;
bool                gMcGameRefocusMouseHooked      = false;
bool                gAppPlatformRefocusMouseHooked = false;
bool                gInputTickHooked               = false;
bool                gMouseMapperTickHooked         = false;
bool                gTouchMapperTickHooked         = false;
bool                gTouchGameplayHooked           = false;
bool                gGetCurrentInputModeHooked     = false;
bool                gDpiHooked                     = false;
bool                gProgressFrameHooked           = false;

thread_local int  gHudProgressDpiOverride = 0;
thread_local bool gReadingRealInputMode   = false;

struct ScopedDpiOverride {
    int previous;
    explicit ScopedDpiOverride(int dpi) noexcept : previous(gHudProgressDpiOverride) { gHudProgressDpiOverride = dpi; }
    ~ScopedDpiOverride() { gHudProgressDpiOverride = previous; }
    ScopedDpiOverride(ScopedDpiOverride const&)            = delete;
    ScopedDpiOverride& operator=(ScopedDpiOverride const&) = delete;
};

struct ScopedRealInputModeRead {
    bool previous;
    ScopedRealInputModeRead() noexcept : previous(gReadingRealInputMode) { gReadingRealInputMode = true; }
    ~ScopedRealInputModeRead() { gReadingRealInputMode = previous; }
    ScopedRealInputModeRead(ScopedRealInputModeRead const&)            = delete;
    ScopedRealInputModeRead& operator=(ScopedRealInputModeRead const&) = delete;
};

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
            ReleaseCapture();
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
    if (scope.admitted()) {
        switch (mod.handleMouseFeed(this)) {
        case detail::MouseFeedAction::Drop:
            return;
        case detail::MouseFeedAction::ZeroDelta:
            origin(actionButtonId, buttonData, x, y, 0, 0, forceMotionlessPointer);
            return;
        case detail::MouseFeedAction::Pass:
            break;
        }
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
    IClientInstance*         client = nullptr;
    TickTransitionState      transition{};
    if (scope.admitted()) {
        guardedCall([&] { client = primaryClient.get(); });
        transition = mod.beforeInputHandlerTick(client);
    }
    origin(mcGame, primaryClient, map, allowMultipleClients);
    if (scope.admitted()) {
        mod.afterInputHandlerTick(client, transition);
    }
};

LL_TYPE_INSTANCE_HOOK(
    MouseMapperTickHook,
    ll::memory::HookPriority::Normal,
    MouseMapper,
    &MouseMapper::$tick,
    bool,
    InputEventQueue&                                            eventQueue,
    Bedrock::NotNullNonOwnerPtr<ControllerIDtoClientMap> const& map
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Tick);
    if (!scope.admitted()) return origin(eventQueue, map);
    if (mod.shouldBlockMouseMapper()) {
        mod.clearPendingMouseInputs();
        return false;
    }
    bool const active = origin(eventQueue, map);
    // InputHandler keeps its last mode (Touch) after synthetic touches stop and
    // only switches when MouseMapper reports activity. Force that report once so
    // the native input-mode change (and HUD teardown) happens on toggle-off
    // instead of waiting for the user to move the mouse.
    if (mod.shouldForceMouseModeTransition()) return true;
    return active;
};

LL_TYPE_INSTANCE_HOOK(
    TouchMapperTickHook,
    ll::memory::HookPriority::Normal,
    TouchMapper,
    &TouchMapper::$tick,
    bool,
    InputEventQueue&                                            eventQueue,
    Bedrock::NotNullNonOwnerPtr<ControllerIDtoClientMap> const& map
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Tick);
    bool const               active = origin(eventQueue, map);
    if (scope.admitted() && mod.shouldForceTouchMapperActive()) return true;
    return active;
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
    if (scope.admitted()) {
        mod.syncUiStateFromClient(this);
        if (!mod.allowCursorClip()) {
            mod.requestCursorUnclip();
            return;
        }
    }
    origin();
};

LL_TYPE_INSTANCE_HOOK(
    ReleaseMouseHook,
    ll::memory::HookPriority::Normal,
    ClientInstance,
    &ClientInstance::$releaseMouse,
    void
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    if (scope.admitted()) mod.syncUiStateFromClient(this);
    origin();
};

LL_TYPE_INSTANCE_HOOK(
    RefocusMouseHook,
    ll::memory::HookPriority::Normal,
    ClientInstance,
    &ClientInstance::$refocusMouse,
    void,
    bool lostMouse
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    if (scope.admitted()) {
        mod.syncUiStateFromClient(this);
        if (!mod.allowCursorClip()) {
            mod.requestCursorUnclip();
            return;
        }
    }
    origin(lostMouse);
};

LL_TYPE_INSTANCE_HOOK(
    MinecraftGameGrabMouseHook,
    ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::$grabMouse,
    void
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    if (scope.admitted()) {
        if (auto client = ll::service::getClientInstance()) {
            mod.syncUiStateFromClient(&*client);
        }
        if (!mod.allowCursorClip()) {
            mod.requestCursorUnclip();
            return;
        }
    }
    origin();
};

LL_TYPE_INSTANCE_HOOK(
    MinecraftGameRefocusMouseHook,
    ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::$refocusMouse,
    void,
    bool lostMouse
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    if (scope.admitted()) {
        if (auto client = ll::service::getClientInstance()) {
            mod.syncUiStateFromClient(&*client);
        }
        if (!mod.allowCursorClip()) {
            mod.requestCursorUnclip();
            return;
        }
    }
    origin(lostMouse);
};

LL_TYPE_INSTANCE_HOOK(
    AppPlatformRefocusMouseHook,
    ll::memory::HookPriority::Normal,
    AppPlatform,
    &AppPlatform::$refocusMouse,
    bool,
    bool lostMouse,
    bool oldMouseGrabbed
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Cursor);
    if (scope.admitted() && !mod.allowCursorClip()) {
        mod.requestCursorUnclip();
        return oldMouseGrabbed;
    }
    return origin(lostMouse, oldMouseGrabbed);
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

LL_TYPE_INSTANCE_HOOK(
    TouchGameplayAllowedHook,
    ll::memory::HookPriority::Normal,
    ClientInputHandler,
    &ClientInputHandler::isTouchGameplayAllowed,
    bool
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Tick);
    if (scope.admitted()) {
        if (mod.touchGameplayRequested()) return true;
        // Touch mode was just switched off but InputHandler still reports Touch
        // until a real mouse event arrives; do not keep the touch HUD alive.
        if (mod.shouldSuppressTouchGameplay()) return false;
    }
    return origin();
};

LL_TYPE_INSTANCE_HOOK(
    GetCurrentInputModeHook,
    ll::memory::HookPriority::Normal,
    ClientInstance,
    &ClientInstance::$getCurrentInputMode,
    InputMode
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Tick);
    if (!scope.admitted() || gReadingRealInputMode) return origin();
    if (mod.shouldReportTouchInputMode(this)) return InputMode::Touch;
    InputMode const real = origin();
    if (int const restored = mod.restoreReportedInputMode(static_cast<int>(real)); restored != 0) {
        return static_cast<InputMode>(restored);
    }
    return real;
};

LL_TYPE_INSTANCE_HOOK(GetDpiHook, ll::memory::HookPriority::Normal, AppPlatform, &AppPlatform::$getDpi, int) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Event);
    if (scope.admitted() && gHudProgressDpiOverride > 0) return gHudProgressDpiOverride;
    return origin();
};

LL_TYPE_INSTANCE_HOOK(
    HudProgressFrameUpdateHook,
    ll::memory::HookPriority::Normal,
    HudProgressRenderer,
    &HudProgressRenderer::$frameUpdate,
    void,
    MinecraftUIFrameUpdateContext& frameUpdateContext,
    UIControl&                     owner
) {
    auto&                    mod = TouchCursorMod::getInstance();
    CallbackLifecycle::Scope scope(mod.callbacks(), CallbackDomain::Event);
    if (!scope.admitted()) {
        origin(frameUpdateContext, owner);
        return;
    }
    int const targetDpi = mod.prepareProgressCircleRebuild();
    if (targetDpi > 0) {
        ScopedDpiOverride dpiGuard(targetDpi);
        origin(frameUpdateContext, owner);
        return;
    }
    origin(frameUpdateContext, owner);
};

TouchCursorMod& TouchCursorMod::getInstance() {
    static TouchCursorMod instance;
    return instance;
}

bool TouchCursorMod::load() {
    mConfig = loadOrCreateConfig(getSelf().getConfigDir() / "config.json");
    mBridge.setMinTapHoldMs(mConfig.minTapHoldMs);
    registerToggleKey();
    getSelf().getLogger().info(
        "TouchCursor loaded (default hotkey=0x{:02X}, min_tap_hold_ms={}ms)",
        mConfig.hotkey,
        mConfig.minTapHoldMs
    );
    return true;
}

void TouchCursorMod::registerToggleKey() {
    // Same registration dmf-mpk uses: the key becomes a game key mapping
    // ("key.TouchCursor.toggle"), shows up in Settings > Keyboard & Mouse >
    // Mappings and is persisted by the game in options.txt. Event dispatch is
    // done through KeyInputEvent rather than KeyHandle handlers so a mod
    // unload/reload (which invalidates the handle) cannot kill the hotkey.
    mToggleAction.clear();
    mCachedToggleKeyCode.store(0, std::memory_order_release);
    try {
        auto& registry = ll::input::KeyRegistry::getInstance();
        auto& key      = registry.getOrCreateKey(
            detail::kToggleKeyName,
            {mConfig.hotkey},
            true,
            ll::mod::NativeMod::current()
        );
        mToggleAction = "key." + key.getFullName();
        getSelf().getLogger().info(
            "Registered remappable hotkey {} (default VK 0x{:02X})",
            mToggleAction,
            mConfig.hotkey
        );
    } catch (...) {
        mToggleAction = "key.TouchCursor.toggle";
        getSelf().getLogger().warn(
            "KeyRegistry registration failed; falling back to config hotkey 0x{:02X}",
            mConfig.hotkey
        );
    }
}

bool TouchCursorMod::enable() {
    mCallbacks.reopen();
    if (mRunning.exchange(true, std::memory_order_acq_rel)) return true;
    mShuttingDown.store(false, std::memory_order_release);
    mLastProgressCircleDpi.store(-1, std::memory_order_release);

    auto cleanupOnError = [&](char const* msg) {
        getSelf().getLogger().error("TouchCursor enable failed: {}", msg);
        mRunning.store(false, std::memory_order_release);
        mShuttingDown.store(false, std::memory_order_release);
        attachListeners(false);
        mBeforeUiListener.reset();
        mAfterUiListener.reset();
        mJoinListener.reset();
        mExitListener.reset();
        mKeyInputListener.reset();
        releaseFreeCursorHook();
        stopAllHooks();
    };

    try {
        bool const mouseOk    = setMouseHook(true);
        bool const inputOk    = setInputTickHook(true);
        bool const cursorOk   = setCursorHooks(true);
        bool const focusOk    = setFocusHook(true);
        bool const gameplayOk = setGameplayHook(true);
        bool const progressOk = setProgressCircleHooks(true);
        if (!(mouseOk && inputOk && cursorOk && focusOk && gameplayOk && progressOk)) {
            cleanupOnError("hook installation failed");
            return false;
        }

        // Detect already-in-world state if enabled via hot-reload inside a world.
        bool alreadyInWorld = false;
        guardedCall([&] {
            if (auto client = ll::service::getClientInstance()) {
                alreadyInWorld = client->getLocalPlayer() != nullptr;
                mHotbarOnlyTouch.store(client->getOptions().isHotbarOnlyTouch(), std::memory_order_release);
                mUiScreenOpen.store(!client->currentScreenShouldStealMouse(), std::memory_order_release);
                mInControlCustomization.store(client->isInControlCustomization(), std::memory_order_release);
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
            mInControlCustomization.store(false, std::memory_order_release);
            requestOff();
        });
        mKeyInputListener = bus.emplaceListener<ll::event::KeyInputEvent>([this](ll::event::KeyInputEvent& event) {
            CallbackLifecycle::Scope scope(mCallbacks, CallbackDomain::Key);
            if (scope.admitted() && handleToggleKeyEvent(event.keyCode(), event.isDown())) {
                event.cancel();
            }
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
    mShuttingDown.store(true, std::memory_order_release);
    if (wasRequested || mBridge.phase() != TouchModePhase::Inactive) {
        mBridge.request(false);
        if (mInWorld.load(std::memory_order_acquire) && !CallbackLifecycle::insideCallback()) {
            auto const deadline = GetTickCount64() + 500;
            while (mBridge.phase() != TouchModePhase::Inactive && GetTickCount64() < deadline) {
                Sleep(5);
            }
        }
        if (mBridge.phase() != TouchModePhase::Inactive && mInWorld.load(std::memory_order_acquire)) {
            mShuttingDown.store(false, std::memory_order_release);
            if (wasRequested) mBridge.request(true);
            return false;
        }
    }

    if (!drainCallbacks()) {
        mShuttingDown.store(false, std::memory_order_release);
        if (wasRequested) mBridge.request(true);
        return false;
    }

    mRunning.store(false, std::memory_order_release);
    mShuttingDown.store(false, std::memory_order_release);
    mInControlCustomization.store(false, std::memory_order_release);
    mRestoreInputMode.store(detail::kInputModeUndefined, std::memory_order_release);
    mForcedMouseModeTransition.store(false, std::memory_order_release);
    mLastProgressCircleDpi.store(-1, std::memory_order_release);
    mBridge.resetLocalState();
    releaseFreeCursorHook();
    mHotkeyDown.store(false, std::memory_order_release);
    mCachedToggleKeyCode.store(0, std::memory_order_release);
    mBeforeUiListener.reset();
    mAfterUiListener.reset();
    mJoinListener.reset();
    mExitListener.reset();
    mKeyInputListener.reset();
    return true;
}

bool TouchCursorMod::allowCursorClip() const {
    return !detail::shouldSuppressMouseCaptureAndTurn(mBridge.phase(), buildGate());
}

bool TouchCursorMod::allowCursorHide() const {
    return !detail::shouldSuppressMouseCaptureAndTurn(mBridge.phase(), buildGate());
}

bool TouchCursorMod::touchSettingsAvailable() const {
    return mRunning.load(std::memory_order_acquire) && !mShuttingDown.load(std::memory_order_acquire)
        && mInWorld.load(std::memory_order_acquire) && !mHotbarOnlyTouch.load(std::memory_order_acquire);
}

bool TouchCursorMod::touchGameplayRequested() const {
    if (!touchSettingsAvailable()) return false;
    if (mInControlCustomization.load(std::memory_order_acquire)) return true;
    return mBridge.requested() && isGameForeground();
}

bool TouchCursorMod::shouldForceTouchMapperActive() const {
    return evaluateTouchMode(buildGate()) == TouchModeReason::None;
}

bool TouchCursorMod::shouldSuppressTouchGameplay() const {
    return !mBridge.requested() && detail::isRestorableInputMode(mRestoreInputMode.load(std::memory_order_acquire));
}

bool TouchCursorMod::shouldForceMouseModeTransition() {
    bool const force = detail::shouldForceMouseModeTransition(
        mRestoreInputMode.load(std::memory_order_acquire),
        mBridge.requested(),
        mRunning.load(std::memory_order_acquire) && !mShuttingDown.load(std::memory_order_acquire),
        mInWorld.load(std::memory_order_acquire)
    );
    if (force) mForcedMouseModeTransition.store(true, std::memory_order_release);
    return force;
}

int TouchCursorMod::restoreReportedInputMode(int realMode) {
    int const saved = mRestoreInputMode.load(std::memory_order_acquire);
    if (!detail::isRestorableInputMode(saved) || mBridge.requested()) return detail::kInputModeUndefined;
    if (realMode != detail::kInputModeTouch) {
        // InputHandler has genuinely left Touch (real mouse/gamepad input), so
        // the stale mode is gone and no further override is needed.
        mRestoreInputMode.store(detail::kInputModeUndefined, std::memory_order_release);
        return detail::kInputModeUndefined;
    }
    return saved;
}

bool TouchCursorMod::shouldBlockMouseMapper() {
    if (auto client = ll::service::getClientInstance()) {
        syncUiStateFromClient(&*client);
    }
    return shouldInterceptMouseAndCursor(mBridge.phase(), buildGate());
}

bool TouchCursorMod::shouldReportTouchInputMode(IClientInstance const* client) const {
    if (!client || !touchSettingsAvailable()) return false;
    ScopedRealInputModeRead guard;
    bool                    inCustomization = false;
    if (guardedCall([&] { inCustomization = client->isInControlCustomization(); }) && inCustomization) {
        return true;
    }
    std::uint32_t topType = 0;
    if (!guardedCall([&] { topType = static_cast<std::uint32_t>(client->getTopSceneType()); })) {
        return false;
    }
    bool const isHud = (topType & static_cast<std::uint32_t>(ui::SceneType::HudScene)) != 0
                    || !mUiScreenOpen.load(std::memory_order_acquire);
    if (detail::isSettingsInputModeScene(topType, isHud)) return true;
    if (!isHud
        && (topType == static_cast<std::uint32_t>(ui::SceneType::None)
            || topType == static_cast<std::uint32_t>(ui::SceneType::DefaultScene))) {
        try {
            std::string const name       = client->getTopScreenName();
            auto              containsCi = [&](std::string_view needle) {
                if (name.size() < needle.size()) return false;
                for (std::size_t i = 0; i + needle.size() <= name.size(); ++i) {
                    bool match = true;
                    for (std::size_t j = 0; j < needle.size(); ++j) {
                        char const c = static_cast<char>(std::tolower(static_cast<unsigned char>(name[i + j])));
                        if (c != needle[j]) {
                            match = false;
                            break;
                        }
                    }
                    if (match) return true;
                }
                return false;
            };
            return containsCi("settings") || containsCi("hbui") || containsCi("pause") || containsCi("touch");
        } catch (...) {
            return false;
        }
    }
    return false;
}

void TouchCursorMod::clearPendingMouseInputs() {
    guardedCall([&] {
        auto& mouse = Mouse::_instance();
        if (!mouse._inputs.get().empty()) {
            mouse._inputs.get().clear();
        }
        std::fill_n(mouse._buttonStates, std::size(mouse._buttonStates), 0);
    });
}

void TouchCursorMod::requestCursorUnclip() {
    mNextCursorRefreshMs.store(0, std::memory_order_release);
    ClipCursor(nullptr);
    ReleaseCapture();
    ensureFreeCursorOnWindowThread();
}

void TouchCursorMod::syncUiStateFromClient(IClientInstance* client) {
    if (!client) return;
    guardedCall([&] {
        mInWorld.store(client->getLocalPlayer() != nullptr, std::memory_order_release);
        mHotbarOnlyTouch.store(client->getOptions().isHotbarOnlyTouch(), std::memory_order_release);
        // currentScreenShouldStealMouse() is true on hud_screen and false on pause/inventory/chat screens.
        mUiScreenOpen.store(!client->currentScreenShouldStealMouse(), std::memory_order_release);
        mInControlCustomization.store(client->isInControlCustomization(), std::memory_order_release);
    });
}

void TouchCursorMod::captureRestoreInputMode(IClientInstance* client) {
    if (detail::isRestorableInputMode(mRestoreInputMode.load(std::memory_order_acquire))) return;
    int mode = detail::kInputModeMouse;
    if (client) {
        guardedCall([&] {
            if (auto* input = client->getInput()) mode = static_cast<int>(input->getCurrentInputMode());
        });
    }
    if (!detail::isRestorableInputMode(mode)) mode = detail::kInputModeMouse;
    mRestoreInputMode.store(mode, std::memory_order_release);
}

int TouchCursorMod::prepareProgressCircleRebuild() {
    if (!mRunning.load(std::memory_order_acquire) || mShuttingDown.load(std::memory_order_acquire)) {
        return 0;
    }
    auto clientOpt = ll::service::getClientInstance();
    if (!clientOpt) return 0;
    IClientInstance* client = &*clientOpt;

    // Keep NonOwnerPointer / NotNullNonOwnerPtr outside raw SEH frames.
    Bedrock::NotNullNonOwnerPtr<GuiData> guiPtr = client->getGuiData();
    GuiData*                             gui    = guiPtr.get();
    if (!gui) return 0;

    float width  = 0.0f;
    float height = 0.0f;
    if (!guardedCall([&] {
            auto const& size = gui->mScreenSizeData->clientScreenSize;
            width            = size->x;
            height           = size->y;
        })) {
        return 0;
    }

    bool const active    = mBridge.requested();
    int const  targetDpi = active ? detail::computeTouchCircleDpi(width, height, mConfig.touchCircleScale) : 0;
    if (targetDpi != mLastProgressCircleDpi.load(std::memory_order_acquire)) {
        if (guardedCall([&] {
                gui->mRcFeedbackOuter->reset();
                gui->mRcFeedbackInner->reset();
            })) {
            mLastProgressCircleDpi.store(targetDpi, std::memory_order_release);
        }
    }
    return targetDpi;
}

int TouchCursorMod::resolveToggleKeyCode() {
    bool found = false;
    int  code  = 0;
    bool const read = guardedCall([&] {
        auto client = ll::service::getClientInstance();
        if (!client) return;
        auto layout = client->getOptions().getCurrentKeyboardRemapping();
        if (!layout) return;
        for (auto const& mapping : *layout->mKeymappings) {
            if (*mapping.mAction != mToggleAction) continue;
            found = true;
            // isAssigned() is false when the player explicitly unbound it (0);
            // keep it unbound instead of resurrecting the config default.
            if (!mapping.isAssigned()) return;
            auto const& keys = *mapping.mKeys;
            if (!keys.empty()) code = keys.front();
            return;
        }
    });
    if (!read || !found) return mConfig.hotkey; // layout not populated yet
    return code > 0 ? code : 0;
}

bool TouchCursorMod::handleToggleKeyEvent(int keyCode, bool down) {
    if (keyCode <= 0 || !mRunning.load(std::memory_order_acquire)
        || mShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }

    // Resolve lazily and re-resolve on a miss so a rebind in the game's
    // settings applies to the very next key press without polling every frame.
    int bound = mCachedToggleKeyCode.load(std::memory_order_acquire);
    if (bound != keyCode) {
        bound = resolveToggleKeyCode();
        mCachedToggleKeyCode.store(bound, std::memory_order_release);
    }
    if (keyCode != bound) return false;

    if (!down) {
        mHotkeyDown.store(false, std::memory_order_release);
        return false; // key-up always passes through, as before
    }
    if (!mInWorld.load(std::memory_order_acquire)) return false;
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

detail::MouseFeedAction TouchCursorMod::handleMouseFeed(void const* self) {
    if (self != &Mouse::_instance() || mInjecting.load(std::memory_order_acquire)) {
        return detail::MouseFeedAction::Pass;
    }
    TouchModeGate const  gate  = buildGate();
    TouchModePhase const phase = mBridge.phase();
    if (detail::shouldInterceptMouseAndCursor(phase, gate)) {
        return detail::MouseFeedAction::Drop;
    }
    if (detail::shouldSuppressMouseCaptureAndTurn(phase, gate)) {
        return detail::MouseFeedAction::ZeroDelta;
    }
    return detail::MouseFeedAction::Pass;
}

TickTransitionState TouchCursorMod::beforeInputHandlerTick(IClientInstance* client) {
    TickTransitionState state{};
    if (!mRunning.load(std::memory_order_acquire)) return state;
    if (!client) {
        if (auto fallback = ll::service::getClientInstance()) client = &*fallback;
    }

    if (client) {
        syncUiStateFromClient(client);
    }

    TouchModeGate const   gate   = buildGate();
    TouchModeReason const reason = evaluateTouchMode(gate);
    mBridge.setReason(reason);

    std::uint64_t const   nowMs  = GetTickCount64();
    TouchTickAction const action = detail::planInputTick(mBridge.phase(), gate);

    switch (action) {
    case TouchTickAction::Enter:
        captureRestoreInputMode(client);
        if (client) guardedCall([&] { client->releaseMouse(); });
        requestCursorUnclip();
        clearPendingMouseInputs();
        if (!mBridge.start()) {
            if (client && gate.inWorld && gate.foreground && !gate.uiScreen && !mBridge.requested()) {
                guardedCall([&] { client->grabMouse(); });
            }
        }
        break;
    case TouchTickAction::ActivePump:
        clearPendingMouseInputs();
        mBridge.onFrame(nowMs);
        break;
    case TouchTickAction::ExitStep1Release:
        mBridge.releasePointers();
        state.finishStopAfterOrigin = true;
        break;
    case TouchTickAction::ExitImmediate:
        state.finishStopAfterOrigin = true;
        break;
    case TouchTickAction::None:
        break;
    }
    return state;
}

void TouchCursorMod::afterInputHandlerTick(IClientInstance* client, TickTransitionState state) {
    if (!mRunning.load(std::memory_order_acquire)) return;
    if (!client) {
        if (auto fallback = ll::service::getClientInstance()) client = &*fallback;
    }

    if (state.finishStopAfterOrigin) {
        mBridge.finishStop();
        guardedCall([&] {
            auto& mouse = Mouse::_instance();
            if (mouse._inputs.get().empty()) {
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
            }
        });
        releaseFreeCursorHook();
        if (client) syncUiStateFromClient(client);
        if (client && !mBridge.requested() && mRunning.load(std::memory_order_acquire)
            && !mShuttingDown.load(std::memory_order_acquire) && mInWorld.load(std::memory_order_acquire)
            && isGameForeground() && !mUiScreenOpen.load(std::memory_order_acquire)
            && !mInControlCustomization.load(std::memory_order_acquire)) {
            guardedCall([&] { client->grabMouse(); });
        }
    }

    // Once the forced MouseMapper report has been consumed by InputHandler,
    // check whether the real mode left Touch; the stale-mode workaround is then
    // no longer needed and must not outlive the transition.
    if (client && mForcedMouseModeTransition.exchange(false, std::memory_order_acq_rel)
        && mRestoreInputMode.load(std::memory_order_acquire) != detail::kInputModeUndefined) {
        int realMode = detail::kInputModeTouch;
        guardedCall([&] {
            if (auto* input = client->getInput()) realMode = static_cast<int>(input->getCurrentInputMode());
        });
        if (realMode != detail::kInputModeTouch) {
            mRestoreInputMode.store(detail::kInputModeUndefined, std::memory_order_release);
        }
    }
}

void TouchCursorMod::onAppFocusLost() {
    mHotkeyDown.store(false, std::memory_order_release);
    if (shouldInterceptMouseAndCursor(mBridge.phase(), buildGate())) ClipCursor(nullptr);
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
    mRestoreInputMode.store(detail::kInputModeUndefined, std::memory_order_release);
    mForcedMouseModeTransition.store(false, std::memory_order_release);
    if (mBridge.phase() == TouchModePhase::Inactive) releaseFreeCursorHook();
}

TouchModeGate TouchCursorMod::buildGate() const {
    TouchModeGate gate;
    gate.desired         = mBridge.requested();
    gate.running         = mRunning.load(std::memory_order_acquire) && !mShuttingDown.load(std::memory_order_acquire);
    gate.inWorld         = mInWorld.load(std::memory_order_acquire);
    gate.foreground      = isGameForeground();
    gate.uiScreen        = mUiScreenOpen.load(std::memory_order_acquire);
    gate.hotbarOnlyTouch = mHotbarOnlyTouch.load(std::memory_order_acquire);
    gate.inControlCustomization = mInControlCustomization.load(std::memory_order_acquire);
    return gate;
}

void TouchCursorMod::onBeforeUiRender() {
    if (!mRunning.load(std::memory_order_acquire)) return;
    guardedCall([&] {
        if (auto client = ll::service::getClientInstance()) {
            mHotbarOnlyTouch.store(client->getOptions().isHotbarOnlyTouch(), std::memory_order_release);
            // currentScreenShouldStealMouse() is true on hud_screen and false on pause/inventory/chat screens.
            mUiScreenOpen.store(!client->currentScreenShouldStealMouse(), std::memory_order_release);
            mInControlCustomization.store(client->isInControlCustomization(), std::memory_order_release);
        }
    });

    TouchModeGate const   gate   = buildGate();
    TouchModeReason const reason = evaluateTouchMode(gate);
    mBridge.setReason(reason);
    if (gate.foreground && (!gate.uiScreen || gate.inControlCustomization)
        && mBridge.phase() == TouchModePhase::Active) {
        mBridge.pollMouse();
    }
    if (gate.foreground && shouldInterceptMouseAndCursor(mBridge.phase(), gate)) {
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
    if (!mRunning.load(std::memory_order_acquire) || !isGameForeground()) return;
    if (!shouldInterceptMouseAndCursor(mBridge.phase(), buildGate())) return;
    std::uint64_t const now  = GetTickCount64();
    std::uint64_t       next = mNextCursorRefreshMs.load(std::memory_order_relaxed);
    if ((next == 0 || now >= next)
        && mNextCursorRefreshMs
               .compare_exchange_strong(next, now + mConfig.cursorRefreshMs, std::memory_order_relaxed)) {
        ensureFreeCursorOnWindowThread();
        ClipCursor(nullptr);
    }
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
    auto unhookAll = [&] {
        bool ok = true;
        if (gTouchMapperTickHooked) {
            if (TouchMapperTickHook::unhook(suspendThreads)) gTouchMapperTickHooked = false;
            else ok = false;
        }
        if (gMouseMapperTickHooked) {
            if (MouseMapperTickHook::unhook(suspendThreads)) gMouseMapperTickHooked = false;
            else ok = false;
        }
        if (gInputTickHooked) {
            if (InputTickHook::unhook(suspendThreads)) gInputTickHooked = false;
            else ok = false;
        }
        return ok;
    };

    if (on) {
        if (mInputTickHooked.load(std::memory_order_acquire)) return true;
        if (!gInputTickHooked) {
            if (InputTickHook::hook(suspendThreads) != 0) return false;
            gInputTickHooked = true;
        }
        if (!gMouseMapperTickHooked) {
            if (MouseMapperTickHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gMouseMapperTickHooked = true;
        }
        if (!gTouchMapperTickHooked) {
            if (TouchMapperTickHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gTouchMapperTickHooked = true;
        }
        mInputTickHooked.store(true, std::memory_order_release);
        return true;
    }

    bool const ok = unhookAll();
    if (ok) mInputTickHooked.store(false, std::memory_order_release);
    return ok;
}

bool TouchCursorMod::setCursorHooks(bool on, bool suspendThreads) {
    auto unhookAll = [&] {
        bool ok = true;
        if (gAppPlatformRefocusMouseHooked) {
            if (AppPlatformRefocusMouseHook::unhook(suspendThreads)) gAppPlatformRefocusMouseHooked = false;
            else ok = false;
        }
        if (gMcGameRefocusMouseHooked) {
            if (MinecraftGameRefocusMouseHook::unhook(suspendThreads)) gMcGameRefocusMouseHooked = false;
            else ok = false;
        }
        if (gMcGameGrabMouseHooked) {
            if (MinecraftGameGrabMouseHook::unhook(suspendThreads)) gMcGameGrabMouseHooked = false;
            else ok = false;
        }
        if (gRefocusMouseHooked) {
            if (RefocusMouseHook::unhook(suspendThreads)) gRefocusMouseHooked = false;
            else ok = false;
        }
        if (gReleaseMouseHooked) {
            if (ReleaseMouseHook::unhook(suspendThreads)) gReleaseMouseHooked = false;
            else ok = false;
        }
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
        return ok;
    };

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
                unhookAll();
                return false;
            }
            gShowCursorHooked = true;
        }
        if (!gGrabMouseHooked) {
            if (GrabMouseHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gGrabMouseHooked = true;
        }
        if (!gReleaseMouseHooked) {
            if (ReleaseMouseHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gReleaseMouseHooked = true;
        }
        if (!gRefocusMouseHooked) {
            if (RefocusMouseHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gRefocusMouseHooked = true;
        }
        if (!gMcGameGrabMouseHooked) {
            if (MinecraftGameGrabMouseHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gMcGameGrabMouseHooked = true;
        }
        if (!gMcGameRefocusMouseHooked) {
            if (MinecraftGameRefocusMouseHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gMcGameRefocusMouseHooked = true;
        }
        if (!gAppPlatformRefocusMouseHooked) {
            if (AppPlatformRefocusMouseHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gAppPlatformRefocusMouseHooked = true;
        }
        mCursorHooked.store(true, std::memory_order_release);
        return true;
    }

    bool const ok = unhookAll();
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

bool TouchCursorMod::setGameplayHook(bool on, bool suspendThreads) {
    auto unhookAll = [&] {
        bool ok = true;
        if (gGetCurrentInputModeHooked) {
            if (GetCurrentInputModeHook::unhook(suspendThreads)) gGetCurrentInputModeHooked = false;
            else ok = false;
        }
        if (gTouchGameplayHooked) {
            if (TouchGameplayAllowedHook::unhook(suspendThreads)) gTouchGameplayHooked = false;
            else ok = false;
        }
        return ok;
    };

    if (on) {
        if (mGameplayHooked.load(std::memory_order_acquire)) return true;
        if (!gTouchGameplayHooked) {
            if (TouchGameplayAllowedHook::hook(suspendThreads) != 0) return false;
            gTouchGameplayHooked = true;
        }
        if (!gGetCurrentInputModeHooked) {
            if (GetCurrentInputModeHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gGetCurrentInputModeHooked = true;
        }
        mGameplayHooked.store(true, std::memory_order_release);
        return true;
    }

    bool const ok = unhookAll();
    if (ok) mGameplayHooked.store(false, std::memory_order_release);
    return ok;
}

bool TouchCursorMod::setProgressCircleHooks(bool on, bool suspendThreads) {
    auto unhookAll = [&] {
        bool ok = true;
        if (gProgressFrameHooked) {
            if (HudProgressFrameUpdateHook::unhook(suspendThreads)) gProgressFrameHooked = false;
            else ok = false;
        }
        if (gDpiHooked) {
            if (GetDpiHook::unhook(suspendThreads)) gDpiHooked = false;
            else ok = false;
        }
        return ok;
    };

    if (on) {
        if (mProgressHooksHooked.load(std::memory_order_acquire)) return true;
        if (!gDpiHooked) {
            if (GetDpiHook::hook(suspendThreads) != 0) return false;
            gDpiHooked = true;
        }
        if (!gProgressFrameHooked) {
            if (HudProgressFrameUpdateHook::hook(suspendThreads) != 0) {
                unhookAll();
                return false;
            }
            gProgressFrameHooked = true;
        }
        mProgressHooksHooked.store(true, std::memory_order_release);
        return true;
    }

    bool const ok = unhookAll();
    if (ok) mProgressHooksHooked.store(false, std::memory_order_release);
    return ok;
}

bool TouchCursorMod::stopAllHooks(bool suspendThreads) {
    bool const mouseOk    = setMouseHook(false, suspendThreads);
    bool const inputOk    = setInputTickHook(false, suspendThreads);
    bool const cursorOk   = setCursorHooks(false, suspendThreads);
    bool const focusOk    = setFocusHook(false, suspendThreads);
    bool const gameplayOk = setGameplayHook(false, suspendThreads);
    bool const progressOk = setProgressCircleHooks(false, suspendThreads);
    return mouseOk && inputOk && cursorOk && focusOk && gameplayOk && progressOk;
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
    apply(mKeyInputListener, ll::event::getEventId<ll::event::KeyInputEvent>);
    return ok;
}

bool TouchCursorMod::listenersReleased() const {
    return mBeforeUiListener.use_count() <= 1 && mAfterUiListener.use_count() <= 1 && mJoinListener.use_count() <= 1
        && mExitListener.use_count() <= 1 && mKeyInputListener.use_count() <= 1;
}

bool TouchCursorMod::drainCallbacks() {
    if (CallbackLifecycle::insideCallback()) return false;
    if (!mCallbacks.close()) return false;

    bool const mouse    = mMouseHooked.load();
    bool const input    = mInputTickHooked.load();
    bool const cursor   = mCursorHooked.load();
    bool const focus    = mFocusHooked.load();
    bool const gameplay = mGameplayHooked.load();
    bool const progress = mProgressHooksHooked.load();
    bool       detached = false;

    auto rollback = [&] {
        if (detached) {
            try {
                setMouseHook(mouse);
                setInputTickHook(input);
                setCursorHooks(cursor);
                setFocusHook(focus);
                setGameplayHook(gameplay);
                setProgressCircleHooks(progress);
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

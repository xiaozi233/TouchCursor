#pragma once

#include "mod/CallbackLifecycle.h"
#include "mod/Config.h"
#include "mod/TouchBridge.h"

#include "ll/api/event/Listener.h"
#include "ll/api/mod/NativeMod.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

class IClientInstance;

namespace touch_cursor {

struct TickTransitionState {
    bool finishStopAfterOrigin = false;
};

class TouchCursorMod {
public:
    static TouchCursorMod& getInstance();

    TouchCursorMod() : mSelf(*ll::mod::NativeMod::current()) {}

    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();

    // Hook entry points (called from installed detours).
    [[nodiscard]] bool      allowCursorClip() const;
    [[nodiscard]] bool      allowCursorHide() const;
    [[nodiscard]] bool      touchSettingsAvailable() const;
    [[nodiscard]] bool      touchGameplayRequested() const;
    [[nodiscard]] bool      shouldSuppressTouchGameplay() const;
    [[nodiscard]] bool      shouldForceTouchMapperActive() const;
    [[nodiscard]] bool      shouldForceMouseModeTransition();
    [[nodiscard]] bool      shouldBlockMouseMapper();
    [[nodiscard]] int       restoreReportedInputMode(int realMode);
    [[nodiscard]] bool      shouldReportTouchInputMode(IClientInstance const* client) const;
    void                    clearPendingMouseInputs();
    void                    requestCursorUnclip();
    void                    syncUiStateFromClient(IClientInstance* client);
    int                     prepareProgressCircleRebuild();
    // Returns true when the event belongs to the toggle binding and must be
    // swallowed (key-down while in world); key-up is always passed through.
    bool                    handleToggleKeyEvent(int keyCode, bool down);
    detail::MouseFeedAction handleMouseFeed(void const* self);
    TickTransitionState     beforeInputHandlerTick(IClientInstance* client);
    void                    afterInputHandlerTick(IClientInstance* client, TickTransitionState state);
    void                    onAppFocusLost();
    void                    noteClipCursorThread(bool nonNull);
    void                    noteShowCursorThread(bool hide);

    detail::CallbackLifecycle& callbacks() { return mCallbacks; }

private:
    bool setMouseHook(bool on, bool suspendThreads = true);
    bool setInputTickHook(bool on, bool suspendThreads = true);
    bool setCursorHooks(bool on, bool suspendThreads = true);
    bool setFocusHook(bool on, bool suspendThreads = true);
    bool setGameplayHook(bool on, bool suspendThreads = true);
    bool setProgressCircleHooks(bool on, bool suspendThreads = true);
    bool stopAllHooks(bool suspendThreads = true);

    bool attachListeners(bool on);
    bool listenersReleased() const;
    bool drainCallbacks();

    bool ensureFreeCursorOnWindowThread();
    void releaseFreeCursorHook();

    void                  onBeforeUiRender();
    void                  onAfterUiRender();
    void                  requestOff();
    void                  captureRestoreInputMode(IClientInstance* client);
    detail::TouchModeGate buildGate() const;

    // Registers "key.TouchCursor.toggle" with LeviLamina's KeyRegistry so the
    // player can rebind it in the game's keyboard settings, and resolves the
    // key code the layout currently maps to that action.
    void registerToggleKey();
    int  resolveToggleKeyCode();

    ll::mod::NativeMod&       mSelf;
    ModConfig                 mConfig;
    detail::CallbackLifecycle mCallbacks;

    std::mutex       mDisableMutex;
    std::atomic_bool mRunning{false};
    std::atomic_bool mShuttingDown{false};
    std::atomic_bool mInWorld{false};
    std::atomic_bool mInjecting{false};
    std::atomic_bool mHotkeyDown{false};
    std::atomic_bool mHotbarOnlyTouch{false};
    std::atomic_bool mUiScreenOpen{false};
    std::atomic_bool mInControlCustomization{false};
    std::atomic_bool mLoggedHotbarOnlyHint{false};
    // Pre-touch input mode captured before synthetic touch injection starts.
    // Kept until InputHandler really leaves Touch, so the touch HUD can hide
    // in the same frame the user toggles touch mode off.
    std::atomic<int> mRestoreInputMode{detail::kInputModeUndefined};
    std::atomic_bool mForcedMouseModeTransition{false};

    // "key." + KeyRegistry full name, e.g. "key.TouchCursor.toggle".
    // Empty when registration failed; the config key is then used directly.
    std::string      mToggleAction;
    std::atomic<int> mCachedToggleKeyCode{0};

    std::atomic_bool mMouseHooked{false};
    std::atomic_bool mInputTickHooked{false};
    std::atomic_bool mCursorHooked{false};
    std::atomic_bool mFocusHooked{false};
    std::atomic_bool mGameplayHooked{false};
    std::atomic_bool mProgressHooksHooked{false};

    std::mutex                 mCursorHookMutex;
    HHOOK                      mCursorHook     = nullptr;
    DWORD                      mCursorThreadId = 0;
    std::atomic<DWORD>         mClipCursorThread{0};
    std::atomic<DWORD>         mHideCursorThread{0};
    std::atomic<std::uint64_t> mNextCursorRefreshMs{0};
    std::atomic<int>           mLastProgressCircleDpi{-1};

    TouchBridge mBridge{mInjecting};

    ll::event::ListenerPtr mBeforeUiListener;
    ll::event::ListenerPtr mAfterUiListener;
    ll::event::ListenerPtr mJoinListener;
    ll::event::ListenerPtr mExitListener;
    ll::event::ListenerPtr mKeyInputListener;
};

} // namespace touch_cursor

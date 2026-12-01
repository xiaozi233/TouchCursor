#pragma once

#include "mod/CallbackLifecycle.h"
#include "mod/Config.h"
#include "mod/TouchBridge.h"

#include "ll/api/event/Listener.h"
#include "ll/api/mod/NativeMod.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>

namespace touch_cursor {

class TouchCursorMod {
public:
    static TouchCursorMod& getInstance();

    TouchCursorMod() : mSelf(*ll::mod::NativeMod::current()) {}

    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();

    // Hook entry points (called from installed detours).
    [[nodiscard]] bool allowCursorClip() const;
    [[nodiscard]] bool allowCursorHide() const;
    bool               handleHotkey(int keyCode, bool down, bool hardwareOrigin);
    bool               handleMouseFeed(void const* self);
    void               beforeInputHandlerTick();
    void               onAppFocusLost();
    void               noteClipCursorThread(bool nonNull);
    void               noteShowCursorThread(bool hide);

    detail::CallbackLifecycle& callbacks() { return mCallbacks; }

private:
    bool setKeyHooks(bool on, bool suspendThreads = true);
    bool setMouseHook(bool on, bool suspendThreads = true);
    bool setInputTickHook(bool on, bool suspendThreads = true);
    bool setCursorHooks(bool on, bool suspendThreads = true);
    bool setFocusHook(bool on, bool suspendThreads = true);
    bool stopAllHooks(bool suspendThreads = true);

    bool attachListeners(bool on);
    bool listenersReleased() const;
    bool drainCallbacks();

    bool ensureFreeCursorOnWindowThread();
    void releaseFreeCursorHook();

    void                  onBeforeUiRender();
    void                  onAfterUiRender();
    void                  requestOff();
    detail::TouchModeGate buildGate() const;
    void                  queueTransition(bool activate);
    void                  applyTransition(bool activate, std::uint64_t generation);
    bool                  queueClientTask(std::function<void()> task, std::function<void(char const*)> onFailure);
    void                  flushRealInput();

    ll::mod::NativeMod&       mSelf;
    ModConfig                 mConfig;
    detail::CallbackLifecycle mCallbacks;

    std::mutex       mDisableMutex;
    std::atomic_bool mRunning{false};
    std::atomic_bool mInWorld{false};
    std::atomic_bool mInjecting{false};
    std::atomic_bool mHotkeyDown{false};
    std::atomic_bool mHotbarOnlyTouch{false};
    std::atomic_bool mUiScreenOpen{false};
    std::atomic_bool mLoggedHotbarOnlyHint{false};

    std::atomic_bool mKeyDownHooked{false};
    std::atomic_bool mKeyUpHooked{false};
    std::atomic_bool mMouseHooked{false};
    std::atomic_bool mInputTickHooked{false};
    std::atomic_bool mCursorHooked{false};
    std::atomic_bool mFocusHooked{false};

    std::mutex                 mCursorHookMutex;
    HHOOK                      mCursorHook     = nullptr;
    DWORD                      mCursorThreadId = 0;
    std::atomic<DWORD>         mClipCursorThread{0};
    std::atomic<DWORD>         mHideCursorThread{0};
    std::atomic<std::uint64_t> mNextCursorRefreshMs{0};

    TouchBridge mBridge{mInjecting};

    ll::event::ListenerPtr mBeforeUiListener;
    ll::event::ListenerPtr mAfterUiListener;
    ll::event::ListenerPtr mJoinListener;
    ll::event::ListenerPtr mExitListener;
};

} // namespace touch_cursor

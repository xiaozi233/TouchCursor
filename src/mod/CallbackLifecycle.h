#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <thread>

namespace touch_cursor::detail {

static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

enum class CallbackDomain : unsigned {
    Key,
    Mouse,
    Tick,
    Cursor,
    Focus,
    Client,
    Event,
    Count,
};

inline constexpr unsigned kCallbackDomains = static_cast<unsigned>(CallbackDomain::Count);

// Tracks in-flight hook/listener callbacks and queued client tasks so disable()
// can refuse or safely wait until every callback exits this DLL before unload.
class CallbackLifecycle {
    static constexpr std::uint64_t                           kClosed = 1ull << 63;
    std::atomic<std::uint64_t>                               mOwners{0};
    std::array<std::atomic<std::uint64_t>, kCallbackDomains> mQueued{};
    std::array<std::atomic<std::uint64_t>, kCallbackDomains> mRunning{};
    static inline thread_local unsigned                      sDepth = 0;

public:
    class Scope {
        CallbackLifecycle& mOwner;
        unsigned           mDomain;
        bool               mAdmitted;

    public:
        Scope(CallbackLifecycle& owner, CallbackDomain domain) noexcept
        : mOwner(owner),
          mDomain(static_cast<unsigned>(domain)),
          mAdmitted(!owner.closed()) {
            ++sDepth;
            ++mOwner.mRunning[mDomain];
        }
        ~Scope() {
            --mOwner.mRunning[mDomain];
            --sDepth;
        }
        Scope(Scope const&)            = delete;
        Scope& operator=(Scope const&) = delete;

        bool admitted() const noexcept { return mAdmitted; }
    };

    class Ticket {
        friend class CallbackLifecycle;
        CallbackLifecycle* mOwner;
        unsigned           mDomain;

        Ticket(CallbackLifecycle& owner, unsigned domain) noexcept : mOwner(&owner), mDomain(domain) {}

    public:
        ~Ticket() {
            if (!mOwner) return;
            --mOwner->mQueued[mDomain];
            mOwner->mOwners.fetch_sub(1, std::memory_order_acq_rel);
        }
        Ticket(Ticket const&)            = delete;
        Ticket& operator=(Ticket const&) = delete;
    };

    static bool insideCallback() noexcept { return sDepth > 0; }
    bool        closed() const noexcept { return (mOwners.load(std::memory_order_acquire) & kClosed) != 0; }

    bool close() noexcept {
        auto state = mOwners.load(std::memory_order_acquire);
        while ((state & kClosed) == 0) {
            if (mOwners.compare_exchange_weak(
                    state,
                    state | kClosed,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire
                )) {
                return true;
            }
        }
        return false;
    }

    void reopen() noexcept { mOwners.fetch_and(~kClosed, std::memory_order_acq_rel); }

    std::shared_ptr<Ticket> reserve(CallbackDomain domain) {
        auto state = mOwners.load(std::memory_order_acquire);
        for (;;) {
            if ((state & kClosed) != 0) return {};
            if (mOwners.compare_exchange_weak(state, state + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                auto const idx = static_cast<unsigned>(domain);
                ++mQueued[idx];
                try {
                    return std::shared_ptr<Ticket>(new Ticket(*this, idx));
                } catch (...) {
                    --mQueued[idx];
                    mOwners.fetch_sub(1, std::memory_order_acq_rel);
                    throw;
                }
            }
        }
    }

    bool idle() const noexcept {
        if ((mOwners.load(std::memory_order_acquire) & ~kClosed) != 0) return false;
        for (auto const& running : mRunning) {
            if (running.load(std::memory_order_acquire) != 0) return false;
        }
        return true;
    }

    template <class Ready>
    bool wait(std::chrono::milliseconds timeout, Ready&& ready) const {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while (!idle() || !ready()) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }
};

template <class Fn>
std::optional<std::function<void()>> trackedCallback(CallbackLifecycle& lifecycle, CallbackDomain domain, Fn&& fn) {
    auto ticket = lifecycle.reserve(domain);
    if (!ticket) return std::nullopt;
    return std::function<void()>(
        [&lifecycle, domain, ticket = std::move(ticket), body = std::forward<Fn>(fn)]() mutable {
            CallbackLifecycle::Scope scope(lifecycle, domain);
            body();
        }
    );
}

} // namespace touch_cursor::detail

#pragma once

#include <coroutine>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace detloom {

// Shared cancellation hook slot used by cancellation-safe `when_any` to synchronously
// unregister losing awaiters before the winning caller resumes.
using CancelHookSlot = std::shared_ptr<std::function<void()>>;

// Synchronous race-claim callback: returns true iff this awaiter atomically claimed
// the `when_any` win (synchronously cancelling all other branches) BEFORE consuming data.
using RaceClaimFn = std::function<bool()>;

// Combined race & cancellation context passed by `when_any` to participating awaiters.
struct RaceContext {
    CancelHookSlot cancel_slot;
    RaceClaimFn try_claim;
};

namespace detail {

// Cancellation unwinds a losing branch at its next suspension boundary.
// In particular, a cancelled sleep must not look like a successful wakeup.
struct TaskCancelled {};

template <typename A>
concept HasRaceContext = requires(A& a, RaceContext ctx) {
    a.set_race_context(std::move(ctx));
};

template <typename A>
concept HasCancelHook = requires(A& a, CancelHookSlot slot) {
    a.set_cancel_hook(std::move(slot));
};

struct CancelBridge {
    CancelHookSlot current_child_slot;
    bool cancelled = false;

    void cancel() {
        if (cancelled) return;
        cancelled = true;
        if (current_child_slot && *current_child_slot) {
            auto fn = std::move(*current_child_slot);
            fn();
        }
    }
};

template <typename Promise>
struct CancellablePromise {
    std::shared_ptr<CancelBridge> cancel_bridge;

    void install_cancel_hook(const CancelHookSlot& slot) {
        if (!cancel_bridge) cancel_bridge = std::make_shared<CancelBridge>();
        *slot = [weak = std::weak_ptr<CancelBridge>(cancel_bridge)] {
            if (auto bridge = weak.lock()) bridge->cancel();
        };
    }

    template <typename A>
    struct CheckedAwaiter {
        A inner;
        CancelBridge* bridge; // owned by this coroutine's promise

        bool await_ready() {
            // An operator co_await proxy can return a cancellable awaiter
            // without exposing the hook on the proxy itself.
            if (bridge && bridge->current_child_slot && !*bridge->current_child_slot) {
                if constexpr (HasRaceContext<A>) {
                    inner.set_race_context({bridge->current_child_slot, nullptr});
                } else if constexpr (HasCancelHook<A>) {
                    inner.set_cancel_hook(bridge->current_child_slot);
                }
            }
            return inner.await_ready();
        }
        decltype(auto) await_suspend(std::coroutine_handle<Promise> h) {
            return inner.await_suspend(h);
        }
        decltype(auto) await_resume() {
            if (bridge) {
                bridge->current_child_slot.reset();
                if (bridge->cancelled) throw detail::TaskCancelled{};
            }
            return inner.await_resume();
        }
    };

    // The co_await operand lives through await_resume. Keep a reference so
    // lvalues and non-copyable awaiters retain their original identity.
    template <typename Awaitable>
    decltype(auto) await_transform(Awaitable&& aw) {
        if (cancel_bridge) {
            if (cancel_bridge->cancelled) throw detail::TaskCancelled{};
            auto child_slot = std::make_shared<std::function<void()>>();
            cancel_bridge->current_child_slot = child_slot;
            if constexpr (detail::HasRaceContext<std::remove_reference_t<Awaitable>>) {
                aw.set_race_context(RaceContext{child_slot, nullptr});
            } else if constexpr (detail::HasCancelHook<std::remove_reference_t<Awaitable>>) {
                aw.set_cancel_hook(child_slot);
            }
        }
        if constexpr (requires { aw.await_ready(); aw.await_resume(); }) {
            return CheckedAwaiter<std::remove_reference_t<Awaitable>&>{aw, cancel_bridge.get()};
        } else if constexpr (requires { std::forward<Awaitable>(aw).operator co_await(); }) {
            using A = decltype(std::forward<Awaitable>(aw).operator co_await());
            return CheckedAwaiter<A>{std::forward<Awaitable>(aw).operator co_await(), cancel_bridge.get()};
        } else {
            using A = decltype(operator co_await(std::forward<Awaitable>(aw)));
            return CheckedAwaiter<A>{operator co_await(std::forward<Awaitable>(aw)), cancel_bridge.get()};
        }
    }

};

} // namespace detail

// Re-throw this signal before handling unrelated errors in a catch-all.
using TaskCancelled = detail::TaskCancelled;

// Move-only C++20 void coroutine task managed by DetLoom's deterministic scheduler.
// Starts suspended; can be scheduled as a root/spawned host task OR co_awaited from another coroutine.
class Task {
public:
    struct promise_type : detail::CancellablePromise<promise_type> {
        std::coroutine_handle<> continuation = nullptr;
        std::exception_ptr exception;

        Task get_return_object() noexcept {
            return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                if (h.promise().continuation) {
                    return h.promise().continuation;
                }
                return std::noop_coroutine();
            }
            void await_resume() const noexcept {}
        };

        FinalAwaiter final_suspend() noexcept { return {}; }
        void return_void() noexcept {}

        void unhandled_exception() {
            if (continuation) {
                exception = std::current_exception();
            } else {
                throw;
            }
        }
    };

    using handle_type = std::coroutine_handle<promise_type>;

    Task() noexcept = default;
    explicit Task(handle_type h) noexcept : handle_(h) {}

    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

    Task(Task&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    Task& operator=(Task&& other) noexcept {
        if (this != &other) {
            if (handle_) handle_.destroy();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    ~Task() {
        if (handle_) handle_.destroy();
    }

    void set_cancel_hook(CancelHookSlot slot) {
        if (!handle_ || !slot) return;
        handle_.promise().install_cancel_hook(slot);
    }

    handle_type handle() const noexcept { return handle_; }
    bool done() const noexcept { return !handle_ || handle_.done(); }

    void resume() const {
        if (handle_ && !handle_.done()) {
            handle_.resume();
        }
    }

    bool await_ready() const noexcept { return !handle_ || handle_.done(); }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) noexcept {
        handle_.promise().continuation = awaiting;
        return handle_;
    }
    void await_resume() {
        if (handle_ && handle_.promise().exception) {
            std::rethrow_exception(handle_.promise().exception);
        }
    }

private:
    handle_type handle_ = nullptr;
};

// Move-only C++20 value-returning coroutine task with symmetric transfer, exception propagation,
// and automatic cancellation propagation to inner DetLoom awaiters (e.g. rpc::recv_rpc in when_any).
template <typename T>
class ValueTask {
public:
    using CancelBridge = detail::CancelBridge;
    struct promise_type : detail::CancellablePromise<promise_type> {
        std::optional<T> value;
        std::exception_ptr exception;
        std::coroutine_handle<> continuation = nullptr;

        ValueTask get_return_object() noexcept {
            return ValueTask{std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                if (h.promise().continuation) {
                    return h.promise().continuation;
                }
                return std::noop_coroutine();
            }
            void await_resume() const noexcept {}
        };

        FinalAwaiter final_suspend() noexcept { return {}; }

        template <typename U>
        void return_value(U&& v) {
            value.emplace(std::forward<U>(v));
        }

        void unhandled_exception() noexcept {
            exception = std::current_exception();
        }
    };

    using handle_type = std::coroutine_handle<promise_type>;

    ValueTask() noexcept = default;
    explicit ValueTask(handle_type h) noexcept : handle_(h) {}

    ValueTask(const ValueTask&) = delete;
    ValueTask& operator=(const ValueTask&) = delete;

    ValueTask(ValueTask&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    ValueTask& operator=(ValueTask&& other) noexcept {
        if (this != &other) {
            if (handle_) handle_.destroy();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    ~ValueTask() {
        if (handle_) handle_.destroy();
    }

    void set_cancel_hook(CancelHookSlot slot) {
        if (!handle_ || !slot) return;
        handle_.promise().install_cancel_hook(slot);
    }

    bool done() const noexcept { return !handle_ || handle_.done(); }

    bool await_ready() const noexcept { return !handle_ || handle_.done(); }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) noexcept {
        handle_.promise().continuation = awaiting;
        return handle_;
    }
    T await_resume() {
        if (!handle_) {
            throw std::logic_error("DetLoom ValueTask: cannot co_await an empty or moved-from ValueTask");
        }
        auto& p = handle_.promise();
        if (p.exception) {
            std::rethrow_exception(p.exception);
        }
        return std::move(*p.value);
    }

private:
    handle_type handle_ = nullptr;
};

} // namespace detloom

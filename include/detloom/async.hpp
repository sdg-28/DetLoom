#pragma once

#include "detloom/scheduler.hpp"
#include "detloom/task.hpp"
#include "detloom/time.hpp"

#include <algorithm>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace detloom {

// Cooperative single-threaded cancellation token safe for use across host coroutines.
// Automatically prunes callbacks belonging to crashed hosts so shared tokens never leak.
class CancellationToken {
public:
    CancellationToken() : state_(std::make_shared<State>()) {}

    void cancel() {
        if (state_->cancelled) return;
        state_->cancelled = true;
        auto cbs = std::move(state_->callbacks);
        state_->callbacks.clear();
        for (auto& entry : cbs) {
            if (entry.has_host) {
                auto a = entry.host_alive.lock();
                if (!a || !*a) continue;
            }
            if (entry.cb) entry.cb();
        }
    }

    bool is_cancelled() const noexcept { return state_->cancelled; }

    size_t pending_callbacks() const noexcept {
        size_t live = 0;
        for (const auto& entry : state_->callbacks) {
            if (entry.has_host) {
                auto a = entry.host_alive.lock();
                if (!a || !*a) continue;
            }
            ++live;
        }
        return live;
    }

    void on_cancel(std::function<void()> cb) {
        if (state_->cancelled) {
            if (cb) cb();
            return;
        }
        state_->prune_dead();
        const uint64_t id = state_->next_cb_id++;
        state_->callbacks.push_back(CallbackEntry{id, false, {}, std::move(cb)});
    }

private:
    struct CallbackEntry {
        uint64_t id = 0;
        bool has_host = false;
        std::weak_ptr<bool> host_alive;
        std::function<void()> cb;
    };

    struct State {
        bool cancelled = false;
        uint64_t next_cb_id = 1;
        std::vector<CallbackEntry> callbacks;

        void prune_dead() {
            callbacks.erase(std::remove_if(callbacks.begin(), callbacks.end(),
                                           [](const CallbackEntry& e) {
                                               if (!e.has_host) return false;
                                               auto a = e.host_alive.lock();
                                               return !a || !*a;
                                           }),
                            callbacks.end());
        }
    };
    std::shared_ptr<State> state_;

public:
    struct WaitAwaiter {
        std::shared_ptr<State> state;
        Scheduler* scheduler = nullptr;
        std::string host_name;
        std::weak_ptr<bool> host_alive;
        std::optional<Duration> timeout;
        bool cancelled = false;
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() noexcept {
            if (state && state->cancelled) {
                cancelled = true;
                return true;
            }
            return false;
        }

        void await_suspend(std::coroutine_handle<> h) {
            auto satisfied = std::make_shared<bool>(false);
            auto timer_id = std::make_shared<EventId>(0);
            bool* out_cancelled = &cancelled;
            Scheduler* sched = scheduler;
            std::string hname = host_name;
            auto alive = host_alive;
            auto try_claim = race_ctx.try_claim;
            uint64_t cb_id = 0;

            auto cb = [sched, hname, alive, satisfied, timer_id, out_cancelled, try_claim, h]() {
                if (*satisfied) return;
                auto a = alive.lock();
                if (!a || !*a) {
                    *satisfied = true;
                    return;
                }
                if (try_claim && !try_claim()) {
                    *satisfied = true;
                    if (sched && *timer_id != 0) sched->cancel_event(*timer_id);
                    return;
                }
                *satisfied = true;
                if (sched && *timer_id != 0) sched->cancel_event(*timer_id);
                *out_cancelled = true;
                if (sched) {
                    sched->schedule_host_now(hname, [alive, h]() {
                        if (auto al = alive.lock(); al && *al) h.resume();
                    });
                } else {
                    h.resume();
                }
            };

            if (state) {
                if (state->cancelled) {
                    cb();
                    return;
                }
                state->prune_dead();
                cb_id = state->next_cb_id++;
                state->callbacks.push_back(CallbackEntry{cb_id, true, alive, std::move(cb)});
            }

            auto weak_state = std::weak_ptr<State>(state);
            auto erase_cb = [weak_state, cb_id]() {
                if (cb_id == 0) return;
                if (auto st = weak_state.lock()) {
                    auto& q = st->callbacks;
                    q.erase(std::remove_if(q.begin(), q.end(),
                                           [cb_id](const CallbackEntry& entry) { return entry.id == cb_id; }),
                            q.end());
                }
            };

            if (race_ctx.cancel_slot) {
                *race_ctx.cancel_slot = [erase_cb, sched, hname, alive, satisfied, timer_id, h]() {
                    if (*satisfied) return;
                    *satisfied = true;
                    if (sched && *timer_id != 0) sched->cancel_event(*timer_id);
                    erase_cb();
                    if (sched) {
                        sched->schedule_host_now(hname, [alive, h]() {
                            if (auto a = alive.lock(); a && *a) h.resume();
                        });
                    }
                };
            }

            if (timeout.has_value() && scheduler) {
                *timer_id = scheduler->schedule_host_after(
                    host_name, *timeout, [erase_cb, alive, satisfied, try_claim, h]() {
                        if (*satisfied) return;
                        if (try_claim && !try_claim()) {
                            *satisfied = true;
                            erase_cb();
                            return;
                        }
                        *satisfied = true;
                        erase_cb();
                        if (auto a = alive.lock(); a && *a) h.resume();
                    });
            }
        }

        bool await_resume() const noexcept { return cancelled; }
    };

    // Coroutine awaitable that completes with true on cancel() or false on timeout.
    WaitAwaiter wait(Scheduler* scheduler, std::string host_name, std::weak_ptr<bool> host_alive,
                     std::optional<Duration> timeout = std::nullopt) const {
        return WaitAwaiter{state_, scheduler, std::move(host_name), std::move(host_alive), timeout, false, {}};
    }
};

// Host-local bounded FIFO channel eliminating short-timeout polling loops.
// Intended for coroutines executing on the bound host (scheduling/alive checks use host_name_).
template <typename T>
class Channel : public std::enable_shared_from_this<Channel<T>> {
public:
    explicit Channel(Scheduler* scheduler,
                     std::string host_name,
                     std::weak_ptr<bool> host_alive,
                     size_t capacity = 64)
        : scheduler_(scheduler),
          host_name_(std::move(host_name)),
          host_alive_(std::move(host_alive)),
          capacity_(capacity == 0 ? 1 : capacity) {}

    bool is_closed() const noexcept { return closed_; }
    size_t size() const noexcept { return queue_.size(); }
    bool empty() const noexcept { return queue_.empty(); }
    size_t capacity() const noexcept { return capacity_; }
    size_t pending_send_waiters() const noexcept { return send_waiters_.size(); }
    size_t pending_recv_waiters() const noexcept { return recv_waiters_.size(); }

    // Non-blocking send; returns false if full or closed.
    bool try_send(T value) {
        return try_send_ref(value);
    }

    // Non-blocking receive; returns std::nullopt if empty.
    std::optional<T> try_recv() {
        if (queue_.empty()) return std::nullopt;
        T val = std::move(queue_.front());
        queue_.pop_front();
        wake_one_sender();
        return val;
    }

    void close() {
        if (closed_) return;
        closed_ = true;
        while (!recv_waiters_.empty()) {
            auto w = std::move(recv_waiters_.front());
            recv_waiters_.pop_front();
            if (*w.satisfied) continue;
            auto alive = w.host_alive.lock();
            if (!alive || !*alive) {
                *w.satisfied = true;
                continue;
            }
            if (w.try_claim && !w.try_claim()) {
                *w.satisfied = true;
                cancel_timer(w.timer_id);
                continue;
            }
            *w.satisfied = true;
            cancel_timer(w.timer_id);
            if (w.out_slot) *w.out_slot = std::nullopt;
            resume_host(w.host_alive, w.handle);
        }
        while (!send_waiters_.empty()) {
            auto w = std::move(send_waiters_.front());
            send_waiters_.pop_front();
            if (*w.satisfied) continue;
            auto alive = w.host_alive.lock();
            if (!alive || !*alive) {
                *w.satisfied = true;
                continue;
            }
            if (w.try_claim && !w.try_claim()) {
                *w.satisfied = true;
                cancel_timer(w.timer_id);
                continue;
            }
            *w.satisfied = true;
            cancel_timer(w.timer_id);
            if (w.out_ok) *w.out_ok = false;
            resume_host(w.host_alive, w.handle);
        }
    }

    struct SendAwaiter {
        std::shared_ptr<Channel<T>> ch;
        T value;
        std::optional<Duration> timeout;
        bool ok = false;
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() noexcept {
            if (!ch || ch->closed_) {
                ok = false;
                return true;
            }
            if (ch->try_send_ref(value)) {
                ok = true;
                return true;
            }
            return false;
        }

        void await_suspend(std::coroutine_handle<> h) {
            auto satisfied = std::make_shared<bool>(false);
            auto timer_id = std::make_shared<EventId>(0);
            auto try_claim = race_ctx.try_claim;
            ch->send_waiters_.push_back(SendWaiter{
                ch->host_alive_, h, satisfied, timer_id, std::move(value), &ok, try_claim
            });
            auto weak_ch = std::weak_ptr<Channel<T>>(ch);
            auto alive = ch->host_alive_;
            auto erase_waiter = [weak_ch, satisfied]() {
                if (auto self = weak_ch.lock()) {
                    auto& q = self->send_waiters_;
                    q.erase(std::remove_if(q.begin(), q.end(),
                                           [&](const SendWaiter& w) { return w.satisfied == satisfied; }),
                            q.end());
                }
            };
            if (race_ctx.cancel_slot) {
                Scheduler* sched = ch->scheduler_;
                std::string hname = ch->host_name_;
                *race_ctx.cancel_slot = [erase_waiter, sched, hname, alive, satisfied, timer_id, h]() {
                    if (*satisfied) return;
                    *satisfied = true;
                    if (sched && *timer_id != 0) sched->cancel_event(*timer_id);
                    erase_waiter();
                    if (sched) {
                        sched->schedule_host_now(hname, [alive, h]() {
                            if (auto a = alive.lock(); a && *a) h.resume();
                        });
                    }
                };
            }
            if (timeout.has_value() && ch->scheduler_) {
                *timer_id = ch->scheduler_->schedule_host_after(
                    ch->host_name_, *timeout, [erase_waiter, alive, satisfied, try_claim, h]() {
                        if (*satisfied) return;
                        if (try_claim && !try_claim()) {
                            *satisfied = true;
                            erase_waiter();
                            return;
                        }
                        *satisfied = true;
                        erase_waiter();
                        if (auto a = alive.lock(); a && *a) {
                            h.resume();
                        }
                    });
            }
        }

        bool await_resume() noexcept { return ok; }
    };

    struct RecvAwaiter {
        std::shared_ptr<Channel<T>> ch;
        std::optional<Duration> timeout;
        std::optional<T> result;
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() noexcept {
            if (!ch) {
                result = std::nullopt;
                return true;
            }
            if (auto v = ch->try_recv(); v.has_value()) {
                result = std::move(v);
                return true;
            }
            if (ch->closed_) {
                result = std::nullopt;
                return true;
            }
            return false;
        }

        void await_suspend(std::coroutine_handle<> h) {
            auto satisfied = std::make_shared<bool>(false);
            auto timer_id = std::make_shared<EventId>(0);
            auto try_claim = race_ctx.try_claim;
            ch->recv_waiters_.push_back(RecvWaiter{
                ch->host_alive_, h, satisfied, timer_id, &result, try_claim
            });
            auto weak_ch = std::weak_ptr<Channel<T>>(ch);
            auto alive = ch->host_alive_;
            auto erase_waiter = [weak_ch, satisfied]() {
                if (auto self = weak_ch.lock()) {
                    auto& q = self->recv_waiters_;
                    q.erase(std::remove_if(q.begin(), q.end(),
                                           [&](const RecvWaiter& w) { return w.satisfied == satisfied; }),
                            q.end());
                }
            };
            if (race_ctx.cancel_slot) {
                Scheduler* sched = ch->scheduler_;
                std::string hname = ch->host_name_;
                *race_ctx.cancel_slot = [erase_waiter, sched, hname, alive, satisfied, timer_id, h]() {
                    if (*satisfied) return;
                    *satisfied = true;
                    if (sched && *timer_id != 0) sched->cancel_event(*timer_id);
                    erase_waiter();
                    if (sched) {
                        sched->schedule_host_now(hname, [alive, h]() {
                            if (auto a = alive.lock(); a && *a) h.resume();
                        });
                    }
                };
            }
            if (timeout.has_value() && ch->scheduler_) {
                *timer_id = ch->scheduler_->schedule_host_after(
                    ch->host_name_, *timeout, [erase_waiter, alive, satisfied, try_claim, h]() {
                        if (*satisfied) return;
                        if (try_claim && !try_claim()) {
                            *satisfied = true;
                            erase_waiter();
                            return;
                        }
                        *satisfied = true;
                        erase_waiter();
                        if (auto a = alive.lock(); a && *a) {
                            h.resume();
                        }
                    });
            }
        }

        std::optional<T> await_resume() noexcept { return std::move(result); }
    };

    SendAwaiter send(T value, std::optional<Duration> timeout = std::nullopt) {
        return SendAwaiter{this->shared_from_this(), std::move(value), timeout, false, {}};
    }

    RecvAwaiter recv(std::optional<Duration> timeout = std::nullopt) {
        return RecvAwaiter{this->shared_from_this(), timeout, std::nullopt, {}};
    }

private:
    struct SendWaiter {
        std::weak_ptr<bool> host_alive;
        std::coroutine_handle<> handle = nullptr;
        std::shared_ptr<bool> satisfied;
        std::shared_ptr<EventId> timer_id;
        T value;
        bool* out_ok = nullptr;
        RaceClaimFn try_claim;
    };

    struct RecvWaiter {
        std::weak_ptr<bool> host_alive;
        std::coroutine_handle<> handle = nullptr;
        std::shared_ptr<bool> satisfied;
        std::shared_ptr<EventId> timer_id;
        std::optional<T>* out_slot = nullptr;
        RaceClaimFn try_claim;
    };

    void cancel_timer(const std::shared_ptr<EventId>& tid) {
        if (scheduler_ && tid && *tid != 0) {
            scheduler_->cancel_event(*tid);
            *tid = 0;
        }
    }

    // Moves from value only on success so SendAwaiter retains its payload when blocking,
    // and checks `try_claim()` synchronously BEFORE consuming `value` so `when_any` never drops messages.
    bool try_send_ref(T& value) {
        if (closed_) return false;
        while (!recv_waiters_.empty()) {
            auto w = std::move(recv_waiters_.front());
            recv_waiters_.pop_front();
            if (*w.satisfied) continue;
            auto alive = w.host_alive.lock();
            if (!alive || !*alive) {
                *w.satisfied = true;
                continue;
            }
            if (w.try_claim && !w.try_claim()) {
                *w.satisfied = true;
                cancel_timer(w.timer_id);
                continue;
            }
            *w.satisfied = true;
            cancel_timer(w.timer_id);
            if (w.out_slot) *w.out_slot = std::move(value);
            resume_host(w.host_alive, w.handle);
            return true;
        }
        if (queue_.size() >= capacity_) return false;
        queue_.push_back(std::move(value));
        return true;
    }

    void resume_host(std::weak_ptr<bool> alive, std::coroutine_handle<> h) {
        if (!scheduler_) return;
        scheduler_->schedule_host_now(host_name_, [alive, h]() {
            if (auto a = alive.lock(); a && *a) {
                h.resume();
            }
        });
    }

    void wake_one_sender() {
        while (!send_waiters_.empty() && queue_.size() < capacity_) {
            auto w = std::move(send_waiters_.front());
            send_waiters_.pop_front();
            if (*w.satisfied) continue;
            auto alive = w.host_alive.lock();
            if (!alive || !*alive) {
                *w.satisfied = true;
                continue;
            }
            if (w.try_claim && !w.try_claim()) {
                *w.satisfied = true;
                cancel_timer(w.timer_id);
                continue;
            }
            *w.satisfied = true;
            cancel_timer(w.timer_id);
            queue_.push_back(std::move(w.value));
            if (w.out_ok) *w.out_ok = true;
            resume_host(w.host_alive, w.handle);
            break;
        }
    }

    Scheduler* scheduler_ = nullptr;
    std::string host_name_;
    std::weak_ptr<bool> host_alive_;
    size_t capacity_ = 64;
    bool closed_ = false;
    std::deque<T> queue_;
    std::deque<SendWaiter> send_waiters_;
    std::deque<RecvWaiter> recv_waiters_;
};

// Lightweight host-local auto-reset event / notifier (wake one or all waiting coroutines).
// If no live claiming waiter is queued when notified, a single permit is latched until consumed by wait().
class Notify : public std::enable_shared_from_this<Notify> {
public:
    Notify(Scheduler* scheduler, std::string host_name, std::weak_ptr<bool> host_alive)
        : scheduler_(scheduler), host_name_(std::move(host_name)), host_alive_(std::move(host_alive)) {}

    size_t pending_waiters() const noexcept { return waiters_.size(); }

    void notify_one() {
        if (notified_) return;
        while (!waiters_.empty()) {
            auto w = std::move(waiters_.front());
            waiters_.pop_front();
            if (*w.satisfied) continue;
            auto alive = w.host_alive.lock();
            if (!alive || !*alive) {
                *w.satisfied = true;
                continue;
            }
            if (w.try_claim && !w.try_claim()) {
                *w.satisfied = true;
                cancel_timer(w.timer_id);
                continue;
            }
            *w.satisfied = true;
            cancel_timer(w.timer_id);
            if (w.out_ok) *w.out_ok = true;
            if (scheduler_) {
                scheduler_->schedule_host_now(host_name_, [alive_weak = w.host_alive, h = w.handle]() {
                    if (auto a = alive_weak.lock(); a && *a) h.resume();
                });
            }
            return;
        }
        notified_ = true;
    }

    void notify_all() {
        size_t woken = 0;
        while (!waiters_.empty()) {
            auto w = std::move(waiters_.front());
            waiters_.pop_front();
            if (*w.satisfied) continue;
            auto alive = w.host_alive.lock();
            if (!alive || !*alive) {
                *w.satisfied = true;
                continue;
            }
            if (w.try_claim && !w.try_claim()) {
                *w.satisfied = true;
                cancel_timer(w.timer_id);
                continue;
            }
            *w.satisfied = true;
            cancel_timer(w.timer_id);
            if (w.out_ok) *w.out_ok = true;
            if (scheduler_) {
                scheduler_->schedule_host_now(host_name_, [alive_weak = w.host_alive, h = w.handle]() {
                    if (auto a = alive_weak.lock(); a && *a) h.resume();
                });
            }
            ++woken;
        }
        notified_ = (woken == 0);
    }

    struct WaitAwaiter {
        std::shared_ptr<Notify> n;
        std::optional<Duration> timeout;
        bool ok = false;
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() noexcept {
            if (!n) return true;
            if (n->notified_) {
                n->notified_ = false;
                ok = true;
                return true;
            }
            return false;
        }

        void await_suspend(std::coroutine_handle<> h) {
            auto satisfied = std::make_shared<bool>(false);
            auto timer_id = std::make_shared<EventId>(0);
            auto try_claim = race_ctx.try_claim;
            n->waiters_.push_back(Waiter{n->host_alive_, h, satisfied, timer_id, &ok, try_claim});
            auto weak_n = std::weak_ptr<Notify>(n);
            auto alive = n->host_alive_;
            auto erase_waiter = [weak_n, satisfied]() {
                if (auto self = weak_n.lock()) {
                    auto& q = self->waiters_;
                    q.erase(std::remove_if(q.begin(), q.end(),
                                           [&](const Waiter& w) { return w.satisfied == satisfied; }),
                            q.end());
                }
            };
            if (race_ctx.cancel_slot) {
                Scheduler* sched = n->scheduler_;
                std::string hname = n->host_name_;
                *race_ctx.cancel_slot = [erase_waiter, sched, hname, alive, satisfied, timer_id, h]() {
                    if (*satisfied) return;
                    *satisfied = true;
                    if (sched && *timer_id != 0) sched->cancel_event(*timer_id);
                    erase_waiter();
                    if (sched) {
                        sched->schedule_host_now(hname, [alive, h]() {
                            if (auto a = alive.lock(); a && *a) h.resume();
                        });
                    }
                };
            }
            if (timeout.has_value() && n->scheduler_) {
                *timer_id = n->scheduler_->schedule_host_after(
                    n->host_name_, *timeout, [erase_waiter, alive, satisfied, try_claim, h]() {
                        if (*satisfied) return;
                        if (try_claim && !try_claim()) {
                            *satisfied = true;
                            erase_waiter();
                            return;
                        }
                        *satisfied = true;
                        erase_waiter();
                        if (auto a = alive.lock(); a && *a) h.resume();
                    });
            }
        }

        bool await_resume() noexcept { return ok; }
    };

    WaitAwaiter wait(std::optional<Duration> timeout = std::nullopt) {
        return WaitAwaiter{this->shared_from_this(), timeout, false, {}};
    }

private:
    struct Waiter {
        std::weak_ptr<bool> host_alive;
        std::coroutine_handle<> handle = nullptr;
        std::shared_ptr<bool> satisfied;
        std::shared_ptr<EventId> timer_id;
        bool* out_ok = nullptr;
        RaceClaimFn try_claim;
    };

    void cancel_timer(const std::shared_ptr<EventId>& tid) {
        if (scheduler_ && tid && *tid != 0) {
            scheduler_->cancel_event(*tid);
            *tid = 0;
        }
    }

    Scheduler* scheduler_ = nullptr;
    std::string host_name_;
    std::weak_ptr<bool> host_alive_;
    bool notified_ = false;
    std::deque<Waiter> waiters_;
};

namespace detail {

template <typename A>
using raw_await_result_t = decltype(std::declval<A&>().await_resume());

template <typename A>
using variant_elem_t = std::conditional_t<std::is_void_v<raw_await_result_t<A>>,
                                          std::monostate,
                                          std::decay_t<raw_await_result_t<A>>>;

template <typename VariantT>
struct WhenAnyState {
    Scheduler* scheduler = nullptr;
    std::string host_name;
    std::weak_ptr<bool> host_alive;
    std::coroutine_handle<> parent = nullptr;
    bool completed = false;
    size_t winner_index = std::numeric_limits<size_t>::max();
    std::optional<VariantT> winner;
    std::exception_ptr exception;
    std::vector<CancelHookSlot> cancel_slots;

    // Atomically claims the win for `idx` and synchronously cancels all losing branches.
    bool try_claim(size_t idx) {
        if (completed) return false;
        completed = true;
        winner_index = idx;
        cancel_losers(idx);
        return true;
    }

    void cancel_losers(size_t winner_idx) {
        for (size_t i = 0; i < cancel_slots.size(); ++i) {
            if (i == winner_idx) continue;
            auto& slot = cancel_slots[i];
            if (slot && *slot) {
                auto fn = std::move(*slot);
                fn();
            }
        }
    }

    void resume_parent() {
        if (!parent) return;
        auto h = std::exchange(parent, nullptr);
        if (scheduler) {
            scheduler->schedule_host_now(host_name, [alive = host_alive, h]() {
                if (auto a = alive.lock(); a && *a) h.resume();
            });
        } else if (auto a = host_alive.lock(); a && *a) {
            h.resume();
        }
    }
};

template <size_t I, typename VariantT, typename Awaitable>
Task when_any_branch(std::shared_ptr<WhenAnyState<VariantT>> state, Awaitable aw) {
    if (state->completed) {
        co_return;
    }
    if constexpr (HasRaceContext<Awaitable>) {
        if (I < state->cancel_slots.size() && state->cancel_slots[I]) {
            aw.set_race_context(RaceContext{
                state->cancel_slots[I],
                [state]() -> bool { return state->try_claim(I); }
            });
        }
    } else if constexpr (HasCancelHook<Awaitable>) {
        if (I < state->cancel_slots.size() && state->cancel_slots[I]) {
            aw.set_cancel_hook(state->cancel_slots[I]);
        }
    }
    try {
        if constexpr (std::is_void_v<raw_await_result_t<Awaitable>>) {
            co_await std::move(aw);
            if (!state->completed) {
                state->try_claim(I);
            }
            if (state->winner_index == I && !state->winner.has_value() && !state->exception) {
                state->winner.emplace(std::in_place_index<I>, std::monostate{});
                state->resume_parent();
            }
        } else {
            auto res = co_await std::move(aw);
            if (!state->completed) {
                state->try_claim(I);
            }
            if (state->winner_index == I && !state->winner.has_value() && !state->exception) {
                state->winner.emplace(std::in_place_index<I>, std::move(res));
                state->resume_parent();
            }
        }
    } catch (...) {
        if (!state->completed) {
            state->try_claim(I);
        }
        if (state->winner_index == I && !state->winner.has_value() && !state->exception) {
            state->exception = std::current_exception();
            state->resume_parent();
        }
    }
}

template <typename HostCtx, typename... Awaitables>
struct WhenAnyAwaiter {
    using VariantT = std::variant<variant_elem_t<Awaitables>...>;

    HostCtx* ctx = nullptr;
    std::tuple<std::decay_t<Awaitables>...> awaitables;
    std::shared_ptr<WhenAnyState<VariantT>> state;

    bool await_ready() const noexcept { return false; }

    template <size_t... Is>
    void launch_all(std::index_sequence<Is...>) {
        (ctx->spawn(when_any_branch<Is, VariantT>(state, std::move(std::get<Is>(awaitables)))), ...);
    }

    void await_suspend(std::coroutine_handle<> h) {
        state = std::make_shared<WhenAnyState<VariantT>>();
        state->scheduler = ctx->scheduler();
        state->host_name = ctx->name();
        state->host_alive = ctx->alive_flag();
        state->parent = h;
        state->cancel_slots.resize(sizeof...(Awaitables));
        for (auto& slot : state->cancel_slots) {
            slot = std::make_shared<std::function<void()>>();
        }
        launch_all(std::index_sequence_for<Awaitables...>{});
    }

    VariantT await_resume() {
        if (state->exception) {
            std::rethrow_exception(state->exception);
        }
        return std::move(*state->winner);
    }
};

} // namespace detail

// Cancellation-safe select across multiple awaitables on the same host.
// Uses synchronous race-winner claiming (`try_claim`) BEFORE consuming messages so same-tick
// races (I/O vs timeout, dual-channel push, host pause/resume) never drop delivered messages.
// Also propagates cancellation through `ValueTask<T>` (e.g., `rpc::recv_rpc`).
template <typename HostCtx, typename... Awaitables>
auto when_any(HostCtx& ctx, Awaitables&&... awaitables) {
    static_assert(sizeof...(Awaitables) >= 1, "when_any requires at least one awaitable");
    return detail::WhenAnyAwaiter<HostCtx, std::decay_t<Awaitables>...>{
        &ctx,
        std::tuple<std::decay_t<Awaitables>...>(std::forward<Awaitables>(awaitables)...),
        nullptr
    };
}

} // namespace detloom

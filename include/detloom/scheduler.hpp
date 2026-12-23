#pragma once

#include "detloom/time.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace detloom {

// Unique monotonic identifier for scheduled events (0 = invalid / none).
using EventId = uint64_t;

// Single-threaded deterministic discrete-event scheduler.
// Strictly ordered by (fire_at_ns, sequence_id) for total deterministic ordering.
// Supports per-host pause/resume gating (simulating GC pauses / SIGSTOP gray failures)
// and O(log N) cancellation, including while an event is deferred.
class Scheduler {
public:
    struct Event {
        TimePoint fire_at = TimePoint::epoch();
        uint64_t seq = 0;
        std::string host; // Empty for global/network/simulator events; host name for host-owned callbacks
        std::function<void()> callback;
    };

    struct EventGreater {
        bool operator()(const Event& a, const Event& b) const noexcept {
            if (a.fire_at.ns != b.fire_at.ns) {
                return a.fire_at.ns > b.fire_at.ns;
            }
            return a.seq > b.seq;
        }
    };

    TimePoint now() const noexcept { return now_; }

    // Deferred events are not runnable until their host resumes.
    bool empty() const noexcept { return queue_.empty(); }
    size_t pending_count() const noexcept { return queue_.size(); }

    uint64_t executed_count() const noexcept { return executed_; }

    EventId schedule_at(TimePoint when, std::function<void()> cb) {
        return schedule_host_at({}, when, std::move(cb));
    }

    EventId schedule_after(Duration delay, std::function<void()> cb) {
        if (delay.ns < 0) {
            delay = Duration::zero();
        }
        return schedule_at(now_ + delay, std::move(cb));
    }

    EventId schedule_now(std::function<void()> cb) {
        return schedule_at(now_, std::move(cb));
    }

    EventId schedule_host_at(std::string host, TimePoint when, std::function<void()> cb) {
        if (when.ns < now_.ns) {
            when = now_;
        }
        const EventId id = next_seq_++;
        events_.emplace(id, Event{when, id, std::move(host), std::move(cb)});
        queue_.emplace(Order{when, id}, id);
        return id;
    }

    EventId schedule_host_after(std::string host, Duration delay, std::function<void()> cb) {
        if (delay.ns < 0) {
            delay = Duration::zero();
        }
        return schedule_host_at(std::move(host), now_ + delay, std::move(cb));
    }

    EventId schedule_host_now(std::string host, std::function<void()> cb) {
        return schedule_host_at(std::move(host), now_, std::move(cb));
    }

    // A stable ID identifies the original callback. Its dispatch order may
    // change on resume. Cancelling an expired ID is harmless.
    void cancel_event(EventId id) {
        auto it = events_.find(id);
        if (it == events_.end()) return;
        const auto& ev = it->second;
        if (ev.seq != 0) queue_.erase({ev.fire_at, ev.seq});
        events_.erase(it);
    }

    void pause_host(const std::string& host) {
        if (!host.empty()) {
            paused_hosts_.insert(host);
        }
    }

    void resume_host(const std::string& host) {
        if (paused_hosts_.erase(host) == 0) return;
        auto deferred = deferred_.extract(host);
        if (deferred.empty()) return;
        for (EventId id : deferred.mapped()) {
            auto it = events_.find(id);
            if (it == events_.end()) continue; // cancelled during pause
            auto& ev = it->second;
            ev.fire_at = now_;
            ev.seq = next_seq_++;
            queue_.emplace(Order{ev.fire_at, ev.seq}, id);
        }
    }

    void clear_paused_host(const std::string& host) {
        paused_hosts_.erase(host);
        auto deferred = deferred_.extract(host);
        if (deferred.empty()) return;
        for (EventId id : deferred.mapped()) events_.erase(id);
    }

    bool is_host_paused(const std::string& host) const {
        return paused_hosts_.find(host) != paused_hosts_.end();
    }

    // Pops and executes the next non-cancelled event if its timestamp <= max_time.
    // Advances `now_` monotonically to `max_time` when no earlier event remains (never backward).
    bool step(TimePoint max_time) {
        if (max_time.ns < now_.ns) {
            return false;
        }
        if (queue_.empty() || queue_.begin()->first.first > max_time) {
            now_ = max_time;
            return false;
        }
        dispatch_top();
        return true;
    }

    bool step_next() {
        if (queue_.empty()) return false;
        dispatch_top();
        return true;
    }

    void reset() {
        queue_.clear();
        events_.clear();
        paused_hosts_.clear();
        deferred_.clear();
        now_ = TimePoint::epoch();
        // Do not recycle outstanding IDs held by callers across reset().
        executed_ = 0;
    }

private:
    using Order = std::pair<TimePoint, uint64_t>;

    void dispatch_top() {
        const EventId id = queue_.begin()->second;
        queue_.erase(queue_.begin());
        auto it = events_.find(id);
        auto& ev = it->second;
        now_ = ev.fire_at;
        if (!ev.host.empty() && paused_hosts_.contains(ev.host)) {
            ev.seq = 0; // deferred, no active queue key
            deferred_[ev.host].push_back(id);
            return;
        }
        auto cb = std::move(ev.callback);
        events_.erase(it);
        ++executed_;
        if (cb) cb();
    }

    TimePoint now_ = TimePoint::epoch();
    uint64_t next_seq_ = 1;
    uint64_t executed_ = 0;
    std::map<Order, EventId> queue_;
    std::map<EventId, Event> events_;
    std::set<std::string> paused_hosts_;
    std::map<std::string, std::vector<EventId>> deferred_;
};

} // namespace detloom

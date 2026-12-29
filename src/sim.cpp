#include "detloom/sim.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <limits>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace detloom {

// Single definition of the per-thread failpoint binding stack (declared in failpoint.hpp).
namespace failpoint_detail {
thread_local std::vector<std::shared_ptr<BindingState>> g_tl_stack;
} // namespace failpoint_detail

// ========================== UdpSocket ==========================

bool UdpSocket::RecvAwaiter::await_ready() noexcept {
    if (!sock || sock->closed_) {
        result = std::nullopt;
        return true;
    }
    if (!sock->rx_queue_.empty()) {
        result = std::move(sock->rx_queue_.front());
        sock->rx_queue_.pop_front();
        return true;
    }
    return false;
}

void UdpSocket::RecvAwaiter::await_suspend(std::coroutine_handle<> h) {
    if (sock->waiter_.has_value() && !*sock->waiter_->satisfied) {
        throw std::logic_error("DetLoom: concurrent co_await recv_from on the same UdpSocket");
    }
    auto satisfied = std::make_shared<bool>(false);
    auto timer_id = std::make_shared<EventId>(0);
    auto try_claim = race_ctx.try_claim;
    sock->waiter_ = UdpSocket::Waiter{host_alive, h, satisfied, timer_id, &result, try_claim};

    if (race_ctx.cancel_slot) {
        auto weak_sock = std::weak_ptr<UdpSocket>(sock);
        auto alive_weak = host_alive;
        Scheduler* sched = sock->net_ ? &sock->net_->scheduler() : nullptr;
        std::string hname = sock->local_.host;
        *race_ctx.cancel_slot = [weak_sock, alive_weak, sched, hname, satisfied, timer_id, h]() {
            if (*satisfied) return;
            *satisfied = true;
            if (sched && *timer_id != 0) {
                sched->cancel_event(*timer_id);
                *timer_id = 0;
            }
            if (auto s = weak_sock.lock()) {
                if (s->waiter_.has_value() && s->waiter_->satisfied == satisfied) {
                    s->waiter_.reset();
                }
            }
            if (sched) {
                sched->schedule_host_now(hname, [alive_weak, h]() {
                    if (auto a = alive_weak.lock(); a && *a) h.resume();
                });
            }
        };
    }

    if (timeout.has_value() && sock->net_) {
        auto sock_ptr = sock;
        auto alive_weak = host_alive;
        *timer_id = sock->net_->scheduler().schedule_host_after(
            sock->local_.host, *timeout, [sock_ptr, alive_weak, satisfied, try_claim, h]() {
                if (*satisfied) return;
                if (try_claim && !try_claim()) {
                    *satisfied = true;
                    if (sock_ptr->waiter_.has_value() && sock_ptr->waiter_->satisfied == satisfied) {
                        sock_ptr->waiter_.reset();
                    }
                    return;
                }
                *satisfied = true;
                if (sock_ptr->waiter_.has_value() && sock_ptr->waiter_->satisfied == satisfied) {
                    sock_ptr->waiter_.reset();
                }
                if (auto a = alive_weak.lock(); a && *a) {
                    h.resume();
                }
            });
    }
}

std::optional<Packet> UdpSocket::RecvAwaiter::await_resume() noexcept {
    return std::move(result);
}

void UdpSocket::send_to(const std::string& dst_host, uint16_t dst_port, std::string payload) {
    if (closed_ || !net_) return;
    net_->send_udp(local_, Endpoint{dst_host, dst_port}, std::move(payload));
}

std::optional<Packet> UdpSocket::try_recv() {
    if (closed_ || rx_queue_.empty()) return std::nullopt;
    Packet p = std::move(rx_queue_.front());
    rx_queue_.pop_front();
    return p;
}

void UdpSocket::close() {
    if (closed_) return;
    closed_ = true;
    rx_queue_.clear();
    if (waiter_.has_value()) {
        auto w = std::move(*waiter_);
        waiter_.reset();
        if (!*w.satisfied) {
            if (net_ && w.timer_id && *w.timer_id != 0) {
                net_->scheduler().cancel_event(*w.timer_id);
                *w.timer_id = 0;
            }
            if (w.try_claim && !w.try_claim()) {
                *w.satisfied = true;
                return;
            }
            *w.satisfied = true;
            if (auto a = w.host_alive.lock(); a && *a) {
                if (w.out_slot) *w.out_slot = std::nullopt;
                if (net_) {
                    net_->scheduler().schedule_host_now(local_.host, [alive_weak = w.host_alive, h = w.handle]() {
                        if (auto a2 = alive_weak.lock(); a2 && *a2) {
                            h.resume();
                        }
                    });
                }
            }
        }
    }
}

void UdpSocket::deliver_packet(Packet pkt) {
    if (closed_) return;
    if (waiter_.has_value() && !*waiter_->satisfied) {
        auto w = std::move(*waiter_);
        waiter_.reset();
        auto a = w.host_alive.lock();
        if (!a || !*a) {
            *w.satisfied = true;
            rx_queue_.push_back(std::move(pkt));
            return;
        }
        if (w.try_claim && !w.try_claim()) {
            *w.satisfied = true;
            if (net_ && w.timer_id && *w.timer_id != 0) {
                net_->scheduler().cancel_event(*w.timer_id);
                *w.timer_id = 0;
            }
            rx_queue_.push_back(std::move(pkt));
            return;
        }
        *w.satisfied = true;
        if (net_ && w.timer_id && *w.timer_id != 0) {
            net_->scheduler().cancel_event(*w.timer_id);
            *w.timer_id = 0;
        }
        if (w.out_slot) {
            *w.out_slot = std::move(pkt);
        }
        if (net_) {
            net_->scheduler().schedule_host_now(local_.host, [alive_weak = w.host_alive, h = w.handle]() {
                if (auto a2 = alive_weak.lock(); a2 && *a2) {
                    h.resume();
                }
            });
        }
        return;
    }
    rx_queue_.push_back(std::move(pkt));
}

// ========================== Network ==========================

std::shared_ptr<UdpSocket> Network::bind_udp(const std::string& host, uint16_t port,
                                             std::weak_ptr<bool> host_alive) {
    Endpoint ep{host, port};
    auto sock = std::make_shared<UdpSocket>(this, ep, std::move(host_alive));
    sockets_[ep] = sock;
    return sock;
}

void Network::close_host_sockets(const std::string& host) {
    for (auto it = sockets_.begin(); it != sockets_.end(); ) {
        if (it->first.host == host) {
            if (auto s = it->second.lock()) {
                s->close();
            }
            it = sockets_.erase(it);
        } else {
            ++it;
        }
    }
}

void Network::partition_oneway(const std::string& from_host, const std::string& to_host) {
    blocked_links_.insert({from_host, to_host});
    trace_.record(scheduler_.now(), TraceKind::NetPartition, from_host, to_host, "oneway");
}

void Network::partition(const std::string& a, const std::string& b) {
    blocked_links_.insert({a, b});
    blocked_links_.insert({b, a});
    trace_.record(scheduler_.now(), TraceKind::NetPartition, a, b, "bidirectional");
}

void Network::heal_oneway(const std::string& from_host, const std::string& to_host) {
    blocked_links_.erase({from_host, to_host});
    trace_.record(scheduler_.now(), TraceKind::NetHeal, from_host, to_host, "oneway");
    if (on_heal_) on_heal_();
}

void Network::heal(const std::string& a, const std::string& b) {
    blocked_links_.erase({a, b});
    blocked_links_.erase({b, a});
    trace_.record(scheduler_.now(), TraceKind::NetHeal, a, b, "bidirectional");
    if (on_heal_) on_heal_();
}

void Network::heal_all() {
    blocked_links_.clear();
    trace_.record(scheduler_.now(), TraceKind::NetHeal, "*", "*", "all");
    if (on_heal_) on_heal_();
}

bool Network::is_partitioned(const std::string& from_host, const std::string& to_host) const {
    return blocked_links_.contains({from_host, to_host});
}

Duration Network::sample_latency() {
    Duration d = fault_cfg_.latency_dist.has_value()
                     ? sample_latency_dist(rng_, *fault_cfg_.latency_dist)
                     : rng_.duration_range(fault_cfg_.min_latency, fault_cfg_.max_latency);
    if (fault_cfg_.reorder_rate > 0.0 && rng_.chance(fault_cfg_.reorder_rate)) {
        d = d + rng_.duration_range(Duration::zero(), fault_cfg_.reorder_max_extra);
    }
    return d;
}

void Network::send_udp(const Endpoint& from, const Endpoint& to, std::string payload) {
    ++stats_.sent;
    const TimePoint sent_at = scheduler_.now();
    trace_.record(sent_at, TraceKind::NetSend, from.host, to.host,
                  "port=" + std::to_string(to.port) + " bytes=" + std::to_string(payload.size()) +
                  " hash=" + TraceLog::hex_hash(payload));

    if (is_partitioned(from.host, to.host)) {
        ++stats_.dropped_partition;
        trace_.record(sent_at, TraceKind::NetDrop, from.host, to.host, "partition");
        return;
    }

    if (fault_cfg_.drop_rate > 0.0 && rng_.chance(fault_cfg_.drop_rate)) {
        ++stats_.dropped_fault;
        trace_.record(sent_at, TraceKind::NetDrop, from.host, to.host, "fault_drop");
        return;
    }

    auto schedule_delivery = [this, from, to, sent_at](std::string body, Duration delay, bool is_dup) {
        if (is_dup) {
            ++stats_.duplicated;
            trace_.record(sent_at, TraceKind::NetDup, from.host, to.host,
                          "delay_ns=" + std::to_string(delay.ns));
        }
        scheduler_.schedule_after(delay, [this, from, to, sent_at, body = std::move(body)]() mutable {
            if (is_partitioned(from.host, to.host)) {
                ++stats_.dropped_partition;
                trace_.record(scheduler_.now(), TraceKind::NetDrop, from.host, to.host,
                              "partition_in_flight");
                return;
            }
            auto it = sockets_.find(to);
            if (it == sockets_.end()) {
                ++stats_.dropped_no_socket;
                return;
            }
            auto sock = it->second.lock();
            if (!sock || sock->is_closed()) {
                ++stats_.dropped_no_socket;
                return;
            }
            ++stats_.delivered;
            const TimePoint delivered_at = scheduler_.now();
            trace_.record(delivered_at, TraceKind::NetDeliver, from.host, to.host,
                          "port=" + std::to_string(to.port));
            sock->deliver_packet(Packet{from, to, std::move(body), sent_at, delivered_at});
        });
    };

    const TimePoint wire_done = reserve_link_tx(from.host, to.host, payload.size());
    const Duration wire_delay = wire_done - sent_at;
    const Duration primary_delay = wire_delay + sample_latency();
    const bool do_dup = (fault_cfg_.dup_rate > 0.0 && rng_.chance(fault_cfg_.dup_rate));
    if (do_dup) {
        std::string copy = payload;
        const TimePoint dup_wire_done = reserve_link_tx(from.host, to.host, copy.size());
        const Duration dup_delay = (dup_wire_done - sent_at) + sample_latency();
        schedule_delivery(std::move(payload), primary_delay, false);
        schedule_delivery(std::move(copy), dup_delay, true);
    } else {
        schedule_delivery(std::move(payload), primary_delay, false);
    }
}

TimePoint Network::reserve_link_tx(const std::string& from_host, const std::string& to_host, size_t bytes) {
    const TimePoint now = scheduler_.now();
    if (fault_cfg_.bandwidth_bytes_per_sec == 0 || bytes == 0) {
        return now;
    }
    const Duration ser = compute_serialization_delay(bytes, fault_cfg_.bandwidth_bytes_per_sec);
    auto& busy = link_busy_until_[{from_host, to_host}];
    const TimePoint start = (busy > now) ? busy : now;
    const int64_t max_ns = std::numeric_limits<int64_t>::max();
    const TimePoint finish = (ser.ns >= max_ns - start.ns) ? TimePoint{max_ns} : (start + ser);
    busy = finish;
    return finish;
}

// ========================== HostContext ==========================

void HostContext::SleepAwaiter::await_suspend(std::coroutine_handle<> h) const {
    if (!scheduler) return;
    auto satisfied = std::make_shared<bool>(false);
    auto timer_id = std::make_shared<EventId>(0);
    auto try_claim = race_ctx.try_claim;
    if (race_ctx.cancel_slot) {
        Scheduler* sched = scheduler;
        std::string hname = host_name;
        auto alive_weak = host_alive;
        *race_ctx.cancel_slot = [sched, hname, alive_weak, satisfied, timer_id, h]() {
            if (*satisfied) return;
            *satisfied = true;
            if (*timer_id != 0) {
                sched->cancel_event(*timer_id);
                *timer_id = 0;
            }
            sched->schedule_host_now(hname, [alive_weak, h]() {
                if (auto a = alive_weak.lock(); a && *a) h.resume();
            });
        };
    }
    *timer_id = scheduler->schedule_host_after(host_name, delay, [alive_weak = host_alive, satisfied, try_claim, h]() {
        if (*satisfied) return;
        if (try_claim && !try_claim()) {
            *satisfied = true;
            return;
        }
        *satisfied = true;
        if (auto a = alive_weak.lock(); a && *a) {
            h.resume();
        }
    });
}

TimePoint HostContext::now() const noexcept {
    if (!clock_model_) return sim_.now();
    return clock_model_->to_local(sim_.now());
}

TimePoint HostContext::sim_now() const noexcept {
    return sim_.now();
}

Scheduler* HostContext::scheduler() noexcept {
    return &sim_.scheduler();
}

HostContext::SleepAwaiter HostContext::sleep(Duration d) {
    return SleepAwaiter{&sim_.scheduler(), name_, alive_, d, {}};
}

HostContext::SleepAwaiter HostContext::yield() {
    return SleepAwaiter{&sim_.scheduler(), name_, alive_, Duration::zero(), {}};
}

std::shared_ptr<UdpSocket> HostContext::bind_udp(uint16_t port) {
    return sim_.network().bind_udp(name_, port, alive_);
}

std::shared_ptr<TcpListener> HostContext::bind_tcp(uint16_t port) {
    return sim_.tcp().bind(name_, port, alive_);
}

TcpStack::ConnectAwaiter HostContext::connect_tcp(const std::string& dst_host, uint16_t dst_port,
                                                  std::optional<Duration> timeout) {
    return sim_.tcp().connect(name_, alive_, dst_host, dst_port, timeout);
}

void HostContext::spawn(Task task) {
    sim_.spawn_host_task(name_, std::move(task));
}

void HostContext::log(std::string detail) {
    sim_.trace().record(sim_.now(), TraceKind::Note, name_, {}, std::move(detail));
}

void HostContext::mark_reached(std::string_view event_name) {
    sim_.mark_reached(event_name);
}

// ========================== Sim ==========================

Sim::Sim(uint64_t seed, bool record_trace_events)
    : seed_(seed),
      root_rng_(seed),
      net_rng_(root_rng_.fork("network")),
      tcp_rng_(root_rng_.fork("tcp")),
      failpoint_rng_(root_rng_.fork("failpoint")),
      trace_(record_trace_events),
      network_(scheduler_, net_rng_, trace_),
      tcp_(scheduler_, network_, tcp_rng_, trace_) {
    // Publish this Sim's failpoint registry/RNG as the active binding on the current
    // thread. The binding state is heap-owned by shared_ptr and pushed onto this
    // thread's stack; the `alive` flag is the liveness gate read by the free helpers.
    failpoint_binding_ = std::make_shared<failpoint_detail::BindingState>();
    failpoint_binding_->registry = &failpoints_;
    failpoint_binding_->rng = &failpoint_rng_;
    failpoint_binding_->sim_handle = this;
    failpoint_binding_->mark_reached = &Sim::failpoint_mark_reached;
    failpoint_binding_->alive.store(true, std::memory_order_release);
    failpoint_detail::g_tl_stack.push_back(failpoint_binding_);

    network_.set_on_heal([this]() { tcp_.on_network_heal(); });
    trace_.record(TimePoint::epoch(), TraceKind::SimStart, "sim", {},
                  "seed=" + std::to_string(seed));
}

Sim::~Sim() {
    // Retract the liveness gate first: helpers on this state now treat it as inactive
    // without dereferencing the Sim-owned raw pointers. Taking the binding mutex waits
    // for any in-flight evaluation on a bound auxiliary thread, so it cannot observe
    // `alive == true` and then race the destruction of Sim-owned registry/RNG members.
    {
        std::lock_guard<std::mutex> lock(failpoint_binding_->mutex);
        failpoint_binding_->alive.store(false, std::memory_order_release);
    }

    // Remove this entry from the current thread's stack wherever it sits (LIFO or
    // non-LIFO). If the Sim was destructed on another thread, this thread's stack does
    // not contain the entry; the original thread's stack keeps a shared_ptr to the
    // inactive state, which is reclaimed when that thread exits.
    auto& stack = failpoint_detail::g_tl_stack;
    for (auto it = stack.begin(); it != stack.end(); ++it) {
        if (*it == failpoint_binding_) {
            stack.erase(it);
            break;
        }
    }
}

void Sim::failpoint_mark_reached(void* handle, std::string_view event) {
    static_cast<Sim*>(handle)->mark_reached(event);
}

FailpointThreadBinding::FailpointThreadBinding(Sim& sim)
    : FailpointThreadBinding(sim.failpoint_binding_) {}

FailpointThreadBinding::FailpointThreadBinding(
    std::shared_ptr<failpoint_detail::BindingState> state)
    : state_(std::move(state)) {
    if (state_) {
        failpoint_detail::g_tl_stack.push_back(state_);
    }
}

FailpointThreadBinding::~FailpointThreadBinding() {
    if (!state_) return;
    auto& stack = failpoint_detail::g_tl_stack;
    for (auto it = stack.begin(); it != stack.end(); ++it) {
        if (*it == state_) {
            stack.erase(it);
            break;
        }
    }
}

FailpointThreadBinding Sim::bind_failpoints_to_current_thread() {
    return FailpointThreadBinding(failpoint_binding_);
}

void Sim::register_host(const std::string& name, HostFactory factory, ClockModel initial_clock) {
    auto [it, inserted] = hosts_.emplace(name, HostEntry{});
    if (!inserted) {
        throw std::runtime_error("DetLoom: duplicate host registration: " + name);
    }
    HostEntry& h = it->second;
    h.name = name;
    h.factory = std::move(factory);
    h.clock = initial_clock;
    h.disk = std::make_unique<VirtualDisk>(name, scheduler_, root_rng_.fork("disk:" + name), trace_);
    h.disk->set_fault_config(default_disk_cfg_);
    start_host_locked(h, false);
}

VirtualDisk* Sim::host_disk(const std::string& name) {
    auto it = hosts_.find(name);
    if (it == hosts_.end()) return nullptr;
    return it->second.disk.get();
}

const VirtualDisk* Sim::host_disk(const std::string& name) const {
    auto it = hosts_.find(name);
    if (it == hosts_.end()) return nullptr;
    return it->second.disk.get();
}

void Sim::set_disk_fault_config(const DiskFaultConfig& cfg) {
    default_disk_cfg_ = cfg;
    for (auto& [_, h] : hosts_) {
        if (h.disk) h.disk->set_fault_config(cfg);
    }
}

void Sim::set_host_disk_fault_config(const std::string& name, const DiskFaultConfig& cfg) {
    if (auto* d = host_disk(name)) {
        d->set_fault_config(cfg);
    }
}

std::vector<std::string> Sim::host_names() const {
    std::vector<std::string> out;
    out.reserve(hosts_.size());
    for (const auto& [name, _] : hosts_) {
        out.push_back(name);
    }
    return out;
}

void Sim::start_host_locked(HostEntry& host, bool is_restart) {
    ++host.incarnation;
    host.alive = std::make_shared<bool>(true);
    Rng host_rng = root_rng_.fork(host.name + "#" + std::to_string(host.incarnation));
    if (host.ctx) {
        garbage_contexts_.push_back(std::move(host.ctx));
    }
    host.ctx = std::make_unique<HostContext>(*this, host.name, host_rng, host.alive, &host.clock,
                                             host.disk.get());

    trace_.record(scheduler_.now(),
                  is_restart ? TraceKind::HostRestart : TraceKind::HostStart,
                  host.name, {}, "incarnation=" + std::to_string(host.incarnation));

    Task root = host.factory(*host.ctx);
    auto handle = root.handle();
    auto alive_weak = std::weak_ptr<bool>(host.alive);
    host.tasks.push_back(std::move(root));

    scheduler_.schedule_host_now(host.name, [alive_weak, handle]() {
        if (auto a = alive_weak.lock(); a && *a) {
            if (handle && !handle.done()) {
                handle.resume();
            }
        }
    });
}

void Sim::spawn_host_task(const std::string& name, Task task) {
    auto it = hosts_.find(name);
    if (it == hosts_.end() || !it->second.alive || !*it->second.alive) return;
    auto handle = task.handle();
    auto alive_weak = std::weak_ptr<bool>(it->second.alive);
    it->second.tasks.push_back(std::move(task));
    scheduler_.schedule_host_now(name, [alive_weak, handle]() {
        if (auto a = alive_weak.lock(); a && *a) {
            if (handle && !handle.done()) {
                handle.resume();
            }
        }
    });
}

void Sim::crash(const std::string& name) {
    auto it = hosts_.find(name);
    if (it == hosts_.end()) return;
    HostEntry& host = it->second;
    if (!host.alive || !*host.alive) return;

    *host.alive = false;
    ++host.pause_gen;
    host.pause_until.reset();
    scheduler_.clear_paused_host(name);
    network_.close_host_sockets(name);
    tcp_.on_host_crash(name);
    if (host.disk) {
        host.disk->on_host_crash();
    }

    // Defer destroying coroutine frames until outside any currently executing coroutine.
    for (auto& t : host.tasks) {
        garbage_tasks_.push_back(std::move(t));
    }
    host.tasks.clear();

    trace_.record(scheduler_.now(), TraceKind::HostCrash, name, {},
                  "incarnation=" + std::to_string(host.incarnation));
}

void Sim::restart(const std::string& name) {
    auto it = hosts_.find(name);
    if (it == hosts_.end()) return;
    HostEntry& host = it->second;
    if (host.alive && *host.alive) {
        crash(name);
    }
    start_host_locked(host, true);
}

bool Sim::is_alive(const std::string& name) const {
    auto it = hosts_.find(name);
    if (it == hosts_.end()) return false;
    return it->second.alive && *it->second.alive;
}

void Sim::pause_host(const std::string& name) {
    auto it = hosts_.find(name);
    if (it == hosts_.end() || !it->second.alive || !*it->second.alive) return;
    // Invalidate any pending timed auto-resume so an explicit indefinite pause stays paused.
    ++it->second.pause_gen;
    it->second.pause_until.reset();
    if (scheduler_.is_host_paused(name)) return;
    scheduler_.pause_host(name);
    trace_.record(scheduler_.now(), TraceKind::HostPause, name, {},
                  "incarnation=" + std::to_string(it->second.incarnation));
}

void Sim::pause_host(const std::string& name, Duration duration) {
    auto it = hosts_.find(name);
    if (it == hosts_.end() || !it->second.alive || !*it->second.alive) return;
    const TimePoint target = scheduler_.now() + duration;
    // Never truncate an existing longer timed pause.
    if (scheduler_.is_host_paused(name) &&
        (!it->second.pause_until.has_value() || *it->second.pause_until >= target)) {
        return;
    }
    const bool already_paused = scheduler_.is_host_paused(name);
    if (!already_paused) {
        scheduler_.pause_host(name);
        trace_.record(scheduler_.now(), TraceKind::HostPause, name, {},
                      "incarnation=" + std::to_string(it->second.incarnation));
    }
    const uint64_t inc = it->second.incarnation;
    const uint64_t gen = ++it->second.pause_gen;
    it->second.pause_until = target;
    scheduler_.schedule_at(target, [this, name, inc, gen]() {
        auto hit = hosts_.find(name);
        if (hit != hosts_.end() &&
            hit->second.incarnation == inc &&
            hit->second.pause_gen == gen &&
            hit->second.alive && *hit->second.alive) {
            resume_host(name);
        }
    });
}

void Sim::resume_host(const std::string& name) {
    if (!scheduler_.is_host_paused(name)) return;
    if (auto it = hosts_.find(name); it != hosts_.end()) {
        ++it->second.pause_gen;
        it->second.pause_until.reset();
    }
    scheduler_.resume_host(name);
    trace_.record(scheduler_.now(), TraceKind::HostResume, name, {}, {});
}

bool Sim::is_paused(const std::string& name) const {
    return scheduler_.is_host_paused(name);
}

void Sim::mark_reached(std::string_view event_name) {
    std::lock_guard<std::mutex> lock(coverage_mutex_);
    ++coverage_counts_[std::string(event_name)];
}

void Sim::expect_sometimes(std::string event_name) {
    std::lock_guard<std::mutex> lock(coverage_mutex_);
    expected_sometimes_.insert(std::move(event_name));
}

std::vector<std::string> Sim::unmet_sometimes() const {
    std::lock_guard<std::mutex> lock(coverage_mutex_);
    std::vector<std::string> unmet;
    for (const auto& name : expected_sometimes_) {
        auto it = coverage_counts_.find(name);
        if (it == coverage_counts_.end() || it->second == 0) {
            unmet.push_back(name);
        }
    }
    return unmet;
}

void Sim::jump_clock(const std::string& name, Duration delta) {
    auto it = hosts_.find(name);
    if (it == hosts_.end()) return;
    it->second.clock.jump(delta);
    trace_.record(scheduler_.now(), TraceKind::ClockJump, name, {},
                  "delta_ns=" + std::to_string(delta.ns));
}

void Sim::set_clock_drift(const std::string& name, int64_t drift_ppm) {
    auto it = hosts_.find(name);
    if (it == hosts_.end()) return;
    it->second.clock.set_drift(scheduler_.now(), drift_ppm);
    trace_.record(scheduler_.now(), TraceKind::Note, name, {},
                  "set_clock_drift ppm=" + std::to_string(drift_ppm));
}

TimePoint Sim::host_now(const std::string& name) const {
    auto it = hosts_.find(name);
    if (it == hosts_.end()) return scheduler_.now();
    return it->second.clock.to_local(scheduler_.now());
}

void Sim::flush_garbage() {
    // Periodically reclaim completed tasks from active hosts (amortized O(1) per event).
    if ((++gc_tick_ & 63ULL) == 0) {
        for (auto& [_, h] : hosts_) {
            if (h.tasks.size() > 1) {
                std::erase_if(h.tasks, [](const Task& t) { return t.done(); });
            }
        }
    }
    // Destroy crashed coroutine frames before their old HostContext objects.
    if (!garbage_tasks_.empty()) {
        garbage_tasks_.clear();
    }
    if (!garbage_contexts_.empty()) {
        garbage_contexts_.clear();
    }
}

void Sim::add_invariant(std::string name, InvariantFn fn) {
    invariants_.emplace_back(std::move(name), std::move(fn));
}

void Sim::add_final_invariant(std::string name, FinalInvariantFn fn) {
    final_invariants_.emplace_back(std::move(name), std::move(fn));
}

void Sim::check_invariants() {
    if (violation_.has_value()) return;
    for (const auto& [inv_name, fn] : invariants_) {
        if (auto err = fn(*this); err.has_value()) {
            violation_ = inv_name + ": " + *err;
            trace_.record(scheduler_.now(), TraceKind::InvariantFail, inv_name, {}, *err);
            return;
        }
    }
}

void Sim::check_final_invariants() {
    if (violation_.has_value()) return;
    // A mutable final check can register another check for the next run.
    const auto count = final_invariants_.size();
    for (size_t i = 0; i < count; ++i) {
        const auto& [inv_name, fn] = final_invariants_[i];
        if (auto err = fn(*this); err.has_value()) {
            violation_ = inv_name + ": " + *err;
            trace_.record(scheduler_.now(), TraceKind::InvariantFail, inv_name, {}, *err);
            return;
        }
    }
}

void Sim::mark_inconclusive(std::string reason) {
    if (!inconclusive_) inconclusive_ = std::move(reason);
}

bool Sim::step() {
    if (violation_.has_value()) return false;
    bool ran = scheduler_.step_next();
    flush_garbage();
    if (ran) {
        check_invariants();
    }
    return ran && !violation_.has_value();
}

Sim::RunStatus Sim::run_until(TimePoint target_time) {
    while (!violation_.has_value() && scheduler_.step(target_time)) {
        flush_garbage();
        check_invariants();
    }
    flush_garbage();
    check_invariants();
    return violation_.has_value() ? RunStatus::InvariantViolation : RunStatus::Completed;
}

Sim::RunStatus Sim::run_for(Duration duration) {
    return run_until(scheduler_.now() + duration);
}

Sim::RunStatus Sim::run_and_finalize(Duration duration) {
    run_for(duration);
    check_final_invariants();
    if (violation_) return RunStatus::InvariantViolation;
    return inconclusive_ ? RunStatus::Inconclusive : RunStatus::Completed;
}

Sim::RunStatus Sim::run_until_idle(uint64_t max_events) {
    uint64_t count = 0;
    while (count < max_events && !violation_.has_value() && scheduler_.step_next()) {
        ++count;
        flush_garbage();
        check_invariants();
    }
    flush_garbage();
    check_invariants();
    if (violation_.has_value()) return RunStatus::InvariantViolation;
    if (count >= max_events && !scheduler_.empty()) return RunStatus::EventBudgetExceeded;
    return RunStatus::Idle;
}

// ========================== Campaign ==========================

namespace {

struct SeedOutcome {
    uint64_t index = 0;
    uint64_t seed = 0;
    bool failed = false;
    DeterminismStatus det_status = DeterminismStatus::NotChecked;
    CampaignFailure failure;
    std::optional<std::string> inconclusive;
    std::map<std::string, uint64_t> coverage_counts;
    std::set<std::string> expected_sometimes;
};

SeedOutcome run_single_seed(uint64_t seed,
                            Duration run_duration,
                            bool verify_determinism,
                            const std::function<void(Sim&)>& scenario,
                            size_t index) {
    SeedOutcome out;
    out.index = index;
    out.seed = seed;

    Sim sim(seed, /*record_trace_events=*/false);
    scenario(sim);
    sim.run_and_finalize(run_duration);
    out.inconclusive = sim.inconclusive_reason();

    const uint64_t fp1 = sim.trace().fingerprint();
    out.failed = sim.violation().has_value();
    out.coverage_counts = sim.coverage_counts();
    out.expected_sometimes = sim.expected_sometimes();

    if (verify_determinism && (index == 0 || out.failed)) {
        Sim sim2(seed, /*record_trace_events=*/false);
        scenario(sim2);
        sim2.run_and_finalize(run_duration);
        if (sim2.trace().fingerprint() != fp1 || sim2.violation() != sim.violation() ||
            sim2.inconclusive_reason() != out.inconclusive ||
            sim2.coverage_counts() != out.coverage_counts ||
            sim2.expected_sometimes() != out.expected_sometimes) {
            out.det_status = DeterminismStatus::Mismatch;
        } else {
            out.det_status = DeterminismStatus::Matched;
        }
    }

    if (out.failed) {
        out.failure = CampaignFailure{
            seed,
            sim.now(),
            *sim.violation(),
            fp1,
            out.det_status == DeterminismStatus::Matched,
            out.det_status
        };
    }
    return out;
}

} // namespace

CampaignResult run_seed_list(const std::vector<uint64_t>& seeds,
                             Duration run_duration,
                             const std::function<void(Sim&)>& scenario,
                             size_t threads,
                             bool verify_determinism,
                             bool stop_on_first_failure) {
    CampaignResult res;
    if (seeds.empty()) return res;

    size_t num_threads = threads;
    if (num_threads == 0) {
        num_threads = std::max<size_t>(1, std::thread::hardware_concurrency());
    }
    num_threads = std::min<size_t>(num_threads, seeds.size());

    std::set<std::string> all_expected;
    auto merge_outcome = [&](const SeedOutcome& out) {
        ++res.seeds_run;
        if (out.det_status != DeterminismStatus::NotChecked) {
            ++res.determinism_checked_seeds;
            if (out.det_status == DeterminismStatus::Mismatch) {
                res.determinism_ok = false;
                res.determinism_status = DeterminismStatus::Mismatch;
            } else if (res.determinism_status == DeterminismStatus::NotChecked) {
                res.determinism_status = DeterminismStatus::Matched;
            }
        }
        for (const auto& [k, v] : out.coverage_counts) {
            res.coverage_counts[k] += v;
            if (v > 0) {
                ++res.coverage_seeds[k];
            }
        }
        all_expected.insert(out.expected_sometimes.begin(), out.expected_sometimes.end());
        if (out.failed) {
            res.failures.push_back(out.failure);
        } else if (out.inconclusive) {
            res.inconclusive_seeds.emplace_back(out.seed, *out.inconclusive);
        } else {
            ++res.seeds_passed;
        }
    };

    if (num_threads <= 1) {
        for (size_t i = 0; i < seeds.size(); ++i) {
            SeedOutcome out = run_single_seed(seeds[i], run_duration, verify_determinism, scenario, i);
            merge_outcome(out);
            if (out.failed && stop_on_first_failure) {
                break;
            }
        }
    } else {
        std::atomic<size_t> next_index{0};
        std::atomic<bool> stop_flag{false};
        std::mutex exc_mu;
        std::exception_ptr first_exc;
        size_t first_exc_index = std::numeric_limits<size_t>::max();
        std::vector<std::vector<SeedOutcome>> thread_results(num_threads);
        std::vector<std::thread> workers;
        workers.reserve(num_threads);

        for (size_t t = 0; t < num_threads; ++t) {
            workers.emplace_back([&, t]() {
                auto& local = thread_results[t];
                while (true) {
                    if (stop_flag.load(std::memory_order_relaxed)) {
                        break;
                    }
                    const size_t idx = next_index.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= seeds.size()) break;
                    try {
                        SeedOutcome out = run_single_seed(seeds[idx], run_duration, verify_determinism, scenario, idx);
                        const bool is_fail = out.failed;
                        local.push_back(std::move(out));
                        if (is_fail && stop_on_first_failure) {
                            stop_flag.store(true, std::memory_order_relaxed);
                            break;
                        }
                    } catch (...) {
                        std::lock_guard<std::mutex> lk(exc_mu);
                        if (idx < first_exc_index) {
                            first_exc_index = idx;
                            first_exc = std::current_exception();
                        }
                        stop_flag.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
        if (first_exc) {
            std::rethrow_exception(first_exc);
        }

        std::vector<SeedOutcome> all_outcomes;
        for (auto& vec : thread_results) {
            for (auto& o : vec) {
                all_outcomes.push_back(std::move(o));
            }
        }
        std::sort(all_outcomes.begin(), all_outcomes.end(),
                  [](const SeedOutcome& a, const SeedOutcome& b) { return a.index < b.index; });

        for (const auto& out : all_outcomes) {
            merge_outcome(out);
            if (out.failed && stop_on_first_failure) {
                break;
            }
        }
    }

    for (const auto& name : all_expected) {
        auto it = res.coverage_counts.find(name);
        if (it == res.coverage_counts.end() || it->second == 0) {
            res.unmet_sometimes.push_back(name);
        }
    }
    return res;
}

CampaignResult run_campaign(const CampaignConfig& cfg,
                            const std::function<void(Sim&)>& scenario) {
    std::vector<uint64_t> seeds;
    seeds.reserve(static_cast<size_t>(cfg.num_seeds));
    for (uint64_t i = 0; i < cfg.num_seeds; ++i) {
        seeds.push_back(cfg.base_seed + i);
    }
    return run_seed_list(seeds, cfg.run_duration, scenario, cfg.threads,
                         cfg.verify_determinism, cfg.stop_on_first_failure);
}

} // namespace detloom

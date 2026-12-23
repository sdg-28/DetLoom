#include "detloom/tcp.hpp"

#include <algorithm>
#include <stdexcept>

namespace detloom {

// ========================== TcpStream ==========================

TcpStream::TcpStream(TcpStack* stack, uint64_t conn_id, Endpoint local, Endpoint remote,
                     std::weak_ptr<bool> host_alive, size_t recv_buf_cap)
    : stack_(stack),
      id_(conn_id),
      local_(std::move(local)),
      remote_(std::move(remote)),
      host_alive_(std::move(host_alive)),
      recv_buf_cap_(recv_buf_cap) {}

TcpStream::ReadAwaiter TcpStream::read(size_t max_bytes, std::optional<Duration> timeout) {
    return ReadAwaiter{shared_from_this(), max_bytes, timeout, TcpReadResult{}, {}};
}

TcpStream::WriteAwaiter TcpStream::write(std::string data, std::optional<Duration> timeout) {
    return WriteAwaiter{shared_from_this(), std::move(data), timeout, 0, TcpWriteResult{}, {}};
}

bool TcpStream::ReadAwaiter::await_ready() noexcept {
    if (!stream) {
        result = TcpReadResult{{}, TcpError::Closed, false};
        return true;
    }
    // An earlier deferred read has first claim on the buffered bytes.
    // Let await_suspend report concurrent readers consistently.
    if (stream->read_waiter_ && !*stream->read_waiter_->satisfied) return false;
    if (!stream->rx_buffer_.empty()) {
        const size_t n = std::min(max_bytes, stream->rx_buffer_.size());
        result.data = stream->rx_buffer_.substr(0, n);
        stream->rx_buffer_.erase(0, n);
        result.error = TcpError::Ok;
        result.eof = false;
        if (auto p = stream->peer_.lock()) {
            p->on_peer_window_opened();
        }
        return true;
    }
    if (stream->reset_received_) {
        result = TcpReadResult{{}, TcpError::ConnectionReset, false};
        return true;
    }
    if (stream->peer_fin_received_) {
        result = TcpReadResult{{}, TcpError::Ok, true};
        return true;
    }
    if (stream->local_closed_) {
        result = TcpReadResult{{}, TcpError::Closed, false};
        return true;
    }
    return false;
}

void TcpStream::ReadAwaiter::await_suspend(std::coroutine_handle<> h) {
    if (stream->read_waiter_.has_value() && !*stream->read_waiter_->satisfied) {
        throw std::logic_error("DetLoom: concurrent co_await read on the same TcpStream");
    }
    auto satisfied = std::make_shared<bool>(false);
    auto timer_id = std::make_shared<EventId>(0);
    auto try_claim = race_ctx.try_claim;
    TcpReadResult* out_slot = &result;
    stream->read_waiter_ = TcpStream::ReadWaiter{
        stream->host_alive_, h, satisfied, timer_id, max_bytes, out_slot, try_claim,
        race_ctx.cancel_slot && !try_claim, false
    };

    if (race_ctx.cancel_slot) {
        auto weak_s = std::weak_ptr<TcpStream>(stream);
        auto alive_weak = stream->host_alive_;
        Scheduler* sched = stream->stack_ ? &stream->stack_->scheduler() : nullptr;
        std::string hname = stream->local_.host;
        *race_ctx.cancel_slot = [weak_s, alive_weak, sched, hname, satisfied, timer_id, out_slot, h]() {
            if (*satisfied) return;
            *satisfied = true;
            if (sched && *timer_id != 0) {
                sched->cancel_event(*timer_id);
                *timer_id = 0;
            }
            if (auto s = weak_s.lock()) {
                if (s->read_waiter_.has_value() && s->read_waiter_->satisfied == satisfied) {
                    s->read_waiter_.reset();
                }
            }
            if (auto a = alive_weak.lock(); a && *a) {
                if (out_slot) *out_slot = TcpReadResult{{}, TcpError::Cancelled, false};
                if (sched) {
                    sched->schedule_host_now(hname, [alive_weak, h]() {
                        if (auto a2 = alive_weak.lock(); a2 && *a2) h.resume();
                    });
                }
            }
        };
    }

    if (timeout.has_value() && stream->stack_) {
        auto s_ptr = stream;
        auto alive_weak = stream->host_alive_;
        *timer_id = stream->stack_->scheduler().schedule_host_after(
            stream->local_.host, *timeout, [s_ptr, alive_weak, satisfied, try_claim, h]() {
                if (*satisfied) return;
                if (try_claim && !try_claim()) {
                    *satisfied = true;
                    if (s_ptr->read_waiter_.has_value() && s_ptr->read_waiter_->satisfied == satisfied) {
                        s_ptr->read_waiter_.reset();
                    }
                    return;
                }
                *satisfied = true;
                if (auto a = alive_weak.lock(); a && *a) {
                    if (s_ptr->read_waiter_.has_value() && s_ptr->read_waiter_->satisfied == satisfied) {
                        if (s_ptr->read_waiter_->out_slot) {
                            *s_ptr->read_waiter_->out_slot = TcpReadResult{{}, TcpError::TimedOut, false};
                        }
                        s_ptr->read_waiter_.reset();
                    }
                    h.resume();
                } else if (s_ptr->read_waiter_.has_value() && s_ptr->read_waiter_->satisfied == satisfied) {
                    s_ptr->read_waiter_.reset();
                }
            });
    }
}

TcpReadResult TcpStream::ReadAwaiter::await_resume() noexcept {
    return std::move(result);
}

bool TcpStream::WriteAwaiter::await_ready() noexcept {
    if (!stream || stream->local_closed_ || stream->local_write_closed_) {
        result = TcpWriteResult{0, TcpError::BrokenPipe};
        return true;
    }
    if (stream->reset_received_) {
        result = TcpWriteResult{0, TcpError::ConnectionReset};
        return true;
    }
    if (payload.empty()) {
        result = TcpWriteResult{0, TcpError::Ok};
        return true;
    }
    auto peer = stream->peer_.lock();
    if (!peer || peer->local_closed_) {
        result = TcpWriteResult{0, TcpError::BrokenPipe};
        return true;
    }
    if (stream->stack_ && stream->stack_->network().is_partitioned(stream->local_.host, stream->remote_.host)) {
        // Under partition, suspend until partition heals, peer resets, or timeout expires.
        return false;
    }

    if (!stream->write_waiters_.empty()) {
        return false;
    }
    auto alive = stream->host_alive_.lock();
    if (!alive || !*alive) {
        result = TcpWriteResult{0, TcpError::Cancelled};
        return true;
    }
    const size_t avail = stream->peer_free_window();
    if (avail > 0) {
        const size_t take = std::min(avail, payload.size());
        if (take == payload.size() && race_ctx.try_claim && !race_ctx.try_claim()) {
            result = TcpWriteResult{0, TcpError::Cancelled};
            return true;
        }
        std::string chunk = payload.substr(0, take);
        payload.erase(0, take);
        written += take;
        stream->transmit_chunk(std::move(chunk));
        if (payload.empty()) {
            result = TcpWriteResult{written, TcpError::Ok};
            return true;
        }
    }
    return false;
}

void TcpStream::WriteAwaiter::await_suspend(std::coroutine_handle<> h) {
    auto satisfied = std::make_shared<bool>(false);
    auto timer_id = std::make_shared<EventId>(0);
    auto try_claim = race_ctx.try_claim;
    stream->write_waiters_.push_back(TcpStream::WriteWaiter{
        stream->host_alive_, h, satisfied, timer_id, std::move(payload), written, &result, try_claim
    });

    if (race_ctx.cancel_slot) {
        auto weak_s = std::weak_ptr<TcpStream>(stream);
        auto alive_weak = stream->host_alive_;
        Scheduler* sched = stream->stack_ ? &stream->stack_->scheduler() : nullptr;
        std::string hname = stream->local_.host;
        *race_ctx.cancel_slot = [weak_s, alive_weak, sched, hname, satisfied, timer_id, h]() {
            if (*satisfied) return;
            *satisfied = true;
            if (sched && *timer_id != 0) {
                sched->cancel_event(*timer_id);
                *timer_id = 0;
            }
            size_t written_so_far = 0;
            TcpWriteResult* out_slot = nullptr;
            if (auto s = weak_s.lock()) {
                for (auto it = s->write_waiters_.begin(); it != s->write_waiters_.end(); ++it) {
                    if (it->satisfied == satisfied) {
                        written_so_far = it->written_so_far;
                        out_slot = it->out_slot;
                        s->write_waiters_.erase(it);
                        break;
                    }
                }
            }
            if (auto a = alive_weak.lock(); a && *a) {
                if (out_slot) *out_slot = TcpWriteResult{written_so_far, TcpError::Cancelled};
                if (sched) {
                    sched->schedule_host_now(hname, [alive_weak, h]() {
                        if (auto a2 = alive_weak.lock(); a2 && *a2) h.resume();
                    });
                }
            }
        };
    }

    if (timeout.has_value() && stream->stack_) {
        auto s_ptr = stream;
        auto alive_weak = stream->host_alive_;
        *timer_id = stream->stack_->scheduler().schedule_host_after(
            stream->local_.host, *timeout, [s_ptr, alive_weak, satisfied, try_claim, h]() {
                if (*satisfied) return;
                if (try_claim && !try_claim()) {
                    *satisfied = true;
                    for (auto it = s_ptr->write_waiters_.begin(); it != s_ptr->write_waiters_.end(); ++it) {
                        if (it->satisfied == satisfied) {
                            s_ptr->write_waiters_.erase(it);
                            break;
                        }
                    }
                    return;
                }
                *satisfied = true;
                size_t written_so_far = 0;
                TcpWriteResult* out_slot = nullptr;
                bool found = false;
                for (auto it = s_ptr->write_waiters_.begin(); it != s_ptr->write_waiters_.end(); ++it) {
                    if (it->satisfied == satisfied) {
                        written_so_far = it->written_so_far;
                        out_slot = it->out_slot;
                        s_ptr->write_waiters_.erase(it);
                        found = true;
                        break;
                    }
                }
                if (auto a = alive_weak.lock(); a && *a) {
                    if (found && out_slot) {
                        *out_slot = TcpWriteResult{written_so_far, TcpError::TimedOut};
                    }
                    h.resume();
                }
            });
    }
}

TcpWriteResult TcpStream::WriteAwaiter::await_resume() noexcept {
    return result;
}

size_t TcpStream::peer_free_window() const noexcept {
    auto peer = peer_.lock();
    if (!peer) return 0;
    const size_t used = peer->rx_buffer_.size() + in_flight_to_peer_;
    if (used >= peer->recv_buf_cap_) return 0;
    return peer->recv_buf_cap_ - used;
}

TimePoint TcpStream::now() const noexcept {
    return stack_ ? stack_->scheduler().now() : TimePoint::epoch();
}

void TcpStream::enqueue_segment(SegmentKind kind, std::string chunk) {
    if (!stack_) return;
    const uint64_t seq = next_tx_seq_++;
    const size_t len = chunk.size();

    const TimePoint now = stack_->scheduler().now();
    const TimePoint wire_done = (kind == SegmentKind::Data)
                                    ? stack_->network().reserve_link_tx(local_.host, remote_.host, len)
                                    : now;
    const Duration lat = stack_->sample_oneway_latency();
    TimePoint deliver_at = wire_done + lat;
    if (deliver_at < last_send_delivery_) {
        deliver_at = last_send_delivery_;
    }
    last_send_delivery_ = deliver_at;

    const bool was_empty = pending_tx_.empty();
    pending_tx_.push_back(PendingSegment{seq, kind, std::move(chunk), deliver_at});

    if (kind == SegmentKind::Data) {
        in_flight_to_peer_ += len;
        ++stack_->stats_.segments_sent;
        stack_->stats_.bytes_sent += len;
        stack_->trace().record(now, TraceKind::TcpSend, local_.host, remote_.host,
                               "conn=" + std::to_string(id_) + " bytes=" + std::to_string(len));
    }

    // Invariant: whenever pending_tx_ is non-empty, exactly one head-of-queue timer is active.
    if (was_empty) {
        schedule_head_delivery(deliver_at);
    }
}

void TcpStream::schedule_head_delivery(TimePoint at) {
    if (!stack_ || pending_tx_.empty()) return;
    const uint64_t gen = ++head_timer_gen_;
    // Keep stream alive while queued Data/FIN segments drain (mirrors kernel FIN_WAIT / linger).
    auto self = shared_from_this();
    stack_->scheduler().schedule_at(at, [self = std::move(self), gen]() {
        self->attempt_deliver(gen);
    });
}

void TcpStream::attempt_deliver(uint64_t timer_gen) {
    if (!stack_ || timer_gen != head_timer_gen_ || pending_tx_.empty()) return;

    auto peer = peer_.lock();
    if (!peer) {
        pending_tx_.clear();
        in_flight_to_peer_ = 0;
        stalled_on_partition_ = false;
        return;
    }

    const bool was_stalled = stalled_on_partition_;
    if (was_stalled) {
        ++stack_->stats_.retransmissions;
    }

    if (stack_->network().is_partitioned(local_.host, remote_.host)) {
        stalled_on_partition_ = true;
        stack_->trace().record(stack_->scheduler().now(), TraceKind::NetDrop,
                               local_.host, remote_.host, "tcp_partition_retry");
        const Duration delay = retry_backoff_;
        retry_backoff_ = Duration{std::min<int64_t>(Duration::milliseconds(200).ns, retry_backoff_.ns * 2)};
        schedule_head_delivery(stack_->scheduler().now() + delay);
        return;
    }

    PendingSegment seg = std::move(pending_tx_.front());
    pending_tx_.pop_front();
    stalled_on_partition_ = false;
    retry_backoff_ = Duration::milliseconds(20);

    switch (seg.kind) {
        case SegmentKind::Data: {
            const size_t len = seg.data.size();
            if (in_flight_to_peer_ >= len) {
                in_flight_to_peer_ -= len;
            } else {
                in_flight_to_peer_ = 0;
            }
            peer->on_deliver_bytes(std::move(seg.data));
            break;
        }
        case SegmentKind::Fin:
            peer->on_deliver_fin();
            break;
        case SegmentKind::Rst:
            peer->on_deliver_rst();
            break;
    }

    // Immediately schedule the new head segment (preserving its scheduled arrival time if still in the future).
    if (!pending_tx_.empty()) {
        const TimePoint now = stack_->scheduler().now();
        const TimePoint next_at = (pending_tx_.front().deliver_at > now)
                                      ? pending_tx_.front().deliver_at
                                      : now;
        schedule_head_delivery(next_at);
    }
}

void TcpStream::on_network_heal() {
    if (!stack_) return;
    if (stack_->network().is_partitioned(local_.host, remote_.host)) return;

    // Only wake streams that actually stalled on a partition; never disturb healthy in-flight streams.
    if (stalled_on_partition_ && !pending_tx_.empty()) {
        retry_backoff_ = Duration::milliseconds(20);
        const Duration lat = stack_->sample_oneway_latency();
        schedule_head_delivery(stack_->scheduler().now() + lat);
    }
    resume_write_waiter_if_possible();
}

void TcpStream::transmit_chunk(std::string chunk) {
    if (!stack_ || chunk.empty()) return;
    const size_t mss = std::max<size_t>(1, stack_->config().max_segment_bytes);
    size_t offset = 0;
    while (offset < chunk.size()) {
        const size_t seg_len = std::min(mss, chunk.size() - offset);
        std::string seg = chunk.substr(offset, seg_len);
        offset += seg_len;
        enqueue_segment(SegmentKind::Data, std::move(seg));
    }
}

void TcpStream::on_deliver_bytes(std::string chunk) {
    if (local_closed_ || reset_received_) return;
    if (stack_) {
        stack_->stats_.bytes_delivered += chunk.size();
        stack_->trace().record(stack_->scheduler().now(), TraceKind::TcpRecv, remote_.host, local_.host,
                               "conn=" + std::to_string(id_) + " bytes=" + std::to_string(chunk.size()) +
                               " hash=" + TraceLog::hex_hash(chunk));
    }
    rx_buffer_.append(chunk);

    if (read_waiter_.has_value() && !*read_waiter_->satisfied && !rx_buffer_.empty()) {
        // A nested RPC may need several reads. Leave the bytes in the
        // stream until the host can consume them and update the decoder in
        // the same turn. A timeout in between can still cancel this read.
        auto& w = *read_waiter_;
        if (!w.defer_consume) {
            complete_read();
        } else if (!w.resume_queued && stack_) {
            w.resume_queued = true;
            stack_->scheduler().schedule_host_now(local_.host,
                [weak = weak_from_this(), ticket = w.satisfied]() {
                    auto self = weak.lock();
                    if (!self || *ticket || !self->read_waiter_ ||
                        self->read_waiter_->satisfied != ticket) return;
                    self->complete_read();
                });
        }
    }
}

void TcpStream::complete_read() {
    auto w = std::move(*read_waiter_);
    read_waiter_.reset();
    auto a = w.host_alive.lock();
    if (!a || !*a) {
        *w.satisfied = true;
        return;
    }
    if (w.try_claim && !w.try_claim()) {
        *w.satisfied = true;
        if (stack_ && w.timer_id && *w.timer_id != 0) {
            stack_->scheduler().cancel_event(*w.timer_id);
            *w.timer_id = 0;
        }
        return;
    }
    *w.satisfied = true;
    if (stack_ && w.timer_id && *w.timer_id != 0) {
        stack_->scheduler().cancel_event(*w.timer_id);
        *w.timer_id = 0;
    }
    const size_t n = std::min(w.max_bytes, rx_buffer_.size());
    std::string out = rx_buffer_.substr(0, n);
    rx_buffer_.erase(0, n);

    if (w.out_slot) {
        *w.out_slot = TcpReadResult{std::move(out), TcpError::Ok, false};
    }
    if (auto p = peer_.lock()) {
        p->on_peer_window_opened();
    }
    if (w.defer_consume) {
        w.handle.resume();
    } else if (stack_) {
        stack_->scheduler().schedule_host_now(local_.host, [alive_weak = w.host_alive, h = w.handle]() {
            if (auto a2 = alive_weak.lock(); a2 && *a2) {
                h.resume();
            }
        });
    }
}

void TcpStream::on_peer_window_opened() {
    if (!stack_) return;
    auto self_weak = weak_from_this();
    stack_->scheduler().schedule_now([self_weak]() {
        if (auto s = self_weak.lock()) {
            s->resume_write_waiter_if_possible();
        }
    });
}

void TcpStream::resume_write_waiter_if_possible() {
    while (!write_waiters_.empty() && *write_waiters_.front().satisfied) {
        write_waiters_.pop_front();
    }
    if (write_waiters_.empty()) return;
    if (local_closed_ || local_write_closed_) {
        fail_waiters(TcpError::BrokenPipe);
        return;
    }
    if (reset_received_) {
        fail_waiters(TcpError::ConnectionReset);
        return;
    }
    auto peer = peer_.lock();
    if (!peer || peer->local_closed_) {
        fail_waiters(TcpError::BrokenPipe);
        return;
    }
    if (stack_ && stack_->network().is_partitioned(local_.host, remote_.host)) {
        return;
    }

    while (!write_waiters_.empty()) {
        if (*write_waiters_.front().satisfied) {
            write_waiters_.pop_front();
            continue;
        }
        const size_t avail = peer_free_window();
        if (avail == 0) break;

        // A successful claim can erase sibling waiters in this deque.
        // Detach the final chunk before invoking the claim callback.
        auto& w = write_waiters_.front();
        auto alive = w.host_alive.lock();
        if (alive && *alive && avail < w.remaining.size()) {
            std::string chunk = w.remaining.substr(0, avail);
            w.remaining.erase(0, avail);
            w.written_so_far += avail;
            transmit_chunk(std::move(chunk));
            break;
        }

        auto done_w = std::move(w);
        write_waiters_.pop_front();
        if (stack_ && done_w.timer_id && *done_w.timer_id != 0) {
            stack_->scheduler().cancel_event(*done_w.timer_id);
            *done_w.timer_id = 0;
        }
        *done_w.satisfied = true;
        if (!alive || !*alive || (done_w.try_claim && !done_w.try_claim())) continue;
        done_w.written_so_far += done_w.remaining.size();
        transmit_chunk(std::move(done_w.remaining));
        if (*alive) {
            if (done_w.out_slot) {
                *done_w.out_slot = TcpWriteResult{done_w.written_so_far, TcpError::Ok};
            }
            if (stack_) {
                stack_->scheduler().schedule_host_now(local_.host, [alive_weak = done_w.host_alive, h = done_w.handle]() {
                    if (auto a2 = alive_weak.lock(); a2 && *a2) {
                        h.resume();
                    }
                });
            }
        }
    }
}

void TcpStream::shutdown_write() {
    if (local_write_closed_) return;
    local_write_closed_ = true;
    fail_write_waiters(TcpError::BrokenPipe);
    if (!stack_) return;

    stack_->trace().record(stack_->scheduler().now(), TraceKind::TcpClose, local_.host, remote_.host,
                           "conn=" + std::to_string(id_) + " fin");
    enqueue_segment(SegmentKind::Fin, {});
}

void TcpStream::on_deliver_fin() {
    if (peer_fin_received_ || reset_received_) return;
    peer_fin_received_ = true;
    if (read_waiter_.has_value() && !*read_waiter_->satisfied && rx_buffer_.empty()) {
        auto w = std::move(*read_waiter_);
        read_waiter_.reset();
        if (stack_ && w.timer_id && *w.timer_id != 0) {
            stack_->scheduler().cancel_event(*w.timer_id);
            *w.timer_id = 0;
        }
        if (w.try_claim && !w.try_claim()) {
            *w.satisfied = true;
            return;
        }
        *w.satisfied = true;
        if (auto a = w.host_alive.lock(); a && *a) {
            if (w.out_slot) {
                *w.out_slot = TcpReadResult{{}, TcpError::Ok, true};
            }
            if (stack_) {
                stack_->scheduler().schedule_host_now(local_.host, [alive_weak = w.host_alive, h = w.handle]() {
                    if (auto a2 = alive_weak.lock(); a2 && *a2) {
                        h.resume();
                    }
                });
            }
        }
    }
}

void TcpStream::close() {
    if (local_closed_) return;
    shutdown_write();
    local_closed_ = true;
    fail_waiters(TcpError::Closed);
    if (auto p = peer_.lock()) {
        p->on_peer_window_opened();
    }
}

void TcpStream::reset() {
    if (reset_sent_) return;
    reset_sent_ = true;
    local_closed_ = true;
    local_write_closed_ = true;
    fail_waiters(TcpError::ConnectionReset);

    if (!stack_) return;
    ++stack_->stats_.connections_reset;
    const TimePoint now = stack_->scheduler().now();
    stack_->trace().record(now, TraceKind::TcpReset, local_.host, remote_.host,
                           "conn=" + std::to_string(id_));

    // Drop any queued data/FIN and deliver RST reliably (with partition retry).
    pending_tx_.clear();
    in_flight_to_peer_ = 0;
    stalled_on_partition_ = false;
    ++head_timer_gen_;

    auto peer_weak = peer_;
    auto stack_ptr = stack_;
    std::string src = local_.host;
    std::string dst = remote_.host;
    auto send_rst = std::make_shared<std::function<void(Duration)>>();
    std::weak_ptr<std::function<void(Duration)>> send_rst_weak = send_rst;
    *send_rst = [stack_ptr, peer_weak, src, dst, send_rst_weak](Duration backoff) {
        auto peer = peer_weak.lock();
        if (!peer || peer->reset_received_ || peer->local_closed_) return;
        if (stack_ptr->network().is_partitioned(src, dst)) {
            if (auto fn = send_rst_weak.lock()) {
                const Duration next_b{std::min<int64_t>(Duration::milliseconds(200).ns, backoff.ns * 2)};
                stack_ptr->scheduler().schedule_after(backoff, [fn = std::move(fn), next_b]() {
                    (*fn)(next_b);
                });
            }
            return;
        }
        peer->on_deliver_rst();
    };

    const Duration lat = stack_->sample_oneway_latency();
    stack_->scheduler().schedule_after(lat, [send_rst]() {
        (*send_rst)(Duration::milliseconds(20));
    });
}

void TcpStream::on_deliver_rst() {
    if (reset_received_) return;
    reset_received_ = true;
    pending_tx_.clear();
    in_flight_to_peer_ = 0;
    stalled_on_partition_ = false;
    ++head_timer_gen_;
    fail_waiters(TcpError::ConnectionReset);
}

void TcpStream::fail_read_waiter(TcpError err) {
    if (read_waiter_.has_value() && !*read_waiter_->satisfied) {
        auto w = std::move(*read_waiter_);
        read_waiter_.reset();
        if (stack_ && w.timer_id && *w.timer_id != 0) {
            stack_->scheduler().cancel_event(*w.timer_id);
            *w.timer_id = 0;
        }
        if (w.try_claim && !w.try_claim()) {
            *w.satisfied = true;
            return;
        }
        *w.satisfied = true;
        if (auto a = w.host_alive.lock(); a && *a) {
            if (w.out_slot) {
                *w.out_slot = TcpReadResult{{}, err, false};
            }
            if (stack_) {
                stack_->scheduler().schedule_host_now(local_.host, [alive_weak = w.host_alive, h = w.handle]() {
                    if (auto a2 = alive_weak.lock(); a2 && *a2) {
                        h.resume();
                    }
                });
            }
        }
    }
}

void TcpStream::fail_write_waiters(TcpError err) {
    while (!write_waiters_.empty()) {
        auto w = std::move(write_waiters_.front());
        write_waiters_.pop_front();
        if (*w.satisfied) continue;
        if (stack_ && w.timer_id && *w.timer_id != 0) {
            stack_->scheduler().cancel_event(*w.timer_id);
            *w.timer_id = 0;
        }
        if (w.try_claim && !w.try_claim()) {
            *w.satisfied = true;
            continue;
        }
        *w.satisfied = true;
        if (auto a = w.host_alive.lock(); a && *a) {
            if (w.out_slot) {
                *w.out_slot = TcpWriteResult{w.written_so_far, err};
            }
            if (stack_) {
                stack_->scheduler().schedule_host_now(local_.host, [alive_weak = w.host_alive, h = w.handle]() {
                    if (auto a2 = alive_weak.lock(); a2 && *a2) {
                        h.resume();
                    }
                });
            }
        }
    }
}

void TcpStream::fail_waiters(TcpError err) {
    fail_read_waiter(err);
    fail_write_waiters(err);
}

// ========================== TcpListener ==========================

TcpListener::AcceptAwaiter TcpListener::accept(std::optional<Duration> timeout) {
    return AcceptAwaiter{shared_from_this(), timeout, std::nullopt, {}};
}

bool TcpListener::AcceptAwaiter::await_ready() noexcept {
    if (!listener || listener->closed_) {
        result = std::nullopt;
        return true;
    }
    if (!listener->pending_.empty()) {
        result = std::move(listener->pending_.front());
        listener->pending_.pop_front();
        return true;
    }
    return false;
}

void TcpListener::AcceptAwaiter::await_suspend(std::coroutine_handle<> h) {
    if (listener->waiter_.has_value() && !*listener->waiter_->satisfied) {
        throw std::logic_error("DetLoom: concurrent co_await accept on the same TcpListener");
    }
    auto satisfied = std::make_shared<bool>(false);
    auto timer_id = std::make_shared<EventId>(0);
    auto try_claim = race_ctx.try_claim;
    listener->waiter_ = TcpListener::Waiter{listener->host_alive_, h, satisfied, timer_id, &result, try_claim};

    if (race_ctx.cancel_slot) {
        auto weak_l = std::weak_ptr<TcpListener>(listener);
        auto alive_weak = listener->host_alive_;
        Scheduler* sched = listener->stack_ ? &listener->stack_->scheduler() : nullptr;
        std::string hname = listener->local_.host;
        *race_ctx.cancel_slot = [weak_l, alive_weak, sched, hname, satisfied, timer_id, h]() {
            if (*satisfied) return;
            *satisfied = true;
            if (sched && *timer_id != 0) {
                sched->cancel_event(*timer_id);
                *timer_id = 0;
            }
            if (auto l = weak_l.lock()) {
                if (l->waiter_.has_value() && l->waiter_->satisfied == satisfied) {
                    l->waiter_.reset();
                }
            }
            if (sched) {
                sched->schedule_host_now(hname, [alive_weak, h]() {
                    if (auto a = alive_weak.lock(); a && *a) h.resume();
                });
            }
        };
    }

    if (timeout.has_value() && listener->stack_) {
        auto l_ptr = listener;
        auto alive_weak = listener->host_alive_;
        *timer_id = listener->stack_->scheduler().schedule_host_after(
            listener->local_.host, *timeout, [l_ptr, alive_weak, satisfied, try_claim, h]() {
                if (*satisfied) return;
                if (try_claim && !try_claim()) {
                    *satisfied = true;
                    if (l_ptr->waiter_.has_value() && l_ptr->waiter_->satisfied == satisfied) {
                        l_ptr->waiter_.reset();
                    }
                    return;
                }
                *satisfied = true;
                if (l_ptr->waiter_.has_value() && l_ptr->waiter_->satisfied == satisfied) {
                    l_ptr->waiter_.reset();
                }
                if (auto a = alive_weak.lock(); a && *a) {
                    h.resume();
                }
            });
    }
}

std::optional<std::shared_ptr<TcpStream>> TcpListener::AcceptAwaiter::await_resume() noexcept {
    return std::move(result);
}

void TcpListener::enqueue_connection(std::shared_ptr<TcpStream> stream) {
    if (closed_) {
        stream->reset();
        return;
    }
    if (waiter_.has_value() && !*waiter_->satisfied) {
        auto w = std::move(*waiter_);
        waiter_.reset();
        auto a = w.host_alive.lock();
        if (!a || !*a) {
            *w.satisfied = true;
            pending_.push_back(std::move(stream));
            return;
        }
        if (w.try_claim && !w.try_claim()) {
            *w.satisfied = true;
            if (stack_ && w.timer_id && *w.timer_id != 0) {
                stack_->scheduler().cancel_event(*w.timer_id);
                *w.timer_id = 0;
            }
            pending_.push_back(std::move(stream));
            return;
        }
        *w.satisfied = true;
        if (stack_ && w.timer_id && *w.timer_id != 0) {
            stack_->scheduler().cancel_event(*w.timer_id);
            *w.timer_id = 0;
        }
        if (w.out_slot) {
            *w.out_slot = std::move(stream);
        }
        if (stack_) {
            stack_->scheduler().schedule_host_now(local_.host, [alive_weak = w.host_alive, h = w.handle]() {
                if (auto a2 = alive_weak.lock(); a2 && *a2) {
                    h.resume();
                }
            });
        }
        return;
    }
    pending_.push_back(std::move(stream));
}

void TcpListener::close() {
    if (closed_) return;
    closed_ = true;
    for (auto& s : pending_) {
        if (s) s->reset();
    }
    pending_.clear();
    if (waiter_.has_value() && !*waiter_->satisfied) {
        auto w = std::move(*waiter_);
        waiter_.reset();
        if (stack_ && w.timer_id) stack_->scheduler().cancel_event(*w.timer_id);
        *w.satisfied = true;
        if (w.try_claim && !w.try_claim()) return;
        if (auto a = w.host_alive.lock(); a && *a) {
            if (w.out_slot) *w.out_slot = std::nullopt;
            if (stack_) {
                stack_->scheduler().schedule_host_now(local_.host, [alive_weak = w.host_alive, h = w.handle]() {
                    if (auto a2 = alive_weak.lock(); a2 && *a2) {
                        h.resume();
                    }
                });
            }
        }
    }
}

// ========================== TcpStack ==========================

Duration TcpStack::sample_oneway_latency() {
    const auto& fcfg = network_.fault_config();
    Duration d = fcfg.latency_dist.has_value()
                     ? sample_latency_dist(rng_, *fcfg.latency_dist)
                     : rng_.duration_range(fcfg.min_latency, fcfg.max_latency);
    if (fcfg.reorder_rate > 0.0 && rng_.chance(fcfg.reorder_rate)) {
        d = d + rng_.duration_range(Duration::zero(), fcfg.reorder_max_extra);
    }
    return d;
}

uint16_t TcpStack::alloc_ephemeral_port(const std::string& host) {
    uint16_t& next = next_ephemeral_port_[host];
    if (next < 49152) {
        next = 49152;
    }
    uint16_t port = next++;
    if (next == 0) {
        next = 49152;
    }
    return port;
}

void TcpStack::track_stream(const std::shared_ptr<TcpStream>& s) {
    auto& vec = host_streams_[s->local_endpoint().host];
    std::erase_if(vec, [](const std::weak_ptr<TcpStream>& wp) { return wp.expired(); });
    vec.push_back(s);
}

void TcpStack::register_pending_connect(std::string src_host, std::string dst_host,
                                        std::shared_ptr<bool> done,
                                        std::shared_ptr<bool> stalled_on_partition,
                                        std::function<void()> retry_now) {
    std::erase_if(pending_connects_, [](const PendingConnect& pc) { return !pc.done || *pc.done; });
    pending_connects_.push_back(PendingConnect{
        std::move(src_host), std::move(dst_host), std::move(done),
        std::move(stalled_on_partition), std::move(retry_now)
    });
}

std::shared_ptr<TcpListener> TcpStack::bind(const std::string& host, uint16_t port,
                                            std::weak_ptr<bool> host_alive) {
    Endpoint ep{host, port};
    auto listener = std::make_shared<TcpListener>(this, ep, std::move(host_alive));
    listeners_[ep] = listener;
    return listener;
}

TcpStack::ConnectAwaiter TcpStack::connect(const std::string& src_host,
                                           std::weak_ptr<bool> src_alive,
                                           const std::string& dst_host, uint16_t dst_port,
                                           std::optional<Duration> timeout) {
    return ConnectAwaiter{
        this,
        src_host,
        std::move(src_alive),
        Endpoint{dst_host, dst_port},
        timeout.value_or(cfg_.connect_timeout),
        std::nullopt
    };
}

void TcpStack::ConnectAwaiter::await_suspend(std::coroutine_handle<> h) {
    auto satisfied = std::make_shared<bool>(false);
    auto stalled = std::make_shared<bool>(false);
    auto timer_gen = std::make_shared<uint64_t>(0);
    auto retry_backoff = std::make_shared<Duration>(Duration::milliseconds(20));

    // Schedule timeout guard.
    const EventId timeout_id = stack->scheduler_.schedule_host_after(src_host, timeout, [alive_weak = src_alive, satisfied, h]() {
        if (*satisfied) return;
        *satisfied = true;
        if (auto a = alive_weak.lock(); a && *a) {
            h.resume();
        }
    });

    auto attempt = std::make_shared<std::function<void(uint64_t)>>();
    std::weak_ptr<std::function<void(uint64_t)>> attempt_weak = attempt;
    auto* stack_ptr = stack;
    std::string src = src_host;
    Endpoint target = dst;
    auto alive_weak = src_alive;
    auto* out_slot = &result;

    *attempt = [stack_ptr, src, target, alive_weak, satisfied, stalled, timer_gen, retry_backoff, out_slot, h, attempt_weak, timeout_id](uint64_t gen) {
        if (*satisfied || gen != *timer_gen) return;
        if (auto a = alive_weak.lock(); !a || !*a) {
            stack_ptr->scheduler_.cancel_event(timeout_id);
            *satisfied = true;
            return;
        }
        if (stack_ptr->network_.is_partitioned(src, target.host) ||
            stack_ptr->network_.is_partitioned(target.host, src)) {
            *stalled = true;
            // Retry SYN with deterministic exponential backoff until partition heals or timeout expires.
            if (auto fn = attempt_weak.lock()) {
                const Duration delay = *retry_backoff;
                *retry_backoff = Duration{std::min<int64_t>(Duration::milliseconds(200).ns,
                                                            retry_backoff->ns * 2)};
                ++stack_ptr->stats_.retransmissions;
                const uint64_t next_gen = ++(*timer_gen);
                stack_ptr->scheduler_.schedule_after(delay, [fn = std::move(fn), next_gen]() { (*fn)(next_gen); });
            }
            return;
        }

        *stalled = false;
        stack_ptr->scheduler_.cancel_event(timeout_id);
        auto it = stack_ptr->listeners_.find(target);
        std::shared_ptr<TcpListener> listener = (it != stack_ptr->listeners_.end()) ? it->second.lock() : nullptr;
        if (!listener || listener->is_closed()) {
            *satisfied = true;
            ++stack_ptr->stats_.connections_refused;
            *out_slot = std::nullopt;
            stack_ptr->scheduler_.schedule_host_now(src, [alive_weak, h]() {
                if (auto a2 = alive_weak.lock(); a2 && *a2) {
                    h.resume();
                }
            });
            return;
        }

        *satisfied = true;
        const uint64_t cid = stack_ptr->next_conn_id_++;
        const Endpoint client_ep{src, stack_ptr->alloc_ephemeral_port(src)};

        auto client_stream = std::make_shared<TcpStream>(
            stack_ptr, cid, client_ep, target, alive_weak, stack_ptr->cfg_.recv_buffer_bytes);
        auto server_stream = std::make_shared<TcpStream>(
            stack_ptr, cid, target, client_ep, listener->host_alive_, stack_ptr->cfg_.recv_buffer_bytes);

        client_stream->attach_peer(server_stream);
        server_stream->attach_peer(client_stream);

        stack_ptr->track_stream(client_stream);
        stack_ptr->track_stream(server_stream);
        ++stack_ptr->stats_.connections_opened;

        const TimePoint now = stack_ptr->scheduler_.now();
        stack_ptr->trace_.record(now, TraceKind::TcpConnect, src, target.host,
                                 "conn=" + std::to_string(cid) + " port=" + std::to_string(target.port));
        stack_ptr->trace_.record(now, TraceKind::TcpAccept, target.host, src,
                                 "conn=" + std::to_string(cid) + " port=" + std::to_string(target.port));

        listener->enqueue_connection(std::move(server_stream));
        *out_slot = std::move(client_stream);
        stack_ptr->scheduler_.schedule_host_now(src, [alive_weak, h]() {
            if (auto a2 = alive_weak.lock(); a2 && *a2) {
                h.resume();
            }
        });
    };

    stack->register_pending_connect(
        src, target.host, satisfied, stalled,
        [stack_ptr, satisfied, stalled, timer_gen, retry_backoff, attempt]() {
            if (*satisfied || !*stalled) return;
            *stalled = false;
            *retry_backoff = Duration::milliseconds(20);
            const uint64_t next_gen = ++(*timer_gen);
            const Duration rtt = stack_ptr->sample_oneway_latency() + stack_ptr->sample_oneway_latency();
            stack_ptr->scheduler_.schedule_after(rtt, [attempt, next_gen]() { (*attempt)(next_gen); });
        });

    // Schedule initial handshake attempt after simulated 1 RTT.
    const uint64_t init_gen = ++(*timer_gen);
    const Duration rtt = stack->sample_oneway_latency() + stack->sample_oneway_latency();
    stack->scheduler_.schedule_after(rtt, [attempt, init_gen]() { (*attempt)(init_gen); });
}

void TcpStack::on_network_heal() {
    for (auto& [_, vec] : host_streams_) {
        std::erase_if(vec, [](const std::weak_ptr<TcpStream>& wp) { return wp.expired(); });
        for (auto& ws : vec) {
            if (auto s = ws.lock()) {
                s->on_network_heal();
            }
        }
    }

    std::erase_if(pending_connects_, [](const PendingConnect& pc) { return !pc.done || *pc.done; });
    auto connects = pending_connects_;
    for (auto& pc : connects) {
        if (pc.done && !*pc.done && pc.stalled_on_partition && *pc.stalled_on_partition &&
            !network_.is_partitioned(pc.src_host, pc.dst_host) &&
            !network_.is_partitioned(pc.dst_host, pc.src_host) &&
            pc.retry_now) {
            pc.retry_now();
        }
    }
}

void TcpStack::on_host_crash(const std::string& host) {
    for (auto it = listeners_.begin(); it != listeners_.end(); ) {
        if (it->first.host == host) {
            if (auto l = it->second.lock()) {
                l->close();
            }
            it = listeners_.erase(it);
        } else {
            ++it;
        }
    }

    auto sit = host_streams_.find(host);
    if (sit != host_streams_.end()) {
        for (auto& ws : sit->second) {
            if (auto s = ws.lock()) {
                s->reset();
            }
        }
        sit->second.clear();
    }
}

} // namespace detloom

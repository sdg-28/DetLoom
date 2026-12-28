#pragma once

#include "detloom/detloom.hpp"
#include "detloom/failpoint.hpp"
#include "libnuraft/debugging_options.hxx"
#include "libnuraft/nuraft.hxx"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace detloom_nuraft {

constexpr uint16_t kRaftPort = 9000;

inline std::string msg_type_short(nuraft::msg_type t) {
    switch (t) {
        case nuraft::msg_type::request_vote_request:          return "RV";
        case nuraft::msg_type::request_vote_response:         return "RV_R";
        case nuraft::msg_type::append_entries_request:        return "AE";
        case nuraft::msg_type::append_entries_response:       return "AE_R";
        case nuraft::msg_type::pre_vote_request:              return "PV";
        case nuraft::msg_type::pre_vote_response:             return "PV_R";
        case nuraft::msg_type::install_snapshot_request:      return "SNP";
        case nuraft::msg_type::install_snapshot_response:     return "SNP_R";
        case nuraft::msg_type::client_request:                return "CLI";
        case nuraft::msg_type::add_server_request:            return "ADD";
        case nuraft::msg_type::add_server_response:           return "ADD_R";
        case nuraft::msg_type::remove_server_request:         return "REM";
        case nuraft::msg_type::remove_server_response:        return "REM_R";
        case nuraft::msg_type::sync_log_request:              return "SYNC";
        case nuraft::msg_type::sync_log_response:             return "SYNC_R";
        case nuraft::msg_type::join_cluster_request:          return "JOIN";
        case nuraft::msg_type::join_cluster_response:         return "JOIN_R";
        case nuraft::msg_type::leave_cluster_request:         return "LEAVE";
        case nuraft::msg_type::leave_cluster_response:        return "LEAVE_R";
        default:                                              return "MSG";
    }
}

class NullLogger : public nuraft::logger {
public:
    explicit NullLogger(bool verbose = false, std::string prefix = {})
        : verbose_(verbose), prefix_(std::move(prefix)) {}
    void put_details(int level, const char* /*source_file*/,
                     const char* func_name, size_t line_number,
                     const std::string& log_line) override {
        if (verbose_ && level <= 4) {
            std::cerr << "[" << prefix_ << " L" << level << " " << func_name << ":"
                      << line_number << "] " << log_line << "\n";
        }
    }
    void set_level(int /*l*/) override {}
    int get_level() override { return verbose_ ? 4 : 0; }
private:
    bool verbose_ = false;
    std::string prefix_;
};

// Thin subclass of unmodified upstream nuraft::raft_server exposing protected hooks
// for single-threaded deterministic execution on DetLoom's Scheduler (0 OS threads).
class SimRaftServer : public nuraft::raft_server {
public:
    SimRaftServer(nuraft::context* ctx, const init_options& opt)
        : nuraft::raft_server(ctx, opt) {}

    void start_deterministic(bool skip_initial_election_timeout = false) {
        start_server(skip_initial_election_timeout);
    }

    void exec_commit() {
        if (!stopping_) {
            commit_in_bg_exec(0);
        }
    }

    void exec_append() {
        if (!stopping_) {
            append_entries_in_bg_exec();
        }
    }

    // NuRaft's handle_election_timeout() checks wall-clock elapsed time on
    // `last_election_timer_reset_` against `election_timeout_lower_bound_`.
    // Setting it 60s in the past right before firing our virtual election timer
    // eliminates wall-clock nondeterminism without modifying upstream NuRaft.
    void prepare_virtual_election_timeout() {
        last_election_timer_reset_.reset(-60000);
    }

    void sync_virtual_hb_elapsed(bool hb_expired) {
        last_election_timer_reset_.reset(hb_expired ? -60000 : 0);
    }

    nuraft::ptr<nuraft::resp_msg> deliver_rpc(nuraft::req_msg& req) {
        return process_req(req, req_ext_params());
    }
};

struct NuRaftSystemExitException {
    int32_t node_id = 0;
    int exit_code = 0;
};

// Single-threaded deterministic global_mgr passed via nuraft::context::custom_global_mgr_.
// Replaces NuRaft's background commit/append OS threads with DetLoom host-scheduled events.
class DetLoomGlobalMgr : public nuraft::global_mgr {
public:
    explicit DetLoomGlobalMgr(detloom::Sim& sim) : sim_(sim) {}

    void register_server(nuraft::raft_server* srv, std::string host_name,
                         std::weak_ptr<bool> host_alive) {
        ServerSlot slot;
        slot.host_name = std::move(host_name);
        slot.host_alive = std::move(host_alive);
        slots_[srv] = std::move(slot);
    }

    void init_raft_server(nuraft::raft_server* /*server*/) override {}

    void close_raft_server(nuraft::raft_server* server) override {
        auto it = slots_.find(server);
        if (it != slots_.end()) {
            it->second.closed = true;
            slots_.erase(it);
        }
    }

    void request_append(nuraft::ptr<nuraft::raft_server> server) override {
        auto it = slots_.find(server.get());
        if (it == slots_.end() || it->second.closed || it->second.append_queued) return;
        it->second.append_queued = true;
        const std::string host = it->second.host_name;
        auto alive = it->second.host_alive;
        sim_.scheduler().schedule_host_now(host, [this, server, alive]() {
            auto alive_lock = alive.lock();
            if (!alive_lock || !(*alive_lock)) return;
            auto sit = slots_.find(server.get());
            if (sit == slots_.end() || sit->second.closed) return;
            sit->second.append_queued = false;
            try {
                static_cast<SimRaftServer*>(server.get())->exec_append();
            } catch (const NuRaftSystemExitException&) {
                // Recorded in StorageErrors::fatal_exit; Sim stops on NuRaftFatalExit invariant.
            }
        });
    }

    void request_commit(nuraft::ptr<nuraft::raft_server> server) override {
        auto it = slots_.find(server.get());
        if (it == slots_.end() || it->second.closed || it->second.commit_queued) return;
        it->second.commit_queued = true;
        const std::string host = it->second.host_name;
        auto alive = it->second.host_alive;
        sim_.scheduler().schedule_host_now(host, [this, server, alive]() {
            auto alive_lock = alive.lock();
            if (!alive_lock || !(*alive_lock)) return;
            auto sit = slots_.find(server.get());
            if (sit == slots_.end() || sit->second.closed) return;
            sit->second.commit_queued = false;
            try {
                static_cast<SimRaftServer*>(server.get())->exec_commit();
            } catch (const NuRaftSystemExitException&) {
                // Recorded in StorageErrors::fatal_exit; Sim stops on NuRaftFatalExit invariant.
            }
        });
    }

private:
    struct ServerSlot {
        std::string host_name;
        std::weak_ptr<bool> host_alive;
        bool closed = false;
        bool commit_queued = false;
        bool append_queued = false;
    };

    detloom::Sim& sim_;
    // Pure lookup table (never iterated), avoiding pointer-order dependence.
    std::unordered_map<nuraft::raft_server*, ServerSlot> slots_;
};

// Bridges NuRaft's delayed_task_scheduler to DetLoom's virtual clock & seeded Rng.
class DetLoomTimerScheduler : public nuraft::delayed_task_scheduler {
public:
    DetLoomTimerScheduler(detloom::Scheduler& scheduler,
                          detloom::Rng& rng,
                          std::string host_name,
                          std::weak_ptr<bool> host_alive,
                          int32_t election_min_ms = 150,
                          int32_t election_max_ms = 300)
        : scheduler_(scheduler),
          rng_(rng),
          host_name_(std::move(host_name)),
          host_alive_(std::move(host_alive)),
          election_min_ms_(election_min_ms),
          election_max_ms_(election_max_ms) {}

    void attach_server(SimRaftServer* srv) { server_ = srv; }
    void detach_server() {
        server_ = nullptr;
        // Iterate deterministic integer sequence order rather than heap pointer addresses.
        for (const auto& [seq, ev_id] : active_events_by_seq_) {
            (void)seq;
            scheduler_.cancel_event(ev_id);
        }
        active_events_by_seq_.clear();
        task_to_seq_.clear();
    }

    void mark_valid_hb_received() {
        last_hb_at_ = scheduler_.now();
    }

    bool is_virtual_hb_expired() const {
        return (scheduler_.now() - last_hb_at_) >
               detloom::Duration::milliseconds(election_min_ms_);
    }

    void schedule(nuraft::ptr<nuraft::delayed_task>& task, nuraft::int32 milliseconds) override {
        if (!task) return;
        cancel_existing(task.get());
        task->reset();

        int64_t delay_ms = milliseconds;
        if (task->get_type() == nuraft::timer_task_type::election_timer) {
            const uint64_t lo = static_cast<uint64_t>(std::max<int32_t>(1, election_min_ms_));
            const uint64_t hi = static_cast<uint64_t>(std::max<int32_t>(election_min_ms_, election_max_ms_));
            delay_ms = static_cast<int64_t>(rng_.range_u64(lo, hi));
        } else if (delay_ms <= 0) {
            delay_ms = 1;
        }

        nuraft::delayed_task* raw = task.get();
        const uint64_t seq = next_seq_++;
        auto alive = host_alive_;
        const detloom::EventId ev_id = scheduler_.schedule_host_after(
            host_name_, detloom::Duration::milliseconds(delay_ms),
            [this, task, raw, seq, alive]() {
                active_events_by_seq_.erase(seq);
                auto tit = task_to_seq_.find(raw);
                if (tit != task_to_seq_.end() && tit->second == seq) {
                    task_to_seq_.erase(tit);
                }
                auto alive_lock = alive.lock();
                if (!alive_lock || !(*alive_lock) || !server_) return;
                if (task->get_type() == nuraft::timer_task_type::election_timer) {
                    server_->prepare_virtual_election_timeout();
                }
                try {
                    task->execute();
                } catch (const NuRaftSystemExitException&) {
                    // Recorded in StorageErrors::fatal_exit; Sim stops on NuRaftFatalExit invariant.
                }
            });
        task_to_seq_[raw] = seq;
        active_events_by_seq_[seq] = ev_id;
    }

private:
    void cancel_existing(nuraft::delayed_task* raw) {
        auto tit = task_to_seq_.find(raw);
        if (tit != task_to_seq_.end()) {
            const uint64_t seq = tit->second;
            task_to_seq_.erase(tit);
            auto eit = active_events_by_seq_.find(seq);
            if (eit != active_events_by_seq_.end()) {
                scheduler_.cancel_event(eit->second);
                active_events_by_seq_.erase(eit);
            }
        }
    }

    void cancel_impl(nuraft::ptr<nuraft::delayed_task>& task) override {
        if (!task) return;
        cancel_existing(task.get());
    }

    detloom::Scheduler& scheduler_;
    detloom::Rng& rng_;
    std::string host_name_;
    std::weak_ptr<bool> host_alive_;
    int32_t election_min_ms_ = 150;
    int32_t election_max_ms_ = 300;
    SimRaftServer* server_ = nullptr;
    detloom::TimePoint last_hb_at_ = detloom::TimePoint::epoch();
    uint64_t next_seq_ = 1;
    std::map<uint64_t, detloom::EventId> active_events_by_seq_;
    std::unordered_map<nuraft::delayed_task*, uint64_t> task_to_seq_;
};

// Crash-consistent NuRaft log_store backed by DetLoom's VirtualDisk.
struct StorageErrors : detloom::storage::FaultClassification {
    std::optional<std::string> fatal_exit;
    uint64_t nodes_removed = 0;
};

class FramedStorage {
protected:
    FramedStorage(StorageErrors& errors, detloom::HostDisk disk, bool durable)
        : errors_(errors), disk_(std::move(disk)), durable_fsync_(durable) {}

    StorageErrors& errors_;
    detloom::HostDisk disk_;
    bool durable_fsync_;

    bool check(detloom::DiskResult result, const char* op) {
        return detloom::storage::check_disk_result(disk_, result, op, errors_);
    }

    static uint64_t fnv1a_64(std::string_view sv) noexcept {
        return detloom::storage::fnv1a_64(sv);
    }

    static void append_u64(std::string& out, uint64_t v) {
        detloom::storage::append_u64(out, v);
    }

    static bool read_u64(std::string_view in, size_t& pos, uint64_t& v) noexcept {
        return detloom::storage::read_u64(in, pos, v);
    }

    // Validate explicit [len][fnv1a_64][payload] framing before passing bytes to NuRaft's
    // deserialize() (whose buffer_serializer::get_cstr() calls unbounded strlen()).
    std::optional<std::string> read_framed_file(const std::string& path) {
        return detloom::storage::read_framed_file(disk_, path);
    }

    bool write_file(const std::string& path, const std::string& bytes, bool durable) {
        const std::string tmp = (path == "raft_log.bin") ? "raft_log.tmp" : (path + ".tmp");
        return detloom::storage::write_framed_file(disk_, path, bytes, durable, errors_, tmp);
    }
};

class VirtualDiskLogStore : private FramedStorage, public nuraft::log_store {
public:
    VirtualDiskLogStore(detloom::HostDisk disk, bool durable_fsync, StorageErrors& error)
        : FramedStorage(error, std::move(disk), durable_fsync) {
        reload_from_disk();
    }

    nuraft::ulong next_slot() const override {
        return start_idx_ + logs_.size();
    }

    nuraft::ulong start_index() const override {
        return start_idx_;
    }

    nuraft::ptr<nuraft::log_entry> last_entry() const override {
        if (logs_.empty()) {
            return dummy_entry_;
        }
        return logs_.back();
    }

    nuraft::ulong append(nuraft::ptr<nuraft::log_entry>& entry) override {
        nuraft::ptr<nuraft::log_entry> cloned = clone_entry(entry);
        const nuraft::ulong idx = next_slot();
        logs_.push_back(cloned);
        persist_to_disk(durable_fsync_);
        return idx;
    }

    void write_at(nuraft::ulong index, nuraft::ptr<nuraft::log_entry>& entry) override {
        if (index < start_idx_) return;
        const size_t offset = static_cast<size_t>(index - start_idx_);
        if (offset < logs_.size()) {
            logs_.resize(offset);
        }
        while (logs_.size() < offset) {
            logs_.push_back(dummy_entry_);
        }
        logs_.push_back(clone_entry(entry));
        persist_to_disk(durable_fsync_);
    }

    void end_of_append_batch(nuraft::ulong /*start*/, nuraft::ulong /*cnt*/) override {
        if (durable_fsync_) {
            if (!check(disk_.fsync_sync(kLogFile), "fsync_sync")) return;
        }
    }

    nuraft::ptr<std::vector<nuraft::ptr<nuraft::log_entry>>>
    log_entries(nuraft::ulong start, nuraft::ulong end) override {
        auto ret = nuraft::cs_new<std::vector<nuraft::ptr<nuraft::log_entry>>>();
        if (start >= end || start < start_idx_) return ret;
        for (nuraft::ulong i = start; i < end && i < next_slot(); ++i) {
            ret->push_back(clone_entry(logs_[static_cast<size_t>(i - start_idx_)]));
        }
        return ret;
    }

    nuraft::ptr<nuraft::log_entry> entry_at(nuraft::ulong index) override {
        if (index < start_idx_ || index >= next_slot()) {
            return nullptr;
        }
        return clone_entry(logs_[static_cast<size_t>(index - start_idx_)]);
    }

    nuraft::ulong term_at(nuraft::ulong index) override {
        if (index < start_idx_ || index >= next_slot()) {
            return 0;
        }
        return logs_[static_cast<size_t>(index - start_idx_)]->get_term();
    }

    nuraft::ptr<nuraft::buffer> pack(nuraft::ulong index, nuraft::int32 cnt) override {
        std::vector<nuraft::ptr<nuraft::buffer>> bufs;
        size_t total = sizeof(int32_t);
        for (nuraft::int32 i = 0; i < cnt; ++i) {
            auto e = entry_at(index + static_cast<nuraft::ulong>(i));
            if (!e) break;
            auto b = e->serialize();
            total += sizeof(int32_t) + b->size();
            bufs.push_back(b);
        }
        auto out = nuraft::buffer::alloc(total);
        out->put(static_cast<int32_t>(bufs.size()));
        for (auto& b : bufs) {
            out->put(static_cast<int32_t>(b->size()));
            out->put(*b);
        }
        out->pos(0);
        return out;
    }

    void apply_pack(nuraft::ulong index, nuraft::buffer& pack) override {
        pack.pos(0);
        const int32_t count = pack.get_int();
        for (int32_t i = 0; i < count; ++i) {
            const int32_t sz = pack.get_int();
            auto buf = nuraft::buffer::alloc(static_cast<size_t>(sz));
            pack.get(buf);
            buf->pos(0);
            auto le = nuraft::log_entry::deserialize(*buf);
            write_at(index + static_cast<nuraft::ulong>(i), le);
        }
    }

    bool compact(nuraft::ulong last_log_index) override {
        if (last_log_index < start_idx_) return true;
        const nuraft::ulong new_start = last_log_index + 1;
        const size_t drop_cnt = (new_start >= next_slot())
            ? logs_.size()
            : static_cast<size_t>(new_start - start_idx_);
        std::string blob;
        append_u64(blob, static_cast<uint64_t>(new_start));
        append_u64(blob, static_cast<uint64_t>(logs_.size() - drop_cnt));
        for (size_t i = drop_cnt; i < logs_.size(); ++i) {
            auto ser = logs_[i]->serialize();
            append_u64(blob, static_cast<uint64_t>(ser->size()));
            blob.append(reinterpret_cast<const char*>(ser->data_begin()), ser->size());
        }
        if (!write_file(kLogFile, blob, durable_fsync_)) {
            return false;
        }
        if (drop_cnt >= logs_.size()) {
            logs_.clear();
        } else if (drop_cnt > 0) {
            logs_.erase(logs_.begin(), logs_.begin() + static_cast<std::ptrdiff_t>(drop_cnt));
        }
        start_idx_ = new_start;
        dirty_persist_failed_ = false;
        return true;
    }

    bool flush() override {
        if (dirty_persist_failed_) {
            if (!persist_to_disk(durable_fsync_)) return false;
        }
        if (durable_fsync_) {
            if (!check(disk_.fsync_sync(kLogFile), "fsync_sync")) return false;
        }
        return true;
    }

private:
    static constexpr const char* kLogFile = "raft_log.bin";

    static nuraft::ptr<nuraft::log_entry> clone_entry(const nuraft::ptr<nuraft::log_entry>& src) {
        if (!src) return nullptr;
        auto buf = nuraft::buffer::clone(src->get_buf());
        buf->pos(0);
        // Zero out NuRaft's wall-clock get_timeofday_us() timestamp so serialized disk bytes
        // and VirtualDisk hashes are 100% deterministic across repeated runs and machines.
        return nuraft::cs_new<nuraft::log_entry>(
            src->get_term(), buf, src->get_val_type(), 0);
    }

    bool persist_to_disk(bool do_fsync) {
        std::string blob;
        append_u64(blob, static_cast<uint64_t>(start_idx_));
        append_u64(blob, static_cast<uint64_t>(logs_.size()));
        for (const auto& entry : logs_) {
            auto ser = entry->serialize();
            append_u64(blob, static_cast<uint64_t>(ser->size()));
            blob.append(reinterpret_cast<const char*>(ser->data_begin()), ser->size());
        }
        const bool ok = write_file(kLogFile, blob, do_fsync);
        dirty_persist_failed_ = !ok;
        return ok;
    }

    void reload_from_disk() {
        auto data = read_framed_file(kLogFile);
        if (!data || data->empty()) {
            start_idx_ = 1;
            logs_.clear();
            return;
        }
        std::string_view view(*data);
        size_t pos = 0;
        uint64_t s_idx = 1;
        uint64_t count = 0;
        if (!read_u64(view, pos, s_idx) || !read_u64(view, pos, count)) {
            start_idx_ = 1;
            logs_.clear();
            return;
        }
        std::vector<nuraft::ptr<nuraft::log_entry>> loaded;
        constexpr size_t header = sizeof(nuraft::ulong) + 1; // term and value type
        if (!s_idx || count > (view.size() - pos) / (8 + header) ||
            s_idx > std::numeric_limits<nuraft::ulong>::max() - count) return;
        loaded.reserve(static_cast<size_t>(count));
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t sz = 0;
            if (!read_u64(view, pos, sz) || sz < header || sz >= 0x80000000ULL || sz > view.size() - pos) {
                return;
            }
            auto buf = nuraft::buffer::alloc(static_cast<size_t>(sz));
            std::memcpy(buf->data_begin(), view.data() + pos, static_cast<size_t>(sz));
            buf->pos(0);
            pos += static_cast<size_t>(sz);
            try {
                auto entry = nuraft::log_entry::deserialize(*buf);
                if (!entry) return;
                loaded.push_back(std::move(entry));
            } catch (...) {
                return;
            }
        }
        if (pos != view.size()) return;
        start_idx_ = static_cast<nuraft::ulong>(s_idx);
        logs_ = std::move(loaded);
    }

    nuraft::ulong start_idx_ = 1;
    bool dirty_persist_failed_ = false;
    std::vector<nuraft::ptr<nuraft::log_entry>> logs_;
    nuraft::ptr<nuraft::log_entry> dummy_entry_ =
        nuraft::cs_new<nuraft::log_entry>(0, nuraft::buffer::alloc(0));
};

// Crash-consistent NuRaft state_mgr backed by DetLoom's VirtualDisk.
class VirtualDiskStateMgr : private FramedStorage, public nuraft::state_mgr {
public:
    VirtualDiskStateMgr(int32_t srv_id,
                        const std::vector<std::pair<int32_t, std::string>>& cluster_members,
                        detloom::HostDisk disk,
                        bool durable_fsync, StorageErrors& error)
        : FramedStorage(error, std::move(disk), durable_fsync), my_id_(srv_id),
          log_store_(nuraft::cs_new<VirtualDiskLogStore>(disk_, durable_fsync, error)) {
        default_config_ = nuraft::cs_new<nuraft::cluster_config>();
        for (const auto& [id, ep] : cluster_members) {
            default_config_->get_servers().push_back(
                nuraft::cs_new<nuraft::srv_config>(id, ep));
        }
    }

    nuraft::ptr<nuraft::cluster_config> load_config() override {
        auto payload = read_framed_file(kConfigFile);
        if (payload && !payload->empty()) {
            try {
                auto buf = nuraft::buffer::alloc(payload->size());
                std::memcpy(buf->data_begin(), payload->data(), payload->size());
                buf->pos(0);
                return nuraft::cluster_config::deserialize(*buf);
            } catch (...) {
                // Fall back to default config if NuRaft rejects the payload.
            }
        }
        auto ser = default_config_->serialize();
        ser->pos(0);
        return nuraft::cluster_config::deserialize(*ser);
    }

    void save_config(const nuraft::cluster_config& config) override {
        auto ser = config.serialize();
        std::string bytes(reinterpret_cast<const char*>(ser->data_begin()), ser->size());
        write_file(kConfigFile, bytes, durable_fsync_);
    }

    void save_state(const nuraft::srv_state& state) override {
        auto ser = state.serialize();
        std::string bytes(reinterpret_cast<const char*>(ser->data_begin()), ser->size());
        write_file(kStateFile, bytes, durable_fsync_);
    }

    nuraft::ptr<nuraft::srv_state> read_state() override {
        auto payload = read_framed_file(kStateFile);
        if (!payload || payload->empty()) {
            return nullptr;
        }
        try {
            auto buf = nuraft::buffer::alloc(payload->size());
            std::memcpy(buf->data_begin(), payload->data(), payload->size());
            buf->pos(0);
            return nuraft::srv_state::deserialize(*buf);
        } catch (...) {
            // Torn or invalid srv_state.bin after un-fsynced crash -> lost term/voted_for!
            return nullptr;
        }
    }

    nuraft::ptr<nuraft::log_store> load_log_store() override {
        return log_store_;
    }

    nuraft::int32 server_id() override { return my_id_; }

    void system_exit(const int exit_code) override {
        // Intercept NuRaft's system_exit() before upstream calls `_sys_exit(-1)` (::exit(-1)).
        // N3_removed_from_cluster (-3) is NuRaft's expected shutdown signal after remove_srv();
        // N22_unrecoverable_isolation (-22) is a non-fatal isolation advisory (no _sys_exit(-1));
        // all other codes are recorded as a deterministic NuRaftFatalExit invariant violation.
        if (exit_code == nuraft::raft_err::N22_unrecoverable_isolation) {
            return;
        }
        aborted_ = true;
        if (exit_code == nuraft::raft_err::N3_removed_from_cluster) {
            ++errors_.nodes_removed;
        } else if (!errors_.fatal_exit) {
            std::ostringstream oss;
            oss << "node n" << my_id_ << " invoked system_exit(" << exit_code << ")";
            if (exit_code <= 0 && exit_code >= nuraft::raft_err::N23_precommit_order_inversion) {
                const char* msg = nuraft::raft_err_msg[-exit_code];
                if (msg && *msg) {
                    oss << ": " << msg;
                }
            }
            errors_.fatal_exit = oss.str();
        }
        throw NuRaftSystemExitException{my_id_, exit_code};
    }

    bool aborted() const noexcept { return aborted_; }

private:
    static constexpr const char* kStateFile = "srv_state.bin";
    static constexpr const char* kConfigFile = "cluster_config.bin";

    int32_t my_id_ = 0;
    bool aborted_ = false;
    nuraft::ptr<nuraft::cluster_config> default_config_;
    nuraft::ptr<VirtualDiskLogStore> log_store_;
};

// Shared cluster-wide safety oracle & in-flight RPC registry (one per Sim instance).
struct CommittedRecord {
    int32_t node_id = 0;
    uint64_t term = 0;
    std::string payload;
    detloom::TimePoint committed_at = detloom::TimePoint::epoch();
};

struct InFlightRpc {
    uint64_t id = 0;
    std::string src_host;
    std::string dst_host;
    std::weak_ptr<bool> src_alive;
    std::shared_ptr<bool> client_abandoned;
    nuraft::ptr<nuraft::req_msg> req;
    nuraft::ptr<nuraft::resp_msg> resp;
    nuraft::rpc_handler when_done;
    detloom::EventId timeout_ev = 0;
    bool req_delivered = false;
    bool done = false;
};

class KvStateMachine;

struct ClusterEnv {
    explicit ClusterEnv(detloom::Sim& s) : sim(s), global_mgr(s) {}

    detloom::Sim& sim;
    DetLoomGlobalMgr global_mgr;
    uint64_t next_rpc_id = 1;
    std::map<uint64_t, InFlightRpc> inflight_rpcs;
    std::map<int32_t, nuraft::ptr<SimRaftServer>> active_servers;
    std::map<int32_t, nuraft::ptr<KvStateMachine>> active_state_machines;

    // Raft Safety Oracle state:
    // Maps log_idx -> first committed app payload observed anywhere in the cluster.
    std::map<uint64_t, CommittedRecord> canonical_commits;
    // Per-node committed app entries (persists across crashes to catch rollbacks!).
    std::map<int32_t, std::map<uint64_t, CommittedRecord>> node_commits;
    // Maps term -> node_id of first leader elected in that term.
    std::map<uint64_t, int32_t> leader_per_term;

    StorageErrors storage_errors;
    std::optional<std::string> safety_violation;
    std::optional<std::string> election_violation;
    std::optional<std::string> snapshot_violation;
    uint64_t total_commits = 0;
    uint64_t total_client_writes_submitted = 0;
    uint64_t total_client_writes_acked = 0;
    uint64_t leader_elections = 0;
    uint64_t total_snapshots_created = 0;
    uint64_t total_snapshots_applied = 0;
    uint64_t total_srv_added = 0;
    uint64_t total_srv_removed = 0;
    uint64_t total_lin_puts_completed = 0;
    uint64_t total_lin_gets_completed = 0;
    uint64_t total_lin_cas_completed = 0;

    void record_commit(int32_t node_id, uint64_t log_idx, uint64_t term,
                       const std::string& payload) {
        ++total_commits;
        sim.mark_reached("nuraft_app_commit");
        sim.trace().record(sim.now(), detloom::TraceKind::Note,
                           "n" + std::to_string(node_id), {},
                           "COMMIT idx=" + std::to_string(log_idx) +
                               " t=" + std::to_string(term) + " " + payload);

        CommittedRecord rec{node_id, term, payload, sim.now()};

        auto& per_node = node_commits[node_id];
        auto nit = per_node.find(log_idx);
        if (nit != per_node.end() && nit->second.payload != payload) {
            if (!safety_violation) {
                std::ostringstream oss;
                oss << "node n" << node_id << " rolled back & re-committed log_idx=" << log_idx
                    << ": previously '" << nit->second.payload << "' (term " << nit->second.term
                    << "), now '" << payload << "' (term " << term << ")";
                safety_violation = oss.str();
            }
        } else {
            per_node[log_idx] = rec;
        }

        auto cit = canonical_commits.find(log_idx);
        if (cit == canonical_commits.end()) {
            canonical_commits.emplace(log_idx, rec);
        } else if (cit->second.payload != payload) {
            if (!safety_violation) {
                std::ostringstream oss;
                oss << "State Machine Safety violated at log_idx=" << log_idx
                    << ": node n" << cit->second.node_id << " committed '" << cit->second.payload
                    << "' (term " << cit->second.term << " @ "
                    << (cit->second.committed_at - detloom::TimePoint::epoch()).to_ms() << "ms), "
                    << "but node n" << node_id << " committed '" << payload
                    << "' (term " << term << " @ "
                    << (sim.now() - detloom::TimePoint::epoch()).to_ms() << "ms)";
                safety_violation = oss.str();
            }
        }
    }

    void record_leader(int32_t node_id, uint64_t term) {
        ++leader_elections;
        sim.mark_reached("nuraft_leader_elected");
        sim.trace().record(sim.now(), detloom::TraceKind::Note,
                           "n" + std::to_string(node_id), {},
                           "BECOME_LEADER t=" + std::to_string(term));
        auto it = leader_per_term.find(term);
        if (it == leader_per_term.end()) {
            leader_per_term.emplace(term, node_id);
        } else if (it->second != node_id) {
            if (!election_violation) {
                std::ostringstream oss;
                oss << "Two leaders elected in term " << term << ": n" << it->second
                    << " and n" << node_id;
                election_violation = oss.str();
            }
        }
    }

    std::map<std::string, std::string> canonical_kv_at(uint64_t max_log_idx) const {
        std::map<std::string, std::string> kv;
        for (const auto& [idx, rec] : canonical_commits) {
            if (idx > max_log_idx) break;
            if (rec.payload.starts_with("CAS:")) {
                const auto p1 = rec.payload.find(':', 4);
                const auto p2 = (p1 == std::string::npos) ? std::string::npos : rec.payload.find(':', p1 + 1);
                if (p1 != std::string::npos && p2 != std::string::npos) {
                    const std::string k = rec.payload.substr(4, p1 - 4);
                    const std::string exp = rec.payload.substr(p1 + 1, p2 - p1 - 1);
                    const std::string nv = rec.payload.substr(p2 + 1);
                    auto it = kv.find(k);
                    const std::string cur = (it != kv.end()) ? it->second : std::string{};
                    if (cur == exp) kv[k] = nv;
                }
                continue;
            }
            if (rec.payload.starts_with("GET:")) continue;
            const auto eq = rec.payload.find('=');
            if (eq != std::string::npos) {
                kv[rec.payload.substr(0, eq)] = rec.payload.substr(eq + 1);
            }
        }
        return kv;
    }

    void record_snapshot_created(int32_t node_id, uint64_t log_idx, uint64_t term) {
        ++total_snapshots_created;
        sim.mark_reached("nuraft_snapshot_created");
        sim.trace().record(sim.now(), detloom::TraceKind::Note,
                           "n" + std::to_string(node_id), {},
                           "SNAP_CREATE idx=" + std::to_string(log_idx) +
                               " t=" + std::to_string(term));
    }

    void record_snapshot_applied(int32_t node_id, uint64_t log_idx, uint64_t term,
                                 const std::map<std::string, std::string>& kv) {
        ++total_snapshots_applied;
        sim.mark_reached("nuraft_snapshot_applied");
        sim.trace().record(sim.now(), detloom::TraceKind::Note,
                           "n" + std::to_string(node_id), {},
                           "SNAP_APPLY idx=" + std::to_string(log_idx) +
                               " t=" + std::to_string(term) +
                               " keys=" + std::to_string(kv.size()));

        const auto expected = canonical_kv_at(log_idx);
        if (kv != expected && !snapshot_violation) {
            std::ostringstream oss;
            oss << "Snapshot State Machine Safety violated on n" << node_id
                << " at log_idx=" << log_idx << " (term " << term << "): got "
                << kv.size() << " keys, expected " << expected.size() << " keys";
            for (const auto& [k, v] : expected) {
                auto it = kv.find(k);
                if (it == kv.end()) {
                    oss << " [missing " << k << "=" << v << "]";
                    break;
                } else if (it->second != v) {
                    oss << " [mismatch " << k << ": got '" << it->second
                        << "', expected '" << v << "']";
                    break;
                }
            }
            for (const auto& [k, v] : kv) {
                if (expected.find(k) == expected.end()) {
                    oss << " [extra " << k << "=" << v << "]";
                    break;
                }
            }
            snapshot_violation = oss.str();
        }
    }
};

// KV State Machine recording every committed application log into ClusterEnv's Safety Oracle.
class KvStateMachine : private FramedStorage, public nuraft::state_machine {
public:
    KvStateMachine(int32_t node_id, ClusterEnv& env,
                   detloom::HostDisk disk,
                   bool durable_fsync,
                   bool snapshots_enabled,
                   std::function<uint64_t()> current_term_fn,
                   std::function<uint64_t(uint64_t)> term_at_fn)
        : FramedStorage(env.storage_errors, std::move(disk), durable_fsync),
          node_id_(node_id),
          env_(env),
          snapshots_enabled_(snapshots_enabled),
          current_term_fn_(std::move(current_term_fn)),
          term_at_fn_(std::move(term_at_fn)) {
        if (snapshots_enabled_) {
            reload_snapshot_from_disk();
            reload_staging_from_disk();
        }
    }

    std::string local_get(const std::string& key) const {
        auto it = kv_.find(key);
        return (it != kv_.end()) ? it->second : std::string{};
    }

    nuraft::ptr<nuraft::buffer> commit(const nuraft::ulong log_idx,
                                       nuraft::buffer& data) override {
        std::string payload;
        if (data.size() > 0) {
            payload.assign(reinterpret_cast<const char*>(data.data_begin()), data.size());
        }
        uint64_t entry_term = term_at_fn_ ? term_at_fn_(log_idx) : 0;
        if (entry_term == 0 && current_term_fn_) {
            entry_term = current_term_fn_();
        }
        last_committed_idx_ = log_idx;

        if (payload.starts_with("GET:")) {
            const std::string key = payload.substr(4);
            const std::string val = local_get(key);
            env_.record_commit(node_id_, static_cast<uint64_t>(log_idx), entry_term, payload);
            auto ret = nuraft::buffer::alloc(1 + val.size());
            ret->put(static_cast<nuraft::byte>(1));
            if (!val.empty()) {
                std::memcpy(ret->data_begin() + 1, val.data(), val.size());
            }
            ret->pos(0);
            return ret;
        }
        if (payload.starts_with("CAS:")) {
            const auto p1 = payload.find(':', 4);
            const auto p2 = (p1 == std::string::npos) ? std::string::npos : payload.find(':', p1 + 1);
            bool swapped = false;
            if (p1 != std::string::npos && p2 != std::string::npos) {
                const std::string key = payload.substr(4, p1 - 4);
                const std::string exp = payload.substr(p1 + 1, p2 - p1 - 1);
                const std::string nv = payload.substr(p2 + 1);
                if (local_get(key) == exp) {
                    kv_[key] = nv;
                    swapped = true;
                }
            }
            env_.record_commit(node_id_, static_cast<uint64_t>(log_idx), entry_term, payload);
            const std::string tag = swapped ? "OK" : "FAIL";
            auto ret = nuraft::buffer::alloc(tag.size());
            std::memcpy(ret->data_begin(), tag.data(), tag.size());
            ret->pos(0);
            return ret;
        }

        // Parse "k=v"
        const auto eq = payload.find('=');
        if (eq != std::string::npos) {
            kv_[payload.substr(0, eq)] = payload.substr(eq + 1);
        }

        env_.record_commit(node_id_, static_cast<uint64_t>(log_idx), entry_term, payload);

        auto ret = nuraft::buffer::alloc(sizeof(uint64_t));
        ret->put(static_cast<uint64_t>(log_idx));
        ret->pos(0);
        return ret;
    }

    int read_logical_snp_obj(nuraft::snapshot& s,
                             void*& user_snp_ctx,
                             nuraft::ulong obj_id,
                             nuraft::ptr<nuraft::buffer>& data_out,
                             bool& is_last_obj) override {
        user_snp_ctx = nullptr;
        if (!snapshots_enabled_) {
            data_out = nuraft::buffer::alloc(4);
            is_last_obj = true;
            return 0;
        }
        auto it = snapshots_by_idx_.find(static_cast<uint64_t>(s.get_last_log_idx()));
        if (it == snapshots_by_idx_.end()) {
            return -1;
        }
        const auto& kv = it->second.kv;
        std::string chunk;
        if (obj_id == 0) {
            append_u64(chunk, static_cast<uint64_t>(kv.size()));
            append_u64(chunk, static_cast<uint64_t>(s.get_last_log_idx()));
            is_last_obj = kv.empty();
        } else {
            const size_t start = static_cast<size_t>(obj_id - 1) * kEntriesPerSnpObj;
            if (start >= kv.size()) {
                return -1;
            }
            const size_t end = std::min(kv.size(), start + kEntriesPerSnpObj);
            append_u64(chunk, static_cast<uint64_t>(end - start));
            auto kit = kv.begin();
            std::advance(kit, static_cast<std::ptrdiff_t>(start));
            for (size_t i = start; i < end; ++i, ++kit) {
                append_u64(chunk, static_cast<uint64_t>(kit->first.size()));
                chunk.append(kit->first);
                append_u64(chunk, static_cast<uint64_t>(kit->second.size()));
                chunk.append(kit->second);
            }
            is_last_obj = (end >= kv.size());
        }
        data_out = nuraft::buffer::alloc(chunk.size());
        if (!chunk.empty()) {
            std::memcpy(data_out->data_begin(), chunk.data(), chunk.size());
        }
        data_out->pos(0);
        return 0;
    }

    void save_logical_snp_obj(nuraft::snapshot& s,
                              nuraft::ulong& obj_id,
                              nuraft::buffer& data,
                              bool is_first_obj,
                              bool is_last_obj) override {
        if (!snapshots_enabled_) {
            ++obj_id;
            return;
        }
        std::string_view view(reinterpret_cast<const char*>(data.data_begin()), data.size());
        size_t pos = 0;
        const uint64_t idx = static_cast<uint64_t>(s.get_last_log_idx());
        if (is_first_obj) {
            uint64_t total_entries = 0;
            uint64_t snap_idx = 0;
            if (!read_u64(view, pos, total_entries) || !read_u64(view, pos, snap_idx) ||
                pos != view.size() || snap_idx != idx || total_entries > 1'000'000ULL) {
                staging_snps_.erase(idx);
                return;
            }
            StagingSnapshot st;
            st.expected_entries = static_cast<size_t>(total_entries);
            st.complete = (total_entries == 0 && is_last_obj);
            staging_snps_[idx] = std::move(st);
            persist_staging_to_disk();
            ++obj_id;
            return;
        }
        auto it = staging_snps_.find(idx);
        if (it == staging_snps_.end()) {
            obj_id = 0; // Force leader to restart from object 0 if staging state is absent.
            return;
        }
        uint64_t count = 0;
        if (!read_u64(view, pos, count) || count > kEntriesPerSnpObj) {
            staging_snps_.erase(it);
            persist_staging_to_disk();
            return;
        }
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t klen = 0;
            uint64_t vlen = 0;
            if (!read_u64(view, pos, klen) || klen > view.size() - pos) {
                staging_snps_.erase(it);
                persist_staging_to_disk();
                return;
            }
            std::string key(view.substr(pos, static_cast<size_t>(klen)));
            pos += static_cast<size_t>(klen);
            if (!read_u64(view, pos, vlen) || vlen > view.size() - pos) {
                staging_snps_.erase(it);
                persist_staging_to_disk();
                return;
            }
            std::string val(view.substr(pos, static_cast<size_t>(vlen)));
            pos += static_cast<size_t>(vlen);
            it->second.kv[std::move(key)] = std::move(val);
        }
        if (pos != view.size()) {
            staging_snps_.erase(it);
            persist_staging_to_disk();
            return;
        }
        if (is_last_obj) {
            it->second.complete = (it->second.kv.size() == it->second.expected_entries);
        }
        persist_staging_to_disk();
        ++obj_id;
    }

    bool apply_snapshot(nuraft::snapshot& s) override {
        if (!snapshots_enabled_) {
            last_committed_idx_ = s.get_last_log_idx();
            return true;
        }
        const uint64_t idx = static_cast<uint64_t>(s.get_last_log_idx());
        auto it = staging_snps_.find(idx);
        if (it == staging_snps_.end() || !it->second.complete) {
            return false;
        }
        auto snap_copy = clone_snapshot(s);
        if (!snap_copy) return false;
        if (!persist_snapshot(*snap_copy, it->second.kv)) {
            return false;
        }
        kv_ = std::move(it->second.kv);
        staging_snps_.erase(it);
        persist_staging_to_disk();
        last_committed_idx_ = s.get_last_log_idx();
        last_snapshot_ = snap_copy;
        snapshots_by_idx_[idx] = StoredSnapshot{snap_copy, kv_};
        env_.record_snapshot_applied(node_id_, idx, static_cast<uint64_t>(s.get_last_log_term()), kv_);
        return true;
    }

    nuraft::ptr<nuraft::snapshot> last_snapshot() override {
        if (!snapshots_enabled_ || !last_snapshot_) return nullptr;
        return clone_snapshot(*last_snapshot_);
    }

    nuraft::ulong last_commit_index() override { return last_committed_idx_; }

    void create_snapshot(nuraft::snapshot& s,
                         nuraft::async_result<bool>::handler_type& when_done) override {
        nuraft::ptr<std::exception> err(nullptr);
        if (!snapshots_enabled_) {
            bool ok = true;
            when_done(ok, err);
            return;
        }
        auto snap_copy = clone_snapshot(s);
        bool ok = snap_copy && persist_snapshot(*snap_copy, kv_);
        if (ok) {
            const uint64_t idx = static_cast<uint64_t>(s.get_last_log_idx());
            last_snapshot_ = snap_copy;
            snapshots_by_idx_[idx] = StoredSnapshot{snap_copy, kv_};
            env_.record_snapshot_created(node_id_, idx, static_cast<uint64_t>(s.get_last_log_term()));
        }
        when_done(ok, err);
    }

    void set_last_commit_index(nuraft::ulong idx) { last_committed_idx_ = idx; }
    const std::map<std::string, std::string>& kv() const noexcept { return kv_; }

private:
    static constexpr const char* kSnapshotFile = "snapshot.bin";
    static constexpr const char* kStagingFile = "snapshot_staging.bin";
    static constexpr size_t kEntriesPerSnpObj = 2;

    struct StoredSnapshot {
        nuraft::ptr<nuraft::snapshot> meta;
        std::map<std::string, std::string> kv;
    };

    struct StagingSnapshot {
        size_t expected_entries = 0;
        std::map<std::string, std::string> kv;
        bool complete = false;
    };

    static nuraft::ptr<nuraft::snapshot> clone_snapshot(nuraft::snapshot& s) {
        try {
            auto ser = s.serialize();
            ser->pos(0);
            return nuraft::snapshot::deserialize(*ser);
        } catch (...) {
            return nullptr;
        }
    }

    bool persist_snapshot(nuraft::snapshot& s, const std::map<std::string, std::string>& kv) {
        auto ser = s.serialize();
        std::string blob;
        append_u64(blob, static_cast<uint64_t>(ser->size()));
        blob.append(reinterpret_cast<const char*>(ser->data_begin()), ser->size());
        append_u64(blob, static_cast<uint64_t>(kv.size()));
        for (const auto& [k, v] : kv) {
            append_u64(blob, static_cast<uint64_t>(k.size()));
            blob.append(k);
            append_u64(blob, static_cast<uint64_t>(v.size()));
            blob.append(v);
        }
        return write_file(kSnapshotFile, blob, durable_fsync_);
    }

    void reload_snapshot_from_disk() {
        auto data = read_framed_file(kSnapshotFile);
        if (!data || data->empty()) return;
        std::string_view view(*data);
        size_t pos = 0;
        uint64_t meta_sz = 0;
        if (!read_u64(view, pos, meta_sz) || meta_sz == 0 || meta_sz >= 0x80000000ULL ||
            meta_sz > view.size() - pos) {
            return;
        }
        nuraft::ptr<nuraft::snapshot> snap;
        try {
            auto buf = nuraft::buffer::alloc(static_cast<size_t>(meta_sz));
            std::memcpy(buf->data_begin(), view.data() + pos, static_cast<size_t>(meta_sz));
            buf->pos(0);
            snap = nuraft::snapshot::deserialize(*buf);
        } catch (...) {
            return;
        }
        if (!snap) return;
        pos += static_cast<size_t>(meta_sz);
        uint64_t count = 0;
        if (!read_u64(view, pos, count) || count > 1'000'000ULL) return;
        std::map<std::string, std::string> loaded_kv;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t klen = 0;
            uint64_t vlen = 0;
            if (!read_u64(view, pos, klen) || klen > view.size() - pos) return;
            std::string key(view.substr(pos, static_cast<size_t>(klen)));
            pos += static_cast<size_t>(klen);
            if (!read_u64(view, pos, vlen) || vlen > view.size() - pos) return;
            std::string val(view.substr(pos, static_cast<size_t>(vlen)));
            pos += static_cast<size_t>(vlen);
            loaded_kv[std::move(key)] = std::move(val);
        }
        if (pos != view.size()) return;
        last_snapshot_ = snap;
        last_committed_idx_ = snap->get_last_log_idx();
        kv_ = std::move(loaded_kv);
        snapshots_by_idx_[static_cast<uint64_t>(snap->get_last_log_idx())] = StoredSnapshot{snap, kv_};
    }

    void persist_staging_to_disk() {
        std::string blob;
        append_u64(blob, static_cast<uint64_t>(staging_snps_.size()));
        for (const auto& [idx, st] : staging_snps_) {
            append_u64(blob, idx);
            append_u64(blob, static_cast<uint64_t>(st.expected_entries));
            append_u64(blob, st.complete ? 1ULL : 0ULL);
            append_u64(blob, static_cast<uint64_t>(st.kv.size()));
            for (const auto& [k, v] : st.kv) {
                append_u64(blob, static_cast<uint64_t>(k.size()));
                blob.append(k);
                append_u64(blob, static_cast<uint64_t>(v.size()));
                blob.append(v);
            }
        }
        (void)write_file(kStagingFile, blob, durable_fsync_);
    }

    void reload_staging_from_disk() {
        auto data = read_framed_file(kStagingFile);
        if (!data || data->empty()) return;
        std::string_view view(*data);
        size_t pos = 0;
        uint64_t nsnps = 0;
        if (!read_u64(view, pos, nsnps) || nsnps > 1024ULL) return;
        std::map<uint64_t, StagingSnapshot> loaded;
        for (uint64_t s = 0; s < nsnps; ++s) {
            uint64_t idx = 0, exp_entries = 0, complete = 0, kv_cnt = 0;
            if (!read_u64(view, pos, idx) || !read_u64(view, pos, exp_entries) ||
                !read_u64(view, pos, complete) || !read_u64(view, pos, kv_cnt) ||
                exp_entries > 1'000'000ULL || kv_cnt > 1'000'000ULL) {
                return;
            }
            StagingSnapshot st;
            st.expected_entries = static_cast<size_t>(exp_entries);
            st.complete = (complete != 0);
            for (uint64_t i = 0; i < kv_cnt; ++i) {
                uint64_t klen = 0, vlen = 0;
                if (!read_u64(view, pos, klen) || klen > view.size() - pos) return;
                std::string key(view.substr(pos, static_cast<size_t>(klen)));
                pos += static_cast<size_t>(klen);
                if (!read_u64(view, pos, vlen) || vlen > view.size() - pos) return;
                std::string val(view.substr(pos, static_cast<size_t>(vlen)));
                pos += static_cast<size_t>(vlen);
                st.kv[std::move(key)] = std::move(val);
            }
            loaded[idx] = std::move(st);
        }
        if (pos != view.size()) return;
        staging_snps_ = std::move(loaded);
    }

    int32_t node_id_ = 0;
    ClusterEnv& env_;
    bool snapshots_enabled_ = false;
    std::function<uint64_t()> current_term_fn_;
    std::function<uint64_t(uint64_t)> term_at_fn_;
    nuraft::ulong last_committed_idx_ = 0;
    std::map<std::string, std::string> kv_;
    nuraft::ptr<nuraft::snapshot> last_snapshot_;
    std::map<uint64_t, StoredSnapshot> snapshots_by_idx_;
    std::map<uint64_t, StagingSnapshot> staging_snps_;
};

// NuRaft rpc_client riding on top of DetLoom's simulated Network (UdpSocket).
class DetLoomRpcClient : public nuraft::rpc_client {
public:
    DetLoomRpcClient(ClusterEnv& env,
                     std::string src_host,
                     std::string dst_host,
                     std::shared_ptr<detloom::UdpSocket> sock,
                     std::weak_ptr<bool> src_alive,
                     uint64_t client_id)
        : env_(env),
          src_host_(std::move(src_host)),
          dst_host_(std::move(dst_host)),
          sock_(std::move(sock)),
          src_alive_(std::move(src_alive)),
          client_id_(client_id),
          abandoned_(std::make_shared<bool>(false)) {}

    ~DetLoomRpcClient() override {
        *abandoned_ = true;
    }

    void send(nuraft::ptr<nuraft::req_msg>& req,
              nuraft::rpc_handler& when_done,
              uint64_t send_timeout_ms) override {
        auto alive_lock = src_alive_.lock();
        if (!alive_lock || !(*alive_lock) || !sock_ || sock_->is_closed()) {
            nuraft::ptr<nuraft::resp_msg> nil_resp(nullptr);
            auto err = nuraft::cs_new<nuraft::rpc_exception>("host offline", req);
            try {
                when_done(nil_resp, err);
            } catch (const NuRaftSystemExitException&) {}
            return;
        }

        const uint64_t rpc_id = env_.next_rpc_id++;
        InFlightRpc rpc;
        rpc.id = rpc_id;
        rpc.src_host = src_host_;
        rpc.dst_host = dst_host_;
        rpc.src_alive = src_alive_;
        rpc.client_abandoned = abandoned_;
        rpc.req = req;
        rpc.when_done = when_done;

        const int64_t timeout_ms = (send_timeout_ms > 0 && send_timeout_ms < 200)
                                       ? static_cast<int64_t>(send_timeout_ms)
                                       : 65;
        rpc.timeout_ev = env_.sim.scheduler().schedule_host_after(
            src_host_, detloom::Duration::milliseconds(timeout_ms),
            [env_ptr = &env_, rpc_id]() {
                auto it = env_ptr->inflight_rpcs.find(rpc_id);
                if (it == env_ptr->inflight_rpcs.end() || it->second.done) return;
                InFlightRpc finished = std::move(it->second);
                finished.done = true;
                env_ptr->inflight_rpcs.erase(it);
                auto al = finished.src_alive.lock();
                if (!al || !(*al) || *finished.client_abandoned) return;
                nuraft::ptr<nuraft::resp_msg> nil_resp(nullptr);
                auto err = nuraft::cs_new<nuraft::rpc_exception>("rpc timeout", finished.req);
                if (finished.when_done) {
                    try {
                        finished.when_done(nil_resp, err);
                    } catch (const NuRaftSystemExitException&) {}
                }
            });

        env_.inflight_rpcs.emplace(rpc_id, std::move(rpc));

        std::ostringstream wire;
        wire << "Q|" << rpc_id << "|" << msg_type_short(req->get_type())
             << "|t" << req->get_term()
             << "|i" << req->get_last_log_idx()
             << "|n" << req->log_entries().size();
        sock_->send_to(dst_host_, kRaftPort, wire.str());
    }

    uint64_t get_id() const override { return client_id_; }
    bool is_abandoned() const override { return *abandoned_; }

private:
    ClusterEnv& env_;
    std::string src_host_;
    std::string dst_host_;
    std::shared_ptr<detloom::UdpSocket> sock_;
    std::weak_ptr<bool> src_alive_;
    uint64_t client_id_ = 0;
    std::shared_ptr<bool> abandoned_;
};

// NuRaft rpc_client_factory + rpc_listener for a single DetLoom host.
class DetLoomRpcEndpoint : public nuraft::rpc_client_factory,
                           public nuraft::rpc_listener {
public:
    DetLoomRpcEndpoint(ClusterEnv& env,
                       std::string host_name,
                       std::shared_ptr<detloom::UdpSocket> sock,
                       std::weak_ptr<bool> host_alive)
        : env_(env),
          host_name_(std::move(host_name)),
          sock_(std::move(sock)),
          host_alive_(std::move(host_alive)) {}

    nuraft::ptr<nuraft::rpc_client> create_client(const std::string& endpoint) override {
        return nuraft::cs_new<DetLoomRpcClient>(
            env_, host_name_, endpoint, sock_, host_alive_, next_client_id_++);
    }

    void listen(nuraft::ptr<nuraft::msg_handler>& handler) override {
        handler_ = handler;
    }

    void stop() override {
        handler_.reset();
    }

    void shutdown() override {
        handler_.reset();
    }

    nuraft::ptr<nuraft::msg_handler> handler() const { return handler_; }

private:
    ClusterEnv& env_;
    std::string host_name_;
    std::shared_ptr<detloom::UdpSocket> sock_;
    std::weak_ptr<bool> host_alive_;
    nuraft::ptr<nuraft::msg_handler> handler_;
    uint64_t next_client_id_ = 1;
};

struct NuRaftClusterConfig {
    int32_t num_nodes = 5;
    int32_t max_append_size = 100; // Default upstream eBay/NuRaft batch size
    int32_t heartbeat_ms = 30;
    int32_t election_min_ms = 90;
    int32_t election_max_ms = 180;
    int32_t snapshot_distance = 0; // 0 disables snapshots (preserves core log-replication baselines)
    int32_t reserved_log_items = 100000;
    bool durable_fsync = true;
    bool skip_initial_election_timeout = false;
    bool verbose = false;
};

// Coroutine running one unmodified eBay/NuRaft server inside a DetLoom host.
inline detloom::Task run_nuraft_node(detloom::HostContext& ctx,
                                     int32_t node_id,
                                     std::vector<std::pair<int32_t, std::string>> members,
                                     std::shared_ptr<ClusterEnv> env,
                                     NuRaftClusterConfig cfg) {
    auto sock = ctx.bind_udp(kRaftPort);
    auto logger = nuraft::cs_new<NullLogger>(cfg.verbose, ctx.name());
    auto state_mgr = nuraft::cs_new<VirtualDiskStateMgr>(
        node_id, members, ctx.disk(), cfg.durable_fsync, env->storage_errors);
    auto log_store = state_mgr->load_log_store();

    auto timer = nuraft::cs_new<DetLoomTimerScheduler>(
        *ctx.scheduler(), ctx.rng(), ctx.name(), ctx.alive_flag(),
        cfg.election_min_ms, cfg.election_max_ms);
    auto rpc_ep = nuraft::cs_new<DetLoomRpcEndpoint>(
        *env, ctx.name(), sock, ctx.alive_flag());

    // Shared weak-handle slot so callbacks never dangle even if NuRaft invokes them during teardown.
    auto weak_srv = std::make_shared<std::weak_ptr<SimRaftServer>>();
    auto sm = nuraft::cs_new<KvStateMachine>(
        node_id, *env, ctx.disk(), cfg.durable_fsync, cfg.snapshot_distance > 0,
        [weak_srv]() -> uint64_t {
            if (auto s = weak_srv->lock()) return static_cast<uint64_t>(s->get_term());
            return 0;
        },
        [log_store](uint64_t idx) -> uint64_t {
            return static_cast<uint64_t>(log_store->term_at(static_cast<nuraft::ulong>(idx)));
        });

    nuraft::raft_params params;
    // Sync NuRaft's virtual heartbeat-timeout bound with our deterministic election_min_ms;
    // keep upper == lower so NuRaft's internal rand_timeout_ never reads system_clock.
    params.with_election_timeout_lower(cfg.election_min_ms);
    params.with_election_timeout_upper(cfg.election_min_ms);
    params.with_hb_interval(cfg.heartbeat_ms);
    params.with_rpc_failure_backoff(0);
    params.with_max_append_size(cfg.max_append_size);
    params.with_client_req_timeout(10000000);
    params.with_reserved_log_items(cfg.reserved_log_items);
    params.with_snapshot_enabled(cfg.snapshot_distance);
    params.with_auto_forwarding(false);
    params.return_method_ = nuraft::raft_params::async_handler;
    params.use_bg_thread_for_urgent_commit_ = false;
    params.leadership_expiry_ = 0;
    params.grace_period_of_lagging_state_machine_ = 0;

    // Context is owned by raft_server.
    auto* raft_ctx = new nuraft::context(
        state_mgr, sm, rpc_ep, logger, rpc_ep, timer, params, &env->global_mgr);

    const bool skip_initial_election =
        cfg.skip_initial_election_timeout &&
        (!state_mgr->load_config() || state_mgr->load_config()->get_servers().size() <= 1);
    nuraft::raft_server::init_options opt(skip_initial_election, false, true);
    opt.raft_callback_ = [env, node_id, weak_srv](nuraft::cb_func::Type type,
                                                  nuraft::cb_func::Param* /*param*/) {
        if (type == nuraft::cb_func::Type::BecomeLeader) {
            if (auto s = weak_srv->lock()) {
                env->record_leader(node_id, static_cast<uint64_t>(s->get_term()));
            }
        }
        return nuraft::cb_func::ReturnCode::Ok;
    };

    auto server = nuraft::cs_new<SimRaftServer>(raft_ctx, opt);
    *weak_srv = server;
    timer->attach_server(server.get());
    env->global_mgr.register_server(server.get(), ctx.name(), ctx.alive_flag());
    env->active_servers[node_id] = server;
    env->active_state_machines[node_id] = sm;

    nuraft::ptr<nuraft::msg_handler> mh = server;
    rpc_ep->listen(mh);
    try {
        server->start_deterministic(skip_initial_election);
    } catch (const NuRaftSystemExitException&) {
        co_return;
    }

    // RAII guard guarantees clean shutdown when DetLoom crashes/cancels this host coroutine.
    struct NodeCleanup {
        std::shared_ptr<ClusterEnv> env;
        int32_t node_id = 0;
        std::string host_name;
        nuraft::ptr<DetLoomTimerScheduler> timer;
        nuraft::ptr<DetLoomRpcEndpoint> rpc_ep;
        nuraft::ptr<SimRaftServer> server;
        nuraft::ptr<KvStateMachine> sm;
        ~NodeCleanup() {
            if (timer) timer->detach_server();
            if (rpc_ep) rpc_ep->shutdown();
            if (env) {
                auto it = env->active_servers.find(node_id);
                if (it != env->active_servers.end() && it->second == server) {
                    env->active_servers.erase(it);
                }
                auto smit = env->active_state_machines.find(node_id);
                if (smit != env->active_state_machines.end() && smit->second == sm) {
                    env->active_state_machines.erase(smit);
                }
                // Cancel and release outbound in-flight RPCs belonging to the crashed host.
                for (auto rit = env->inflight_rpcs.begin(); rit != env->inflight_rpcs.end(); ) {
                    if (rit->second.src_host == host_name) {
                        if (rit->second.timeout_ev != 0) {
                            env->sim.scheduler().cancel_event(rit->second.timeout_ev);
                        }
                        rit = env->inflight_rpcs.erase(rit);
                    } else {
                        ++rit;
                    }
                }
            }
            if (server) {
                server->shutdown();
            }
        }
    } cleanup{env, node_id, ctx.name(), timer, rpc_ep, server, sm};

    // Main deterministic RPC receive loop driven by DetLoom's simulated network.
    while (ctx.is_alive()) {
        auto pkt = co_await sock->recv_from();
        if (!pkt || !ctx.is_alive()) break;

        const std::string_view wire(pkt->payload);
        if (wire.size() < 3 || wire[1] != '|') continue;
        const char kind = wire[0];
        const size_t sep2 = wire.find('|', 2);
        if (sep2 == std::string_view::npos) continue;

        uint64_t rpc_id = 0;
        for (size_t i = 2; i < sep2; ++i) {
            const char c = wire[i];
            if (c < '0' || c > '9') { rpc_id = 0; break; }
            rpc_id = rpc_id * 10 + static_cast<uint64_t>(c - '0');
        }
        if (rpc_id == 0) continue;

        auto it = env->inflight_rpcs.find(rpc_id);
        if (it == env->inflight_rpcs.end() || it->second.done) continue;

        if (kind == 'Q') {
            if (it->second.req_delivered) continue; // Guard against duplicate UDP delivery
            it->second.req_delivered = true;
            auto req = it->second.req;
            // Code-internal failpoint at the adapter's RPC delivery seam: drop one arriving
            // peer request before any NuRaft processing or heartbeat bookkeeping runs. The
            // sender recovers via its normal RPC timeout/retry path, while the coverage
            // milestone "failpoint:nuraft.rpc.deliver" proves the injected branch actually
            // ran. Default-off (unregistered) evaluates to false without touching RNG/trace.
            if (DETLOOM_FAILPOINT("nuraft.rpc.deliver")) {
                env->sim.trace().record(
                    env->sim.now(), detloom::TraceKind::Note, ctx.name(), pkt->from.host,
                    "FAILPOINT nuraft.rpc.deliver drop " +
                        std::string(msg_type_short(req->get_type())));
                continue;
            }
            if (req->get_type() == nuraft::msg_type::pre_vote_request) {
                server->sync_virtual_hb_elapsed(timer->is_virtual_hb_expired());
            } else if (req->get_type() == nuraft::msg_type::append_entries_request ||
                       req->get_type() == nuraft::msg_type::install_snapshot_request ||
                       req->get_type() == nuraft::msg_type::join_cluster_request ||
                       req->get_type() == nuraft::msg_type::sync_log_request) {
                if (req->get_term() >= server->get_term()) {
                    timer->mark_valid_hb_received();
                }
            }
            nuraft::ptr<nuraft::resp_msg> resp;
            try {
                resp = server->deliver_rpc(*req);
            } catch (const NuRaftSystemExitException&) {
                break;
            }
            if (!resp) continue;

            // Re-lookup in case process_req mutated inflight_rpcs.
            it = env->inflight_rpcs.find(rpc_id);
            if (it == env->inflight_rpcs.end() || it->second.done) continue;
            it->second.resp = resp;

            std::ostringstream reply_wire;
            reply_wire << "R|" << rpc_id << "|" << msg_type_short(resp->get_type())
                       << "|t" << resp->get_term()
                       << "|ok=" << (resp->get_accepted() ? 1 : 0);
            sock->send_to(pkt->from.host, kRaftPort, reply_wire.str());
        } else if (kind == 'R') {
            InFlightRpc finished = std::move(it->second);
            finished.done = true;
            env->inflight_rpcs.erase(it);
            if (finished.timeout_ev != 0) {
                ctx.scheduler()->cancel_event(finished.timeout_ev);
            }
            if (finished.client_abandoned && *finished.client_abandoned) continue;
            if (finished.when_done && finished.resp) {
                nuraft::ptr<nuraft::rpc_exception> nil_err(nullptr);
                try {
                    finished.when_done(finished.resp, nil_err);
                } catch (const NuRaftSystemExitException&) {
                    break;
                }
            }
        }
    }

    co_return;
}

} // namespace detloom_nuraft

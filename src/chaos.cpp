#include "detloom/chaos.hpp"
#include "detloom/sim.hpp"
#include "detloom/trace.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string_view>

namespace detloom {

namespace {

std::string extract_invariant_name(const std::string& reason) {
    const size_t pos = reason.find(':');
    return (pos == std::string::npos) ? reason : reason.substr(0, pos);
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    auto push_trimmed = [&](size_t b, size_t e) {
        while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
        while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
        if (e > b) {
            out.push_back(s.substr(b, e - b));
        }
    };
    size_t start = 0;
    while (start < s.size()) {
        const size_t comma = s.find(',', start);
        if (comma == std::string::npos) {
            push_trimmed(start, s.size());
            break;
        }
        push_trimmed(start, comma);
        start = comma + 1;
    }
    return out;
}

std::string join_csv(const std::vector<std::string>& items, size_t begin, size_t end) {
    std::string out;
    for (size_t i = begin; i < end; ++i) {
        if (i > begin) out.push_back(',');
        out.append(items[i]);
    }
    return out;
}

constexpr int64_t kJsonSchemaVersion = 1;

bool action_from_name(std::string_view name, FaultAction& out) {
    static const std::pair<std::string_view, FaultAction> kNames[] = {
        {"crash_host", FaultAction::CrashHost},
        {"restart_host", FaultAction::RestartHost},
        {"partition", FaultAction::Partition},
        {"partition_oneway", FaultAction::PartitionOneway},
        {"heal", FaultAction::Heal},
        {"heal_all", FaultAction::HealAll},
        {"clock_jump", FaultAction::ClockJump},
        {"set_clock_drift", FaultAction::SetClockDrift},
        {"pause_host", FaultAction::PauseHost},
        {"partition_group", FaultAction::PartitionGroup},
    };
    for (const auto& entry : kNames) {
        if (entry.first == name) {
            out = entry.second;
            return true;
        }
    }
    return false;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80U) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800U) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp < 0x10000U) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

// Strict, schema-fixed JSON reader for FaultSchedule artifacts. No generic
// recursion: the document depth is bounded by schedule -> event object.
class ScheduleJsonParser {
public:
    ScheduleJsonParser(std::string_view input, std::string* error) : s_(input), error_(error) {}

    bool parse(FaultSchedule& out) {
        skip_ws();
        if (!expect('{')) return false;
        skip_ws();
        bool seen_version = false;
        bool seen_events = false;
        if (!peek('}')) {
            while (true) {
                std::string key;
                if (!parse_string(key)) return false;
                skip_ws();
                if (!expect(':')) return false;
                skip_ws();
                if (key == "version") {
                    if (seen_version) return fail("duplicate field \"version\"");
                    int64_t v = 0;
                    if (!parse_i64(v)) return false;
                    if (v != kJsonSchemaVersion) {
                        return fail("unsupported schedule version " + std::to_string(v));
                    }
                    seen_version = true;
                } else if (key == "events") {
                    if (seen_events) return fail("duplicate field \"events\"");
                    if (!expect('[')) return false;
                    skip_ws();
                    if (!peek(']')) {
                        while (true) {
                            FaultEvent ev;
                            if (!parse_event(ev)) return false;
                            out.events.push_back(std::move(ev));
                            skip_ws();
                            if (peek(',')) {
                                ++pos_;
                                skip_ws();
                                continue;
                            }
                            break;
                        }
                    }
                    if (!expect(']')) return false;
                    seen_events = true;
                } else {
                    return fail("unknown top-level field \"" + key + "\"");
                }
                skip_ws();
                if (peek(',')) {
                    ++pos_;
                    skip_ws();
                    continue;
                }
                break;
            }
        }
        if (!expect('}')) return false;
        skip_ws();
        if (pos_ != s_.size()) return fail("trailing data after schedule object");
        if (!seen_version) return fail("missing required field \"version\"");
        if (!seen_events) return fail("missing required field \"events\"");
        return true;
    }

private:
    std::string_view s_;
    std::string* error_;
    size_t pos_ = 0;

    bool fail(std::string msg) {
        if (error_) *error_ = std::move(msg);
        return false;
    }

    void skip_ws() {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    bool peek(char c) const { return pos_ < s_.size() && s_[pos_] == c; }

    bool expect(char c) {
        if (pos_ >= s_.size() || s_[pos_] != c) {
            return fail(std::string("expected '") + c + "'");
        }
        ++pos_;
        return true;
    }

    bool parse_event(FaultEvent& ev) {
        if (!expect('{')) return false;
        skip_ws();
        bool seen_at = false;
        bool seen_action = false;
        bool seen_a = false;
        bool seen_b = false;
        bool seen_param = false;
        if (!peek('}')) {
            while (true) {
                std::string key;
                if (!parse_string(key)) return false;
                skip_ws();
                if (!expect(':')) return false;
                skip_ws();
                if (key == "at_ns") {
                    if (seen_at) return fail("duplicate field \"at_ns\"");
                    int64_t v = 0;
                    if (!parse_i64(v)) return false;
                    if (v < 0) return fail("at_ns must be non-negative");
                    ev.at = TimePoint{v};
                    seen_at = true;
                } else if (key == "action") {
                    if (seen_action) return fail("duplicate field \"action\"");
                    std::string v;
                    if (!parse_string(v)) return false;
                    if (!action_from_name(v, ev.action)) {
                        return fail("unknown action \"" + v + "\"");
                    }
                    seen_action = true;
                } else if (key == "target_a") {
                    if (seen_a) return fail("duplicate field \"target_a\"");
                    if (!parse_string(ev.target_a)) return false;
                    seen_a = true;
                } else if (key == "target_b") {
                    if (seen_b) return fail("duplicate field \"target_b\"");
                    if (!parse_string(ev.target_b)) return false;
                    seen_b = true;
                } else if (key == "param") {
                    if (seen_param) return fail("duplicate field \"param\"");
                    if (!parse_i64(ev.param)) return false;
                    seen_param = true;
                } else {
                    return fail("unknown event field \"" + key + "\"");
                }
                skip_ws();
                if (peek(',')) {
                    ++pos_;
                    skip_ws();
                    continue;
                }
                break;
            }
        }
        if (!expect('}')) return false;
        if (!seen_at) return fail("missing required field \"at_ns\"");
        if (!seen_action) return fail("missing required field \"action\"");
        if (!seen_a) return fail("missing required field \"target_a\"");
        if (!seen_b) return fail("missing required field \"target_b\"");
        if (!seen_param) return fail("missing required field \"param\"");
        return true;
    }

    bool parse_i64(int64_t& out) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') {
            ++pos_;
        } else if (pos_ < s_.size() && s_[pos_] == '+') {
            return fail("'+' sign is not allowed in JSON integers");
        }
        if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            return fail("expected integer");
        }
        if (s_[pos_] == '0') {
            ++pos_;
            if (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                return fail("leading zero is not allowed in JSON integers");
            }
        } else {
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == '.' || s_[pos_] == 'e' || s_[pos_] == 'E')) {
            return fail("fractional or exponent numbers are not accepted");
        }
        int64_t val = 0;
        const std::from_chars_result res =
            std::from_chars(s_.data() + start, s_.data() + pos_, val);
        if (res.ec != std::errc() || res.ptr != s_.data() + pos_) {
            return fail("integer is outside int64 range");
        }
        out = val;
        return true;
    }

    bool parse_string(std::string& out) {
        if (!expect('"')) return false;
        out.clear();
        while (true) {
            if (pos_ >= s_.size()) return fail("unterminated string");
            const char c = s_[pos_];
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c == '\\') {
                ++pos_;
                if (pos_ >= s_.size()) return fail("truncated escape sequence");
                const char e = s_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) return fail("invalid \\uXXXX escape");
                        if (cp >= 0xD800U && cp <= 0xDBFFU) {
                            if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                                return fail("unpaired UTF-16 lead surrogate");
                            }
                            pos_ += 2;
                            uint32_t trail = 0;
                            if (!parse_hex4(trail)) return fail("invalid trail surrogate escape");
                            if (trail < 0xDC00U || trail > 0xDFFFU) {
                                return fail("invalid UTF-16 trail surrogate");
                            }
                            cp = 0x10000U + ((cp - 0xD800U) << 10) + (trail - 0xDC00U);
                        } else if (cp >= 0xDC00U && cp <= 0xDFFFU) {
                            return fail("unpaired UTF-16 trail surrogate");
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        return fail(std::string("invalid escape '\\") + e + "'");
                }
            } else if (static_cast<unsigned char>(c) < 0x20U) {
                return fail("raw control character is not allowed in strings");
            } else {
                out.push_back(c);
                ++pos_;
            }
        }
    }

    bool parse_hex4(uint32_t& cp) {
        if (pos_ + 4 > s_.size()) return false;
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            int d = 0;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return false;
            cp = (cp << 4) | static_cast<uint32_t>(d);
        }
        return true;
    }
};

} // namespace

std::string FaultEvent::describe() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(2) << (static_cast<double>(at.ns) / 1'000'000.0)
        << "ms " << to_string(action);
    if (action == FaultAction::PartitionGroup) {
        const bool oneway = (param & 1) != 0;
        const bool keep_existing = (param & 2) != 0;
        oss << " {" << target_a << "}" << (oneway ? " -/-> " : " | ") << "{" << target_b << "}";
        if (keep_existing) {
            oss << " (keep_existing)";
        }
        return oss.str();
    }
    if (!target_a.empty()) oss << " " << target_a;
    if (!target_b.empty()) oss << " -> " << target_b;
    if (action == FaultAction::ClockJump || action == FaultAction::PauseHost) {
        oss << " (" << (static_cast<double>(param) / 1'000'000.0) << "ms)";
    } else if (action == FaultAction::SetClockDrift) {
        oss << " (" << param << "ppm)";
    }
    return oss.str();
}

void FaultSchedule::sort() {
    std::stable_sort(events.begin(), events.end(), [](const FaultEvent& a, const FaultEvent& b) {
        return a.at.ns < b.at.ns;
    });
}

void FaultSchedule::apply(Sim& sim) const {
    for (const auto& ev : events) {
        const Duration delay = (ev.at.ns > sim.now().ns) ? (ev.at - sim.now()) : Duration::zero();
        sim.schedule_after(delay, [&sim, ev]() {
            sim.trace().record(sim.now(), TraceKind::ChaosAction, ev.target_a, ev.target_b,
                               ev.describe());
            switch (ev.action) {
                case FaultAction::CrashHost:
                    sim.crash(ev.target_a);
                    break;
                case FaultAction::RestartHost:
                    sim.restart(ev.target_a);
                    break;
                case FaultAction::Partition:
                    sim.partition(ev.target_a, ev.target_b);
                    break;
                case FaultAction::PartitionOneway:
                    sim.partition_oneway(ev.target_a, ev.target_b);
                    break;
                case FaultAction::Heal:
                    sim.heal(ev.target_a, ev.target_b);
                    break;
                case FaultAction::HealAll:
                    sim.heal_all();
                    break;
                case FaultAction::ClockJump:
                    sim.jump_clock(ev.target_a, Duration{ev.param});
                    break;
                case FaultAction::SetClockDrift:
                    sim.set_clock_drift(ev.target_a, ev.param);
                    break;
                case FaultAction::PauseHost:
                    sim.pause_host(ev.target_a, Duration{ev.param});
                    break;
                case FaultAction::PartitionGroup: {
                    const bool oneway = (ev.param & 1) != 0;
                    const bool keep_existing = (ev.param & 2) != 0;
                    if (!keep_existing) {
                        sim.heal_all();
                    }
                    const auto group_a = split_csv(ev.target_a);
                    const auto group_b = split_csv(ev.target_b);
                    for (const auto& a : group_a) {
                        for (const auto& b : group_b) {
                            if (a == b) continue;
                            if (oneway) {
                                sim.partition_oneway(a, b);
                            } else {
                                sim.partition(a, b);
                            }
                        }
                    }
                    break;
                }
            }
        });
    }
}

std::string FaultSchedule::summary() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    for (size_t i = 0; i < events.size(); ++i) {
        if (i > 0) oss << "\n";
        oss << "  [" << i << "] " << events[i].describe();
    }
    return oss.str();
}

std::string FaultSchedule::to_json() const {
    std::string out;
    out += "{\n";
    out += "  \"version\": 1,\n";
    out += "  \"events\": [";
    if (events.empty()) {
        out += "]\n";
    } else {
        out += "\n";
        for (size_t i = 0; i < events.size(); ++i) {
            const FaultEvent& ev = events[i];
            out += "    {\n";
            out += "      \"at_ns\": " + std::to_string(ev.at.ns) + ",\n";
            out += "      \"action\": \"" + std::string(to_string(ev.action)) + "\",\n";
            out += "      \"target_a\": \"" + TraceLog::escape_json(ev.target_a) + "\",\n";
            out += "      \"target_b\": \"" + TraceLog::escape_json(ev.target_b) + "\",\n";
            out += "      \"param\": " + std::to_string(ev.param) + "\n";
            out += "    }";
            if (i + 1 < events.size()) out += ",";
            out += "\n";
        }
        out += "  ]\n";
    }
    out += "}\n";
    return out;
}

// Does not throw on malformed input; the only possible propagated exception is
// std::bad_alloc from a failed memory allocation.
std::optional<FaultSchedule> FaultSchedule::from_json(std::string_view json,
                                                      std::string* error) {
    ScheduleJsonParser parser(json, error);
    FaultSchedule sched;
    if (!parser.parse(sched)) return std::nullopt;
    return sched;
}

bool save_fault_schedule(const std::string& path, const FaultSchedule& schedule,
                         std::string* error) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        if (error) *error = "cannot open file for write: " + path;
        return false;
    }
    ofs << schedule.to_json();
    ofs.close();
    if (!ofs.good()) {
        if (error) *error = "write failed: " + path;
        return false;
    }
    return true;
}

std::optional<FaultSchedule> load_fault_schedule(const std::string& path,
                                                 std::string* error) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        if (error) *error = "cannot open file for read: " + path;
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    if (ifs.bad()) {
        if (error) *error = "read failed: " + path;
        return std::nullopt;
    }
    return FaultSchedule::from_json(ss.str(), error);
}

FaultSchedule generate_fault_schedule(Rng& rng, const std::vector<std::string>& hosts,
                                      const ChaosConfig& cfg) {
    FaultSchedule sched;
    if (hosts.empty() || cfg.num_events == 0) return sched;

    const double eff_part_w = (hosts.size() >= 2) ? cfg.partition_weight : 0.0;
    const double eff_heal_w = (hosts.size() >= 2) ? cfg.heal_weight : 0.0;
    const double eff_group_w = (hosts.size() >= 2) ? cfg.group_partition_weight : 0.0;
    const double total_w = cfg.crash_weight + eff_part_w + eff_heal_w +
                           cfg.clock_jump_weight + cfg.pause_weight + eff_group_w;
    if (total_w <= 0.0) return sched;

    const int64_t t_min = cfg.start_after.ns;
    const int64_t t_max = std::max(t_min + 1, cfg.horizon.ns);

    for (size_t i = 0; i < cfg.num_events; ++i) {
        const TimePoint at{rng.range_i64(t_min, t_max)};
        const double r = rng.next_double() * total_w;

        if (r < cfg.crash_weight) {
            const std::string& h = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
            sched.events.push_back(FaultEvent{at, FaultAction::CrashHost, h, {}, 0});
            const Duration delay = rng.duration_range(cfg.min_restart_delay, cfg.max_restart_delay);
            const TimePoint restart_at = at + delay;
            if (restart_at.ns < t_max) {
                sched.events.push_back(FaultEvent{restart_at, FaultAction::RestartHost, h, {}, 0});
            }
        } else if (r < cfg.crash_weight + eff_part_w) {
            const size_t a = static_cast<size_t>(rng.range_u64(0, hosts.size() - 1));
            size_t b = static_cast<size_t>(rng.range_u64(0, hosts.size() - 2));
            if (b >= a) ++b;
            const bool oneway = rng.chance(cfg.oneway_partition_ratio);
            sched.events.push_back(FaultEvent{
                at,
                oneway ? FaultAction::PartitionOneway : FaultAction::Partition,
                hosts[a],
                hosts[b],
                0
            });
        } else if (r < cfg.crash_weight + eff_part_w + eff_heal_w) {
            if (rng.chance(0.5)) {
                const size_t a = static_cast<size_t>(rng.range_u64(0, hosts.size() - 1));
                size_t b = static_cast<size_t>(rng.range_u64(0, hosts.size() - 2));
                if (b >= a) ++b;
                sched.events.push_back(FaultEvent{at, FaultAction::Heal, hosts[a], hosts[b], 0});
            } else {
                sched.events.push_back(FaultEvent{at, FaultAction::HealAll, "*", "*", 0});
            }
        } else if (r < cfg.crash_weight + eff_part_w + eff_heal_w + cfg.clock_jump_weight) {
            const std::string& h = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
            const int64_t jump_ns = rng.range_i64(-cfg.max_clock_jump.ns, cfg.max_clock_jump.ns);
            sched.events.push_back(FaultEvent{at, FaultAction::ClockJump, h, {}, jump_ns});
        } else if (r < cfg.crash_weight + eff_part_w + eff_heal_w + cfg.clock_jump_weight + cfg.pause_weight) {
            const std::string& h = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
            const Duration dur = rng.duration_range(cfg.min_pause_duration, cfg.max_pause_duration);
            sched.events.push_back(FaultEvent{at, FaultAction::PauseHost, h, {}, dur.ns});
        } else {
            std::vector<std::string> shuffled = hosts;
            for (size_t k = shuffled.size(); k > 1; --k) {
                const size_t j = static_cast<size_t>(rng.range_u64(0, k - 1));
                std::swap(shuffled[k - 1], shuffled[j]);
            }
            const size_t cut = static_cast<size_t>(
                rng.range_u64(1, std::max<size_t>(1, shuffled.size() / 2)));
            const int64_t flags = rng.chance(cfg.oneway_partition_ratio) ? 1 : 0;
            sched.events.push_back(FaultEvent{
                at,
                FaultAction::PartitionGroup,
                join_csv(shuffled, 0, cut),
                join_csv(shuffled, cut, shuffled.size()),
                flags
            });
        }
    }

    sched.sort();
    return sched;
}

ShrinkResult shrink_fault_schedule(
    uint64_t seed,
    Duration run_duration,
    const FaultSchedule& failing_schedule,
    const std::function<void(Sim&, const FaultSchedule&)>& scenario) {
    ShrinkResult res;
    res.original_event_count = failing_schedule.events.size();

    std::string target_invariant;

    auto test_candidate = [&](const std::vector<FaultEvent>& subset,
                              std::string& out_reason,
                              TimePoint& out_at,
                              uint64_t& out_fp) -> bool {
        ++res.trials_run;
        FaultSchedule cand{subset};
        Sim sim(seed, /*record_trace_events=*/false);
        scenario(sim, cand);
        sim.run_and_finalize(run_duration);
        if (sim.violation().has_value()) {
            const std::string& reason = *sim.violation();
            if (!target_invariant.empty() && extract_invariant_name(reason) != target_invariant) {
                return false;
            }
            out_reason = reason;
            out_at = sim.now();
            out_fp = sim.trace().fingerprint();
            return true;
        }
        return false;
    };

    std::vector<FaultEvent> current = failing_schedule.events;
    if (!test_candidate(current, res.violation_reason, res.failed_at, res.trace_fingerprint)) {
        res.minimal_schedule = failing_schedule;
        res.minimal_event_count = current.size();
        res.shrunk = false;
        return res;
    }
    target_invariant = extract_invariant_name(res.violation_reason);

    // Delegate reduction to generic Zeller Delta Debugging (ddmin) — guarantees 1-minimality.
    auto dd = ddmin_shrink(
        current,
        [&](const std::vector<FaultEvent>& candidate) -> bool {
            std::string r;
            TimePoint t;
            uint64_t fp = 0;
            if (test_candidate(candidate, r, t, fp)) {
                res.violation_reason = std::move(r);
                res.failed_at = t;
                res.trace_fingerprint = fp;
                return true;
            }
            return false;
        },
        /*try_empty=*/true);

    res.minimal_schedule = FaultSchedule{std::move(dd.minimal)};
    res.minimal_event_count = res.minimal_schedule.size();
    res.shrunk = dd.shrunk;
    return res;
}

} // namespace detloom

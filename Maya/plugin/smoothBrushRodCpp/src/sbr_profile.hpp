#pragma once

// Phase 00 only: opt-in, main-thread profiling for the existing SBR commands.
// Header-only so no new translation unit or Maya dependency is required.
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <memory>
#include <sstream>
#include <string>

namespace skin_brush { namespace profile {

using Clock = std::chrono::steady_clock;
using Count = std::uint64_t;

struct Record {
    explicit Record(const char* name, int seed_value)
        : command(name), seed(seed_value), start(Clock::now()) {}
    std::string command;
    int seed;
    Clock::time_point start;
    std::map<std::string, double> stages;
    std::map<std::string, Count> counts;
    std::map<std::string, std::string> tags;
};

struct State {
    bool enabled = false;
    int seed = -1;
    Count sequence = 0;
    std::ofstream stream;
    Record* current = nullptr;
};

// Inline function-local static: one instance across the plugin's TUs.
inline State& state() { static State value; return value; }
inline bool active() { return state().current != nullptr; }
inline int pose_seed() { return state().enabled ? state().seed : -1; }

// Called only from a top-level Maya command on its main thread.
inline bool configure(bool enable, const char* path = nullptr, int seed = -1) {
    State& s = state();
    if (s.current) return false;
    if (!enable) {
        s.enabled = false;
        s.seed = -1;
        s.stream.close();
        s.stream.clear();
        return true;
    }
    if (!path || !*path || seed < -1) return false;
    std::ofstream next(path, std::ios::out | std::ios::app);
    if (!next.is_open() || !next.good()) return false;
    s.stream.swap(next);
    s.seed = seed;
    s.enabled = true;
    return true;
}

inline void set(const char* key, Count value) noexcept {
    if (auto* r = state().current) {
        try { r->counts[key] = value; } catch (...) {}
    }
}
inline void add(const char* key, Count value = 1) noexcept {
    if (auto* r = state().current) {
        try { r->counts[key] += value; } catch (...) {}
    }
}
inline void maximum(const char* key, Count value) noexcept {
    if (auto* r = state().current) {
        try { auto& old = r->counts[key]; if (value > old) old = value; } catch (...) {}
    }
}
inline void tag(const char* key, const char* value) noexcept {
    if (auto* r = state().current) {
        try { r->tags[key] = value; } catch (...) {}
    }
}
inline double elapsed_ms(Clock::time_point begin, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - begin).count();
}
inline void json_string(std::ostream& out, const std::string& value) {
    out << '"';
    const char* hex = "0123456789abcdef";
    for (unsigned char c : value) {
        switch (c) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (c < 32) out << "\\u00" << hex[c >> 4] << hex[c & 15];
            else out << static_cast<char>(c);
        }
    }
    out << '"';
}

template <typename T>
inline void json_values(std::ostream& out, const std::map<std::string, T>& values) {
    out << '{';
    bool first = true;
    for (const auto& pair : values) {
        if (!first) out << ',';
        first = false;
        json_string(out, pair.first);
        out << ':' << pair.second;
    }
    out << '}';
}

// Only the outermost Session emits a record. Nested redoIt() is a timed stage.
// Output and flush occur after total_ms has been captured.
class Session {
public:
    explicit Session(const char* name) noexcept {
        State& s = state();
        if (!s.enabled || s.current) return;
        try {
            _record.reset(new Record(name, s.seed));
            s.current = _record.get();
        } catch (...) {}
    }
    ~Session() noexcept {
        if (!_record) return;
        const auto end = Clock::now();
        State& s = state();
        s.current = nullptr;
        try {
            const Record& r = *_record;
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out << std::setprecision(9) << "{\"schema\":1,\"sequence\":" << ++s.sequence
                << ",\"command\":";
            json_string(out, r.command);
            out << ",\"pose_seed\":" << r.seed
                << ",\"total_ms\":" << elapsed_ms(r.start, end)
                << ",\"stages_ms\":";
            json_values(out, r.stages);
            out << ",\"counts\":";
            json_values(out, r.counts);
            out << ",\"tags\":{";
            bool first = true;
            for (const auto& pair : r.tags) {
                if (!first) out << ',';
                first = false;
                json_string(out, pair.first);
                out << ':';
                json_string(out, pair.second);
            }
            out << "}}\n";
            s.stream << out.str();
            s.stream.flush();
            // Instrumentation must not change brush return values on I/O failure.
            // The runner detects missing records; disable logging until reconfigured.
            if (!s.stream.good()) s.enabled = false;
        } catch (...) { s.enabled = false; }
    }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
private:
    std::unique_ptr<Record> _record;
};

// Inclusive stage timing. Repeated invocations accumulate time and call counts.
// Do not sum nested stage timings to calculate total command latency.
class Stage {
public:
    explicit Stage(const char* name) noexcept
        : _record(state().current), _name(name) {
        if (_record) _start = Clock::now();
    }
    ~Stage() noexcept {
        if (!_record || state().current != _record) return;
        const auto end = Clock::now();
        try {
            _record->stages[_name] += elapsed_ms(_start, end);
            _record->counts[std::string("calls.") + _name] += 1;
        } catch (...) {}
    }
    Stage(const Stage&) = delete;
    Stage& operator=(const Stage&) = delete;
private:
    Record* _record;
    const char* _name;
    Clock::time_point _start;
};

// Portable lower bound: vector capacity + map objects + key/value payload.
// Excludes tree nodes' overhead, allocator metadata, and other cache objects.
template <typename WeightVector>
inline Count weight_payload_bytes(const WeightVector& weights, Count entries) {
    using Row = typename WeightVector::value_type;
    return sizeof(WeightVector) + Count(weights.capacity()) * sizeof(Row)
        + entries * sizeof(typename Row::value_type);
}
template <typename WeightVector>
inline Count weight_entries(const WeightVector& weights) {
    Count entries = 0;
    for (const auto& row : weights) entries += row.size();
    return entries;
}

}} // namespace skin_brush::profile

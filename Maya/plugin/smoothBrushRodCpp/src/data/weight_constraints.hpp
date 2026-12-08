#pragma once
// Maya-independent final weight projection and stable-layout solver helpers.
#include <algorithm>
#include <cmath>
#include <map>
#include <unordered_map>
#include <vector>
#include <limits>
#include <utility>

namespace skin_brush { namespace weight_constraints {
using Row = std::map<unsigned, double>;
using Ranges = std::vector<std::pair<double,double>>;
using FrozenRows = std::unordered_map<int, Row>;
constexpr double epsilon = 1e-6;
constexpr double sum_tolerance = 1e-12;
enum class Status { applied, untouched, conflict, invalid };
struct Result { Row weights; Status status; };

inline double get(const Row& row, unsigned id) {
    auto it = row.find(id); return it == row.end() ? 0.0 : it->second;
}
inline bool valid_value(double v) { return std::isfinite(v) && v >= 0.0 && v <= 1.0 + sum_tolerance; }
inline bool fixed(unsigned id, double value, const std::vector<bool>& locks, const Ranges& ranges) {
    if (id < locks.size() && locks[id]) return true;
    for (const auto& r : ranges) if (value >= r.first && value <= r.second) return true;
    return false;
}
inline bool valid_ranges(const Ranges& ranges) {
    for (const auto& r : ranges)
        if (!std::isfinite(r.first) || !std::isfinite(r.second) || r.first > r.second) return false;
    return true;
}
inline double total(const Row& row) {
    double sum = 0; for (const auto& p : row) sum += p.second; return sum;
}
inline std::size_t count(const Row& row) {
    std::size_t n = 0; for (const auto& p : row) if (p.second > 0.0) ++n; return n;
}
inline bool feasible(const Row& original, const std::vector<bool>& locks,
                     const Ranges& ranges, int max_count) {
    double fixed_sum = 0.0; std::size_t fixed_count = 0;
    for (const auto& p : original) {
        if (!valid_value(p.second)) return false;
        if (fixed(p.first, p.second, locks, ranges) && p.second > 0.0) {
            fixed_sum += p.second; ++fixed_count;
        }
    }
    if (fixed_sum > 1.0 + sum_tolerance) return false;
    if (max_count > 0 && (fixed_count > static_cast<std::size_t>(max_count) ||
        (fixed_count == static_cast<std::size_t>(max_count) && fixed_sum < 1.0 - sum_tolerance))) return false;
    return true;
}
// Blend once per stamp, then project onto the constrained simplex. Locks and
// fixed ranges refer to the exact original row (including zero/missing values).
// A cap is strict for positive strength; it is not a weighted/interpolated cap.
inline Result project(const Row& original, const Row& candidate, double strength,
                      int max_count, const std::vector<bool>& locks, const Ranges& ranges) {
    if (!std::isfinite(strength) || max_count < 0 || !valid_ranges(ranges)) return {original, Status::invalid};
    if (strength <= 0.0) return {original, Status::untouched};
    strength = std::min(1.0, strength);
    for (const auto& p : original) if (!valid_value(p.second)) return {original, Status::invalid};
    for (const auto& p : candidate) if (!std::isfinite(p.second) || p.second < 0.0 || p.second > 1.0 + 2e-7)
        return {original, Status::invalid};
    if (!feasible(original, locks, ranges, max_count)) return {original, Status::conflict};
    Row out;
    double fixed_sum = 0.0;
    std::vector<std::pair<unsigned,double>> active;
    auto a = original.begin(), b = candidate.begin();
    while (a != original.end() || b != candidate.end()) {
        const unsigned id = b == candidate.end() || (a != original.end() && a->first < b->first) ? a->first : b->first;
        const double old = a != original.end() && a->first == id ? (a++)->second : 0.0;
        const double next = b != candidate.end() && b->first == id ? std::min(1.0, (b++)->second) : 0.0;
        if (fixed(id, old, locks, ranges)) {
            if (old > 0.0) { out.emplace(id, old); fixed_sum += old; }
        } else {
            const double blended = old + (next - old) * strength;
            if (blended > epsilon) active.emplace_back(id, blended);
        }
    }
    const double remaining = std::max(0.0, 1.0 - fixed_sum);
    const std::size_t slots = max_count == 0 ? std::numeric_limits<std::size_t>::max() :
        static_cast<std::size_t>(max_count) - out.size();
    if (remaining <= sum_tolerance) return {out, Status::applied};
    if (!slots) return {original, Status::conflict};
    // If all proposed values vanished, keep an existing adjustable influence
    // rather than inventing a new joint. Never move any fixed weight.
    if (active.empty()) {
        for (const auto& p : original)
            if (p.second > 0.0 && !fixed(p.first, p.second, locks, ranges)) active.push_back(p);
    }
    if (active.empty()) return {original, Status::conflict};
    std::sort(active.begin(), active.end(), [](const std::pair<unsigned,double>& x,
                                             const std::pair<unsigned,double>& y) {
        return x.second != y.second ? x.second > y.second : x.first < y.first;
    });
    if (active.size() > slots) active.resize(slots);
    double sum = 0.0; for (const auto& p : active) sum += p.second;
    if (!(sum > 0.0) || !std::isfinite(sum)) return {original, Status::invalid};
    // Assign the rounding residual to the strongest adjustable influence.
    double rest = remaining;
    for (std::size_t i = 1; i < active.size(); ++i) {
        const double v = remaining * (active[i].second / sum);
        if (v > 0.0) { out.emplace(active[i].first, v); rest -= v; }
    }
    if (!(rest > 0.0) || !std::isfinite(rest)) return {original, Status::invalid};
    out.emplace(active[0].first, rest);
    if (std::abs(total(out) - 1.0) > sum_tolerance || (max_count > 0 && count(out) > static_cast<std::size_t>(max_count)))
        return {original, Status::invalid};
    return {std::move(out), Status::applied};
}
// The native ARAP matrices index stable map layouts. Fixed rows contain all
// frozen IDs (including zero-valued IDs). Never erase keys inside an iteration.
inline bool is_frozen(const Row* row, unsigned id) { return row && row->find(id) != row->end(); }
inline const Row* frozen_at(const FrozenRows& rows, int v) {
    const auto it = rows.find(v); return it == rows.end() ? nullptr : &it->second;
}
// Normalize only adjustable entries; locked values remain the captured values
// (within the native float representation). If infeasible, don't change row.
template<class WeightRow>
inline bool normalize_layout(WeightRow& row, const Row* frozen) {
    if (!frozen || frozen->empty()) {
        double sum = 0.0;
        for (const auto& p : row) { if (!std::isfinite(p.second)) return false; sum += std::max(0.0f, std::min(1.0f, p.second)); }
        if (!(sum > 0.0)) return false;
        for (auto& p : row) p.second = static_cast<float>(std::max(0.0f, std::min(1.0f, p.second)) / sum);
        return true;
    }
    double fixed_sum = 0.0, free_sum = 0.0;
    // Account for nonzero locked entries below the native pruning threshold,
    // even when they are not represented by a matrix column.
    for (const auto& p : *frozen) fixed_sum += p.second;
    for (const auto& p : row) {
        if (!std::isfinite(p.second)) return false;
        if (!is_frozen(frozen, static_cast<unsigned>(p.first))) free_sum += std::max(0.0f, std::min(1.0f, p.second));
    }
    const double budget = std::max(0.0, 1.0 - fixed_sum);
    if (fixed_sum > 1.0 + sum_tolerance || (budget > sum_tolerance && !(free_sum > 0.0))) return false;
    for (auto& p : row) {
        const auto it = frozen->find(static_cast<unsigned>(p.first));
        p.second = it != frozen->end() ? static_cast<float>(it->second) :
            (free_sum > 0.0 ? static_cast<float>(budget * std::max(0.0f, std::min(1.0f, p.second)) / free_sum) : 0.0f);
    }
    return true;
}
// Project the original directional derivative onto free dimensions only.
// The number/order of columns stays unchanged, including zero-weight columns.
inline bool project_gradient(const std::map<int,float>& row, const Row* frozen,
                             const std::vector<float>& raw, std::vector<float>& projected) {
    const std::size_t n = row.size();
    projected.resize(n);
    std::fill(projected.begin(), projected.end(), 0.0f);
    if (raw.size() < n) return false;
    std::size_t free_count = 0, i = 0;
    double sum = 0.0;
    for (const auto& p : row) {
        if (!is_frozen(frozen, static_cast<unsigned>(p.first))) {
            if (!std::isfinite(raw[i])) return false;
            sum += raw[i]; ++free_count;
        }
        ++i;
    }
    if (free_count < 2) return true;
    i = 0;
    for (const auto& p : row) {
        if (!is_frozen(frozen, static_cast<unsigned>(p.first))) {
            const double value = (static_cast<double>(free_count) * raw[i] - sum) /
                                 static_cast<double>(free_count - 1);
            if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max()) {
                std::fill(projected.begin(), projected.end(), 0.0f); return false;
            }
            projected[i] = static_cast<float>(value);
        }
        ++i;
    }
    return true;
}
// Validate a prospective step before touching the row. No temporary map, no
// key removal, no division by zero. Optional previous row for the BB step.
inline bool step_layout(std::map<int,float>& row, const Row* frozen,
                        const float* gradient, double step,
                        std::map<int,float>* previous = nullptr) {
    if (!std::isfinite(step) || step < 0.0) return false;
    double fixed_sum = 0.0, free_sum = 0.0;
    if (frozen) for (const auto& p : *frozen) fixed_sum += p.second;
    const double budget = std::max(0.0, 1.0 - fixed_sum);
    if (!std::isfinite(fixed_sum) || fixed_sum > 1.0 + sum_tolerance) return false;
    std::size_t i = 0;
    for (const auto& p : row) {
        if (!is_frozen(frozen, static_cast<unsigned>(p.first))) {
            const double next = static_cast<double>(p.second) - gradient[i] * step;
            if (!std::isfinite(next)) return false;
            free_sum += std::max(0.0, std::min(1.0, next));
        }
        ++i;
    }
    if (budget > sum_tolerance && !(free_sum > 0.0)) return false;
    if (previous) *previous = row;
    i = 0;
    for (auto& p : row) {
        const unsigned id = static_cast<unsigned>(p.first);
        if (is_frozen(frozen, id)) p.second = static_cast<float>(frozen->at(id));
        else {
            const double next = std::max(0.0, std::min(1.0, static_cast<double>(p.second) - gradient[i] * step));
            p.second = free_sum > 0.0 ? static_cast<float>(budget * next / free_sum) : 0.0f;
        }
        ++i;
    }
    return true;
}
}} // namespace skin_brush::weight_constraints

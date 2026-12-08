#pragma once
#include "data/brush_region.hpp"
#include <cmath>

namespace skin_brush { namespace brush_strength {
using Values = std::unordered_map<int,double>;
inline double clamp(double v) {
    if (!std::isfinite(v)) throw std::runtime_error("SBR: non-finite brush strength");
    return std::max(0.0, std::min(1.0, v));
}
inline void add(Values& values, int vertex, double value, std::size_t count) {
    region::check(vertex, count);
    value = clamp(value);
    auto r = values.emplace(vertex, value);
    if (!r.second) r.first->second = std::max(r.first->second, value);
}
// Retain explicit per-vertex strengths (including zeros); added volume/weld
// vertices inherit the maximum adjacent strength. Expansion is one hop per
// call, matching the historical weld/volume expansion order.
template<class Neighbors>
void propagate(std::vector<int>& selected, Values& values, const Values& explicit_values,
               std::size_t count, const Neighbors& neighbors) {
    const auto n = selected.size();
    Values additions;
    std::vector<int> order;
    for (std::size_t i = 0; i < n; ++i) {
        const int v = selected[i];
        const double strength = values.at(v);
        for (int dst : neighbors(v)) {
            region::check(dst, count);
            if (explicit_values.count(dst)) continue;
            const auto inserted = additions.emplace(dst, strength);
            if (inserted.second) order.push_back(dst);
            else inserted.first->second = std::max(inserted.first->second, strength);
        }
    }
    for (int dst : order) {
        const double value = additions.at(dst);
        if (value <= 0.0) continue;
        const auto inserted = values.emplace(dst, value);
        if (inserted.second) selected.push_back(dst);
        else inserted.first->second = std::max(inserted.first->second, value);
    }
}
}} // namespace skin_brush::brush_strength

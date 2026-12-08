#pragma once
#include <cmath>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>
namespace skin_brush { namespace weight_delta {
// Missing entries denote zero. Compare exact doubles; no lossy epsilon.
// Sorted map traversal preserves deterministic write ordering.
inline std::vector<std::pair<unsigned,double>> changes(
        const std::map<unsigned,double>& before,
        const std::map<unsigned,double>& after) {
    std::vector<std::pair<unsigned,double>> out;
    auto a = before.begin(), b = after.begin();
    while (a != before.end() || b != after.end()) {
        if (b == after.end() || (a != before.end() && a->first < b->first)) {
            if (!std::isfinite(a->second)) throw std::runtime_error("SBR: invalid input weight");
            if (a->second != 0.0) out.emplace_back(a->first, 0.0);
            ++a;
        } else if (a == before.end() || b->first < a->first) {
            if (!std::isfinite(b->second)) throw std::runtime_error("SBR: invalid output weight");
            if (b->second != 0.0) out.push_back(*b);
            ++b;
        } else {
            if (!std::isfinite(a->second) || !std::isfinite(b->second))
                throw std::runtime_error("SBR: invalid weight");
            if (a->second != b->second) out.push_back(*b);
            ++a; ++b;
        }
    }
    return out;
}
}} // namespace skin_brush::weight_delta

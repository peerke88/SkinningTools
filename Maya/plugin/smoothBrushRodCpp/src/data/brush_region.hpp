#pragma once
#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace skin_brush { namespace region {
// Insertion order is deterministic; hash containers are used only for membership.
// Space and traversal work scale with the visited vertices, not mesh size.
inline void check(int id, std::size_t count) {
    if (id < 0 || static_cast<std::size_t>(id) >= count)
        throw std::runtime_error("SBR: invalid brush vertex index");
}
inline void append(std::vector<int>& result, std::unordered_set<int>& seen,
                   int id, std::size_t count) {
    check(id, count);
    if (seen.insert(id).second) result.push_back(id);
}
inline std::vector<int> unique(const std::vector<int>& ids, std::size_t count) {
    std::unordered_set<int> seen;
    seen.reserve(ids.size());
    std::vector<int> out;
    out.reserve(ids.size());
    for (int id : ids) append(out, seen, id, count);
    return out;
}
// Breadth-first expansion: each reached vertex's outgoing ring is visited once.
// This also works on the directed extra-link topology.
template<class Neighbors>
std::vector<int> expand(const std::vector<int>& seed, std::size_t count,
                        int levels, const Neighbors& neighbors) {
    if (levels < 0) throw std::runtime_error("SBR: negative region expansion");
    auto out = unique(seed, count);
    std::unordered_set<int> seen(out.begin(), out.end());
    std::size_t first = 0;
    for (int l = 0; l < levels && first < out.size(); ++l) {
        const std::size_t end = out.size();
        for (; first < end; ++first) {
            const int v = out[first];
            for (int n : neighbors(v)) append(out, seen, n, count);
        }
    }
    return out;
}
// Preserve the historical ascending, in-place weld post-pass's result on the
// write set WITHOUT changing any other vertex. If a source was copied earlier
// in that post-pass, resolve its original source transitively. An ascending
// edge ends the chain (the source was not yet copied); cycles are harmless.
// Cache traversed chains locally rather than scanning the entire weld array.
template<class Sources>
std::vector<std::pair<int,int>> weld_plan(const std::vector<int>& write,
                                         const Sources& sources) {
    std::unordered_map<int,int> resolved;
    std::vector<std::pair<int,int>> out;
    for (int dst : write) {
        check(dst, sources.size());
        if (sources[dst] < 0) continue;
        int at = dst, source = -1;
        std::vector<int> chain;
        for (;;) {
            const auto hit = resolved.find(at);
            if (hit != resolved.end()) { source = hit->second; break; }
            chain.push_back(at);
            const int next = sources[at];
            if (next < 0) { source = at; break; }
            check(next, sources.size());
            if (next >= at) { source = next; break; }
            at = next;
        }
        for (int v : chain) resolved.emplace(v, source);
        out.emplace_back(dst, source);
    }
    return out;
}
// Read halo is distinct from the solver/write set. Weld source rows are read
// but not diffused unless they are already in the write set.
inline std::vector<int> add_weld_reads(std::vector<int> read, std::size_t count,
                                       const std::vector<std::pair<int,int>>& plan) {
    std::unordered_set<int> seen(read.begin(), read.end());
    for (const auto& p : plan) append(read, seen, p.second, count);
    return read;
}
inline std::vector<int> halo_only(const std::vector<int>& read, const std::vector<int>& write) {
    const std::unordered_set<int> selected(write.begin(), write.end());
    std::vector<int> out;
    for (int v : read) if (!selected.count(v)) out.push_back(v);
    return out;
}
// Read every source before applying the copies, so the resolved plan is
// independent of the order in which the selected vertices were enumerated.
template<class WeightVector>
void apply_weld_plan(WeightVector& weights, const std::vector<std::pair<int,int>>& plan) {
    std::vector<typename WeightVector::value_type> values;
    values.reserve(plan.size());
    for (const auto& p : plan) values.push_back(weights.at(p.second));
    for (std::size_t i = 0; i < plan.size(); ++i)
        weights.at(plan[i].first).swap(values[i]);
}
}} // namespace skin_brush::region

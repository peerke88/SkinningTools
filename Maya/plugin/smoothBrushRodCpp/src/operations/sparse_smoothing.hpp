#pragma once
// Phase 05: Maya-independent, compact local Jacobi solver. The authoritative
// shared skin cache and the Relax matrix layout remain map-based.
#include "data/weight_constraints.hpp"
#include "sbr_profile.hpp"
#include "sbr_parallel.hpp"
#include <array>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace skin_brush { namespace sparse_smoothing {
using Entry = std::pair<int,float>;
using MapRow = std::map<int,float>;
using Weights = std::vector<MapRow>;

// Sorted local influence slots. Common <=8-influence rows have no per-row
// allocations. Larger rows overflow without truncation (including unlimited mode).
class Row {
public:
    static constexpr std::size_t inline_capacity = 8;
    const Entry* begin() const { return data(); }
    const Entry* end() const { return data() + _size; }
    Entry* begin() { return data(); }
    Entry* end() { return data() + _size; }
    std::size_t size() const { return _size; }
    bool empty() const { return !_size; }
    void clear() { _size = 0; _overflow.clear(); }
    void append(int id, float value) {
        assert(empty() || (end()-1)->first < id);
        if (_size < inline_capacity) _inline_entries[_size] = Entry(id, value);
        else {
            if (_size == inline_capacity) _overflow.assign(_inline_entries.begin(), _inline_entries.end());
            _overflow.emplace_back(id, value);
        }
        ++_size;
    }
    float get(int id) const {
        const auto* it = std::lower_bound(begin(), end(), id,
            [](const Entry& p, int k) { return p.first < k; });
        return it != end() && it->first == id ? it->second : 0.0f;
    }
private:
    const Entry* data() const { return _size <= inline_capacity ? _inline_entries.data() : _overflow.data(); }
    Entry* data() { return _size <= inline_capacity ? _inline_entries.data() : _overflow.data(); }
    // Do not use the MSVC extension keyword _inline as a member identifier.
    std::array<Entry, inline_capacity> _inline_entries{};
    std::vector<Entry> _overflow;
    std::size_t _size = 0;
};

// Per-reference, per-mode lazy edge cache. A large flood bypasses retention;
// when a mode fills, reset its bounded working set. Coefficients are copied
// immediately into contiguous scratch so no cached reference survives eviction.
class EdgeCache {
public:
    explicit EdgeCache(std::size_t limit=32768) : _limit(limit) {}
    void clear() { for (auto& mode : _rows) mode.clear(); }
    void invalidate(unsigned mode) { _rows.at(mode).clear(); }
    std::size_t size(unsigned mode) const { return _rows.at(mode).size(); }
    template<class Build>
    const std::vector<float>& row(unsigned mode, int vertex, std::size_t count,
                                  bool retain, const Build& build, bool& hit) {
        auto& rows = _rows.at(mode);
        const auto found = rows.find(vertex);
        if (found != rows.end() && found->second.size() == count) {
            hit = true; return found->second;
        }
        hit = false;
        if (found != rows.end()) rows.erase(found);
        _temporary.clear(); build(_temporary);
        if (_temporary.size() != count) throw std::runtime_error("SBR: mismatched edge stencil");
        if (!retain || !_limit) return _temporary;
        if (rows.size() >= _limit) rows.clear();
        return rows.emplace(vertex, _temporary).first->second;
    }
    bool retain(std::size_t region) const { return region <= _limit; }
private:
    std::array<std::unordered_map<int,std::vector<float>>,4> _rows;
    std::size_t _limit;
    std::vector<float> _temporary;
};

struct Accumulator {
    std::vector<int> touched;
    std::vector<unsigned char> marked;
    std::vector<float> sums;
    void reset(std::size_t slots) { sums.assign(slots,0.0f); marked.assign(slots,0); touched.clear(); }
};
struct Scratch : Accumulator {
    std::unordered_map<int,std::size_t> local;
    std::vector<int> vertices, ids;
    std::vector<Row> rows, next, initial;
    std::vector<weight_constraints::Row> frozen;
    std::vector<unsigned char> locked;
    std::vector<Accumulator> other_lanes;
    struct Edge { std::size_t row; float coefficient; };
    std::vector<Edge> edges;
    std::vector<std::size_t> offsets;
    void release() { *this = Scratch(); }
};
struct Workspace { EdgeCache coefficients; Scratch scratch; };

inline bool fixed_value(const weight_constraints::Ranges& ranges, float v) {
    for (const auto& r : ranges) if (v >= r.first && v <= r.second) return true;
    return false;
}
inline weight_constraints::Row logical_row(const Row& row, const std::vector<int>& ids) {
    weight_constraints::Row out;
    for (const auto& p : row) out.emplace(static_cast<unsigned>(ids[p.first]), p.second);
    return out;
}

// Input neighbors and coefficient arrays must have identical order. Each
// selected row is written at the end of each Jacobi iteration; halo rows stay
// immutable. The sparse union includes initial fixed values even if a previous
// iteration pruned them. Accumulation order and arithmetic match Phase 04.
template<class Neighbors,class Coefficients,class Cancel,class Progress>
void solve(Weights& weights, const std::vector<int>& write, int nb_bones,
           const std::vector<bool>& locks, const weight_constraints::Ranges& ranges,
           int max_influences, float t, float prune_threshold, Workspace& workspace,
           const Neighbors& neighbors, const Coefficients& coefficients,
           const Cancel& canceled, const Progress& progress) {
    if (write.empty()) return;
    if (nb_bones < 0 || locks.size() < static_cast<std::size_t>(nb_bones))
        throw std::runtime_error("SBR: invalid influence layout");
    auto& s = workspace.scratch;
    const std::size_t n = write.size();
    const unsigned lanes = parallel::lanes_for(n,parallel::smooth_grain);
    const bool constrained = !ranges.empty() || std::find(locks.begin(),locks.end(),true) != locks.end();
    {
        profile::Stage stage("smooth.prepare_sparse");
        s.local.clear(); s.vertices.clear(); s.ids.clear(); s.edges.clear(); s.offsets.clear();
        s.local.reserve(n); s.vertices.reserve(n); s.offsets.reserve(n+1);
        auto insert = [&](int v) {
            if (v < 0 || static_cast<std::size_t>(v) >= weights.size()) throw std::runtime_error("SBR: invalid smooth vertex");
            auto inserted = s.local.emplace(v, s.vertices.size());
            if (inserted.second) s.vertices.push_back(v);
            return inserted.first->second;
        };
        for (int v : write) if (insert(v) + 1 != s.vertices.size())
            throw std::runtime_error("SBR: duplicate smooth vertex");
        if (s.vertices.size() != n) throw std::runtime_error("SBR: duplicate smooth vertex");
        {
        profile::Stage stencil_stage("smooth.edge_coefficients");
        for (int v : write) {
            const auto& ring = neighbors(v);
            const auto& coeff = coefficients(v, ring.size());
            if (coeff.size() != ring.size()) throw std::runtime_error("SBR: mismatched edge stencil");
            s.offsets.push_back(s.edges.size());
            for (std::size_t i=0; i<ring.size(); ++i) s.edges.push_back(Scratch::Edge{insert(ring[i]), coeff[i]});
        }
        s.offsets.push_back(s.edges.size());
        }
        // Compress the logical IDs of just the local read region. No allocation
        // indexed by the skeleton's largest sparse logical influence ID.
        for (int v : s.vertices) for (const auto& p : weights[v]) {
            if (p.first < 0 || p.first >= nb_bones) throw std::runtime_error("SBR: invalid smooth influence index");
            s.ids.push_back(p.first);
        }
        std::sort(s.ids.begin(),s.ids.end());
        s.ids.erase(std::unique(s.ids.begin(),s.ids.end()),s.ids.end());
        s.rows.resize(s.vertices.size()); s.next.resize(n);
        s.initial.resize(constrained || max_influences > 0 ? n : 0);
        s.frozen.resize(constrained ? n : 0);
        s.locked.resize(s.ids.size());
        for (std::size_t i=0; i<s.ids.size(); ++i) s.locked[i] = locks[s.ids[i]];
        std::size_t overflow_rows = 0;
        for (std::size_t i=0; i<s.vertices.size(); ++i) {
            auto& row = s.rows[i]; row.clear();
            for (const auto& p : weights[s.vertices[i]]) {
                const int slot = static_cast<int>(std::lower_bound(s.ids.begin(),s.ids.end(),p.first)-s.ids.begin());
                row.append(slot,p.second);
            }
            if (row.size() > Row::inline_capacity) ++overflow_rows;
            if (i < s.initial.size()) s.initial[i] = row;
            if (i < s.frozen.size()) {
                auto& frozen = s.frozen[i]; frozen.clear();
                for (const auto& p : row) if (s.locked[p.first] || fixed_value(ranges,p.second))
                    frozen.emplace(static_cast<unsigned>(p.first),p.second);
            }
        }
        s.reset(s.ids.size());
        s.other_lanes.resize(lanes-1);
        for (auto& scratch : s.other_lanes) scratch.reset(s.ids.size());
        profile::set("smooth_local_rows", s.vertices.size());
        profile::set("smooth_local_influences", s.ids.size());
        profile::set("smooth_input_overflow_rows", overflow_rows);
        profile::set("smooth_stencil_edges",s.edges.size());
    }
    struct Counts { profile::Count candidates=0, neighbor_entries=0, invalid=0; };
    std::array<Counts,parallel::max_lanes> counts{};
    profile::Count dense_slots = 0;
    profile::set("smooth_diffusion_threads",lanes);
    for (int iter=0; iter<3; ++iter) {
        if (canceled()) break;
        profile::Stage stage("smooth.diffusion_iteration");
        profile::add("smooth_iterations");
        dense_slots += profile::Count(n) * static_cast<unsigned>(nb_bones);
        parallel::run_chunks(n, lanes, [&](unsigned lane,std::size_t first,std::size_t last) {
            auto& a = lane == 0 ? static_cast<Accumulator&>(s) : s.other_lanes[lane-1];
            Counts local;
            for (std::size_t i=first; i<last; ++i) {
                Row& out = s.next[i]; out.clear();
                const Row& current = s.rows[i];
                float sum_wij = 0.0f;
                auto touch = [&](int slot) {
                    if (!a.marked[slot]) { a.marked[slot] = 1; a.sums[slot] = 0.0f; a.touched.push_back(slot); }
                };
                for (std::size_t e=s.offsets[i]; e<s.offsets[i+1]; ++e) {
                    const auto& edge = s.edges[e]; sum_wij += edge.coefficient;
                    const Row& adjacent = s.rows[edge.row]; local.neighbor_entries += adjacent.size();
                    for (const auto& p : adjacent) { touch(p.first); a.sums[p.first] += p.second * edge.coefficient; }
                }
                if (!std::isfinite(sum_wij) || sum_wij == 0.0f) out = current;
                else {
                    for (const auto& p : current) touch(p.first);
                    if (constrained) for (const auto& p : s.initial[i]) touch(p.first);
                    std::sort(a.touched.begin(),a.touched.end()); local.candidates += a.touched.size();
                    // Omit zero/absent influences. On finite nonzero stencils their
                    // Phase 04 candidate is exactly zero and would be pruned.
                    for (int slot : a.touched) {
                        float w = current.get(slot);
                        const float initial = constrained ? s.initial[i].get(slot) : w;
                        if (s.locked[slot] || fixed_value(ranges,initial)) w = initial;
                        else { const float average = a.sums[slot] / sum_wij; w = w * (1.0f-t) + average*t; }
                        if (!std::isfinite(w)) { out = current; ++local.invalid; break; }
                        if (w > prune_threshold) out.append(slot,w);
                    }
                    if (constrained && !s.frozen[i].empty() && !weight_constraints::normalize_layout(out,&s.frozen[i])) out = current;
                }
                for (int slot : a.touched) a.marked[slot]=0;
                a.touched.clear();
            }
            counts[lane].candidates += local.candidates;
            counts[lane].neighbor_entries += local.neighbor_entries;
            counts[lane].invalid += local.invalid;
        });
        // Only the write region swaps; each iteration reads one stable buffer.
        for (std::size_t i=0; i<n; ++i) std::swap(s.rows[i],s.next[i]);
        progress();
    }
    profile::Count candidates=0, neighbor_entries=0, invalid=0;
    for (unsigned i=0; i<lanes; ++i) {
        candidates+=counts[i].candidates; neighbor_entries+=counts[i].neighbor_entries; invalid+=counts[i].invalid;
    }
    if (invalid) profile::add("smooth_invalid_rows",invalid);
    profile::set("smooth_influence_slots_scanned",candidates);
    profile::set("smooth_sparse_candidates",candidates);
    profile::set("smooth_dense_slots_baseline",dense_slots);
    profile::set("smooth_dense_slots_avoided",dense_slots-candidates);
    profile::set("smooth_neighbor_entries",neighbor_entries);
    {
        profile::Stage stage("smooth.normalize");
        if (max_influences <= 0) parallel::for_rows(n,parallel::normalize_grain,[&](unsigned,std::size_t i) {
            weight_constraints::normalize_layout(s.rows[i],constrained ? &s.frozen[i] : nullptr);
        });
        for (std::size_t i=0; i<n; ++i) {
            Row& row = s.rows[i];
            auto& dst = weights[write[i]];
            if (max_influences > 0) {
                const auto result = weight_constraints::project(logical_row(s.initial[i],s.ids),logical_row(row,s.ids),1.0,max_influences,locks,ranges);
                dst.clear(); for (const auto& p : result.weights) dst.emplace(static_cast<int>(p.first),static_cast<float>(p.second));
            } else {
                // Merge into the authoritative map only once. Retain unchanged
                // tree nodes, erase removed IDs, insert new ones.
                auto it=dst.begin();
                for (const auto& p : row) {
                    const int logical=s.ids[p.first];
                    while (it!=dst.end() && it->first<logical) it=dst.erase(it);
                    if (it!=dst.end() && it->first==logical) { it->second=p.second; ++it; }
                    else dst.emplace_hint(it,logical,p.second);
                }
                dst.erase(it,dst.end());
            }
        }
    }
    // Prevent one huge flood from pinning a second full-mesh working set.
    if (s.vertices.size()>32768 || s.edges.size()>262144 || s.ids.capacity()>65536) s.release();
}
}} // namespace skin_brush::sparse_smoothing

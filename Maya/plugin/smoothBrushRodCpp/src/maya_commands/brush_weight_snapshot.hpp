#pragma once
#include <map>
#include <vector>
#include <maya/MObjectHandle.h>

namespace skin_brush {
// A command-owned transaction. Only touched vertices are captured. The data
// remain usable after cache rebuild, clear, and reference recapture.
class BrushWeightSnapshot {
public:
    using Row = std::map<unsigned, double>;
    using Rows = std::vector<Row>;
    void initialize(MObject skin, MObject shape, const std::vector<int>& vertices);
    Rows capture() const;
    void apply(const Rows& rows, const Rows& rollback, bool reset_all = false) const;
    bool solver_row(std::size_t index, const std::vector<std::map<int, float>>& weights,
                    const Row& original, Row& row) const;
    void sync_cache(const Rows& rows, std::vector<std::map<int, float>>& weights) const;
    bool valid() const;
    const std::vector<int>& vertices() const { return _vertices; }
    static std::size_t entry_count(const Rows& rows);
private:
    using InfluenceMap = std::map<unsigned, MObjectHandle>;
    static InfluenceMap influences(MObject skin);
    void write_rows(const Rows& rows, bool reset_all, bool& started) const;
    MObjectHandle _skin, _shape;
    unsigned _vertex_count = 0;
    std::vector<int> _vertices;
    InfluenceMap _influences;
};
}

// Inline implementation: no new compiled source entry required by older build setups.
#include "sbr_profile.hpp"
#include <maya/MFnSkinCluster.h>
#include <maya/MFnDependencyNode.h>
#include <maya/MFnMesh.h>
#include <maya/MDagPathArray.h>
#include <maya/MPlug.h>
#include <toolbox_maya/utils/find_node.hpp>
#include "toolbox_maya/data/skin_output.hpp"
#include <maya/MGlobal.h>
#include <stdexcept>
#include <set>
#include <cmath>
#include <utility>
#include "data/weight_delta.hpp"

namespace skin_brush {
namespace snapshot_detail {
inline bool live(const MObjectHandle& h) { return h.isAlive() && h.isValid(); }
inline void require(const MStatus& status) {
    if (status != MS::kSuccess) throw std::runtime_error(status.errorString().asChar());
}
inline MPlug weight_list(MObject skin) {
    MStatus status;
    MFnDependencyNode fn(skin, &status);
    require(status);
    MPlug plug = fn.findPlug("weightList", true, &status);
    require(status);
    return plug;
}
inline MPlug row_plug(const MPlug& list, int vertex) {
    MStatus status;
    MPlug row = list.elementByLogicalIndex(static_cast<unsigned>(vertex), &status);
    require(status);
    row = row.child(0, &status);
    require(status);
    return row;
}
}
inline BrushWeightSnapshot::InfluenceMap BrushWeightSnapshot::influences(MObject skin) {
    MStatus status;
    MFnSkinCluster fn(skin, &status); snapshot_detail::require(status);
    MDagPathArray paths;
    fn.influenceObjects(paths, &status); snapshot_detail::require(status);
    InfluenceMap mapping;
    for (unsigned i = 0; i < paths.length(); ++i) {
        unsigned index = fn.indexForInfluenceObject(paths[i], &status); snapshot_detail::require(status);
        mapping.emplace(index, MObjectHandle(paths[i].node()));
    }
    return mapping;
}
inline void BrushWeightSnapshot::initialize(MObject skin, MObject shape, const std::vector<int>& vertices) {
    _skin = MObjectHandle(skin); _shape = MObjectHandle(shape);
    MStatus status;
    MFnMesh fn(shape, &status); snapshot_detail::require(status);
    _vertex_count = static_cast<unsigned>(fn.numVertices(&status)); snapshot_detail::require(status);
    std::set<int> seen;
    for (int v : vertices) {
        if (v < 0 || static_cast<unsigned>(v) >= _vertex_count || !seen.insert(v).second)
            throw std::runtime_error("SBR: invalid or duplicate stroke vertex");
    }
    _vertices = vertices;
    _influences = influences(skin);
}
inline bool BrushWeightSnapshot::valid() const {
    if (!snapshot_detail::live(_skin) || !snapshot_detail::live(_shape)) return false;
    MObject output;
    if (!resolve_skin_output(_skin.object(), output) || !(_shape == output)) return false;
    MStatus status;
    MFnMesh fn(output, &status); snapshot_detail::require(status);
    const auto n = fn.numVertices(&status); snapshot_detail::require(status);
    if (static_cast<unsigned>(n) != _vertex_count) return false;
    const auto current = influences(_skin.object());
    if (current.size() != _influences.size()) return false;
    for (const auto& item : _influences) {
        auto found = current.find(item.first);
        if (!snapshot_detail::live(item.second) || found == current.end() || !(found->second == item.second)) return false;
    }
    return true;
}
inline BrushWeightSnapshot::Rows BrushWeightSnapshot::capture() const {
    if (!valid()) throw std::runtime_error("SBR: stroke mesh or influence layout changed");
    Rows rows;
    rows.reserve(_vertices.size());
    const MPlug list = snapshot_detail::weight_list(_skin.object());
    for (int v : _vertices) {
        const MPlug row = snapshot_detail::row_plug(list, v);
        MStatus status;
        Row values;
        const unsigned count = row.numElements(&status); snapshot_detail::require(status);
        for (unsigned j = 0; j < count; ++j) {
            MPlug item = row.elementByPhysicalIndex(j, &status); snapshot_detail::require(status);
            const unsigned index = item.logicalIndex(&status); snapshot_detail::require(status);
            double value = 0.0;
            snapshot_detail::require(item.getValue(value));
            if (!std::isfinite(value)) throw std::runtime_error("SBR: non-finite source weight");
            values.emplace(index, value);
        }
        rows.push_back(std::move(values));
    }
    profile::add("snapshot_read_vertices", _vertices.size());
    profile::add("snapshot_read_plugs", entry_count(rows));
    return rows;
}
inline void BrushWeightSnapshot::write_rows(const Rows& rows, bool reset_all, bool& started) const {
    if (rows.size() != _vertices.size() || !valid())
        throw std::runtime_error("SBR: cannot restore stroke; mesh or influence layout changed");
    const MPlug list = snapshot_detail::weight_list(_skin.object());
    // Snapshot the current scene values before preflight, then build the exact
    // set of changes. Never reset/rewrite an unchanged influence.
    struct Change { MPlug plug; double value; };
    std::vector<Change> changes;
    profile::Count zero_calls = 0, value_calls = 0, written = 0;
    for (std::size_t i = 0; i < _vertices.size(); ++i) {
        MPlug row = snapshot_detail::row_plug(list, _vertices[i]);
        MStatus status;
        Row current;
        const unsigned count = row.numElements(&status); snapshot_detail::require(status);
        for (unsigned j = 0; j < count; ++j) {
            MPlug item = row.elementByPhysicalIndex(j, &status); snapshot_detail::require(status);
            const unsigned index = item.logicalIndex(&status); snapshot_detail::require(status);
            double value = 0.0;
            snapshot_detail::require(item.getValue(value));
            if (!std::isfinite(value)) throw std::runtime_error("SBR: non-finite current weight");
            current.emplace(index, value);
        }
        const auto delta = weight_delta::changes(current, rows[i]);
        if (!delta.empty()) ++written;
        for (const auto& value : delta) {
            MPlug item = row.elementByLogicalIndex(value.first, &status); snapshot_detail::require(status);
            if (item.isLocked() || item.isDestination())
                throw std::runtime_error("SBR: changed weight plug is locked or driven");
            changes.push_back(Change{item, value.second});
        }
    }
    // All rows and changes are preflighted before the first actual write.
    for (auto& change : changes) {
        started = true;
        snapshot_detail::require(change.plug.setDouble(change.value));
        if (change.value == 0.0) ++zero_calls; else ++value_calls;
    }
    (void)reset_all; // historical parameter retained; all writes are differential
    profile::add("write_candidate_vertices", _vertices.size());
    profile::add("written_vertices", written);
    profile::add("write_zero_calls", zero_calls);
    profile::add("write_value_calls", value_calls);
}
inline void BrushWeightSnapshot::apply(const Rows& rows, const Rows& rollback, bool reset_all) const {
    profile::Stage stage(reset_all ? "maya.write_subset" : "maya.write_snapshot");
    if (rollback.size() != _vertices.size()) throw std::runtime_error("SBR: invalid rollback snapshot");
    bool started = false;
    try { write_rows(rows, reset_all, started); }
    catch (...) {
        if (started) {
            bool restoring = false;
            try { write_rows(rollback, false, restoring); }
            catch (...) { MGlobal::displayError("SBR: weight write failed and rollback was incomplete; inspect the test scene"); }
        }
        throw;
    }
}
inline bool BrushWeightSnapshot::solver_row(std::size_t index,
                                                const std::vector<std::map<int, float>>& weights,
                                                const Row& original, Row& row) const {
    row.clear();
    const int v = _vertices.at(index);
    for (const auto& value : weights.at(static_cast<std::size_t>(v))) {
        if (value.first < 0 || _influences.find(static_cast<unsigned>(value.first)) == _influences.end() ||
            !std::isfinite(double(value.second))) return false;
        const auto id = static_cast<unsigned>(value.first);
        const auto prev = original.find(id);
        // Preserve exact source doubles for unchanged float values.
        row.emplace(id, prev != original.end() && static_cast<float>(prev->second) == value.second
                        ? prev->second : double(value.second));
    }
    return true;
}
inline void BrushWeightSnapshot::sync_cache(const Rows& rows, std::vector<std::map<int, float>>& weights) const {
    if (rows.size() != _vertices.size()) throw std::runtime_error("SBR: invalid cache synchronization rows");
    for (std::size_t i = 0; i < _vertices.size(); ++i) {
        std::map<int, float> next;
        for (const auto& value : rows[i]) {
            if (!std::isfinite(value.second)) throw std::runtime_error("SBR: non-finite source weight");
            if (value.second > 1e-6f) {
                if (_influences.find(value.first) == _influences.end())
                    throw std::runtime_error("SBR: nonzero weight for missing influence");
                next.emplace(static_cast<int>(value.first), static_cast<float>(value.second));
            }
        }
        weights.at(static_cast<std::size_t>(_vertices[i])).swap(next);
    }
}
inline std::size_t BrushWeightSnapshot::entry_count(const Rows& rows) {
    std::size_t count = 0; for (const auto& row : rows) count += row.size(); return count;
}
} // namespace skin_brush

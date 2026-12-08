#include "operations/smoothing.hpp"
#include "operations/sparse_smoothing.hpp"
#include <toolbox_mesh/mesh_utils.hpp>
#include <toolbox_mesh/iterators/first_ring_it.hpp>
#include <toolbox_maya/utils/progress_window.hpp>
#include <toolbox_maya/utils/sub_mesh.hpp>
#include "data/rig.hpp"
#include "sbr_settings.hpp"

namespace skin_brush {

// Preserve Phase 04's original coefficient formulas and neighbor order.
// In particular, mixed mode's short-edge clamp differs from eEDGE_LENGTH.
static void fill_edge_row(std::vector<float>& out, Smoothing_type type,
                          const Rig& rig, int vertex,
                          const std::vector<int>& ring) {
    out.resize(ring.size());
    if (type == eEDGE_LENGTH || (type == eMIXED_LINK && !rig.get_extra_vertex_links()[vertex].empty())) {
        const Vec3 position = rig.vertex(vertex);
        float total_length = 0.0f;
        for (std::size_t j=0; j<ring.size(); ++j) {
            float len = (position-rig.vertex(ring[j])).norm();
            if (type == eMIXED_LINK && len < 1e-6f) len=1e-6f;
            total_length += len;
            out[j]=len;
        }
        for (auto& value : out) value=total_length/value;
    } else if (type == eCOTAN || type == eMIXED_LINK) {
        for (std::size_t j=0; j<ring.size(); ++j)
            out[j]=mesh_utils::laplacian_cotan_weight(rig.geom(),rig.topo(),vertex,static_cast<unsigned>(j));
    } else {
        std::fill(out.begin(),out.end(),1.0f);
    }
}

void smooth_skin_weights_all_joints(std::vector<std::map<int, float> >& weights,
                                    const Rig& rig,
                                    const std::vector<tbx::Vec2>& constraints,
                                    int max_influences,
                                    const std::vector<bool>& locked_joints,
                                    const Sub_mesh& sub_mesh,
                                    Smoothing_type type,
                                    sparse_smoothing::Workspace* persistent) {
    Progress_window window("Smoothing",4);
    sparse_smoothing::Workspace temporary;
    auto& workspace = persistent ? *persistent : temporary;
    const First_ring_it first_ring(type == eMIXED_LINK ? rig.get_augmented_first_ring() : rig.topo().first_ring());
    const auto write = sub_mesh.vertex_list();
    const bool retain = persistent && workspace.coefficients.retain(write.size());
    const unsigned mode = static_cast<unsigned>(type);
    profile::Count hits=0, misses=0;
    weight_constraints::Ranges ranges;
    for (const auto& r : constraints) ranges.emplace_back(r.x,r.y);
    const float t = type == eCOTAN || type == eMIXED_LINK ? 0.9f : 1.0f;
    bool started=false;
    // Only the phase-05 preparation stage is new. The solver still performs
    // three Jacobi iterations and the Phase-04 constrained final projection.
    sparse_smoothing::solve(weights,write,static_cast<int>(rig.skel().get_max_size_bones()),
        locked_joints,ranges,max_influences,t,g_prune_threshold,workspace,
        [&](int v) -> const std::vector<int>& { return first_ring.first_ring_at(v); },
        [&](int v,std::size_t count) -> const std::vector<float>& {
            bool hit=false;
            const auto& result = workspace.coefficients.row(mode,v,count,retain,
                [&](std::vector<float>& out) { fill_edge_row(out,type,rig,v,first_ring.first_ring_at(v)); },hit);
            if (hit) ++hits; else ++misses;
            return result;
        },
        [&]() { if (!started) { window.add_progess(); started=true; } return window.is_canceled(); },
        [&]() { window.add_progess(); });
    profile::set("smooth_edge_cache_hits",hits);
    profile::set("smooth_edge_cache_misses",misses);
    profile::set("smooth_edge_cache_rows",workspace.coefficients.size(mode));
}

} // namespace skin_brush

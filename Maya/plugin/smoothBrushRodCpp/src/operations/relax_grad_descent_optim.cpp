#include "operations/relax_grad_descent_optim.hpp"
#include "operations/relax_local.hpp"
#include "maya_nodes/node_swe_cache.hpp"
#include "data/rig.hpp"
#include "data/build_examples.hpp"
#include "data/skin_deformer.hpp"
#include "data/user_data.hpp"
#include "data/user_data_enum.hpp"
#include "toolbox_mesh/mesh_geometry.hpp"
#include "toolbox_mesh/mesh_topology.hpp"
#include "toolbox_mesh/iterators/first_ring_it.hpp"
#include "toolbox_maya/utils/sub_mesh.hpp"
#include "toolbox_maya/utils/progress_window.hpp"
#include "sbr_settings.hpp"
#include "sbr_profile.hpp"

namespace skin_brush {
namespace {
struct RelaxCache : User_data::Data {
    Build_examples examples;
    // Separate cotan and augmented stencils. Budget applies per mode; the
    // registry already destroys solver data on a reference/radius rebuild.
    relax_local::MatrixCache cotan, volume;
    explicit RelaxCache(const Rig& rig)
        : examples(&rig.skel(), &rig.mesh()) {
        profile::Stage stage("relax.example_poses");
        Build_examples::build_ex_for_arap_optimization(examples);
    }
};
RelaxCache& get_relax_cache(Node_swe_cache& cache,const Rig& rig) {
    auto* data=cache.get_user_data();
    auto* solver=data->get_data<RelaxCache>(eRelaxGradDesc);
    if (!solver) {
        profile::Stage stage("relax.create_solver");
        profile::add("relax_solver_created");
        tbx::Uptr<RelaxCache> owner(new RelaxCache(rig));
        solver=owner.get(); data->push_data(std::move(owner),eRelaxGradDesc);
    }
    return *solver;
}
inline relax_local::Vec convert(const tbx::Vec3& v) { return relax_local::Vec(v.x,v.y,v.z); }
} // namespace

void relax_grad_descent_optim(Node_swe_cache* cache,
        std::vector<std::map<int,float>>& weights,const Rig& rig,
        const weight_constraints::Ranges& ranges,const std::vector<bool>& locks,
        const weight_constraints::FrozenRows& source_rows,bool extra_links,
        const tbx_maya::Sub_mesh& sub_mesh,int max_iterations) {
    if (!sub_mesh.size()) return;
    if (max_iterations<1 || max_iterations>1000)
        throw std::runtime_error("SBR: relaxIterations must be 1 through 1000");
    auto& solver=get_relax_cache(*cache,rig);
    auto& matrices=extra_links?solver.volume:solver.cotan;
    relax_local::Workspace local;
    const auto& ring=extra_links?rig.get_augmented_first_ring():rig.topo().first_ring();
    const auto& coeff=extra_links?rig.get_augmented_per_edge_weights():rig.get_per_edge_weights();
    // Keep Phase 04's float summation and coefficient convention.
    const auto* sums=extra_links?nullptr:&rig.get_sum_edge_weights();
    {
        profile::Stage stage("relax.prepare_local");
        local.prepare(weights,sub_mesh.vertex_list(),
            [&](int v)->const std::vector<int>& { return ring.at(v); },
            [&](int v,std::size_t e) { return coeff.at(v).at(e); },
            [&](int v,int n,std::size_t) { return convert(rig.vertex(v)-rig.vertex(n)); },
            [&](int v) { if (sums) return (*sums)[v]; float s=0.0f; for (float w:coeff[v]) s+=w; return s; },
            g_prune_threshold,matrices);
    }
    profile::set("relax_read_region_vertices",local.rotation_vertices);
    profile::set("relax_local_rows",local.vertices.size());
    profile::set("relax_pruned_vertices",local.vertices.size());
    profile::set("relax_matrix_cache_hits",local.stats.hits);
    profile::set("relax_matrix_cache_misses",local.stats.misses);
    profile::set("relax_layout_invalidations",local.stats.invalidations);
    profile::set("relax_matrix_vertices",local.stats.misses);
    profile::set("relax_matrix_rebuilds",local.stats.misses?1:0);
    profile::set("relax_matrix_coefficients",local.stats.coefficients);
    profile::set("relax_matrix_payload_bytes",local.stats.coefficients*sizeof(double));
    profile::set("relax_example_poses",solver.examples.nb_examples());
    profile::set("relax_iteration_budget",max_iterations);
    if (!local.stats.hits && !local.stats.misses) return;

    weight_constraints::FrozenRows frozen;
    for (std::size_t i=0;i<local.targets;++i) {
        const auto& v=local.vertices[i]; const auto& original=source_rows.at(v.id);
        weight_constraints::Row values;
        for (const auto& p:original)
            if (weight_constraints::fixed(p.first,p.second,locks,ranges)) values.emplace(p);
        for (const auto& p:v.row) {
            const auto id=static_cast<unsigned>(p.first);
            const double before=weight_constraints::get(original,id);
            if (weight_constraints::fixed(id,before,locks,ranges)) values.emplace(id,before);
        }
        if (!values.empty()) frozen.emplace(v.id,std::move(values));
    }
    profile::set("relax_frozen_rows",frozen.size());
    // Cancellation before all poses have contributed must never retain a
    // partially built matrix or commit partial weights.
    tbx_maya::Progress_window window("Skin Weight Relaxation (GD)",
            static_cast<int>(solver.examples.nb_examples())+max_iterations);
    window.set_delay(1.5);
    {
        profile::Stage stage("relax.pose_preparation");
        for (unsigned p=0;p<solver.examples.nb_examples();++p) {
            if (window.is_canceled()) { profile::set("relax_cancelled_preparation",1); throw std::runtime_error("SBR: Relax preparation cancelled"); }
            const auto& dfm=solver.examples.get_deformer(p);
            // Only native immutable data cross into the worker pool. The old
            // Skin_deformer accessors contain Maya diagnostic assertions; do
            // not call them on a worker, even on an exceptional path.
            if (dfm._dirty) throw std::runtime_error("SBR: virtual skin deformer is not initialized");
            const auto& transforms=dfm._skinning_transfos;
            const auto& points=rig.geom()._vertices;
            local.add_pose(
                [&](int v,const relax_local::Row& row) {
                    tbx::Vec3 pos(0.0f);
                    for (const auto& pair:row)
                        pos += tbx::Vec3(transforms.at(pair.first) * tbx::Point3(points.at(v))) * pair.second;
                    return convert(pos);
                },
                [&](int v,int id)->relax_local::DVec {
                    return convert(tbx::Vec3(tbx::Transfo_d(transforms.at(id)) * tbx::Point3_d(points.at(v)))).cast<double>();
                },
                [&](int v,int id)->relax_local::DVec {
                    return convert(tbx::Vec3(tbx::Transfo(transforms.at(id)) * tbx::Point3(points.at(v)))).cast<double>();
                });
            window.add_progess(1);
        }
    }
    if (window.is_canceled()) { profile::set("relax_cancelled_preparation",1); throw std::runtime_error("SBR: Relax preparation cancelled"); }
    local.retain(matrices,local.targets<=32768);
    profile::set("relax_matrix_cache_rows",matrices.size());
    profile::set("relax_matrix_cache_payload_bytes",matrices.bytes());
    profile::set("relax_deformed_positions",local.stats.evaluations);
    profile::set("relax_legacy_deformation_evaluations",local.stats.legacy_evaluations);
    profile::set("relax_svd_vertices",local.stats.rotations);
    profile::set("relax_transformed_influence_samples",local.stats.samples);
    const bool flood=local.targets==rig.nb_vertices();
    std::size_t rejected=0;
    for (int i=0;i<max_iterations;++i) {
        if (window.is_canceled()) break;
        profile::Stage stage("relax.gradient_step");
        profile::add("relax_iterations");
        bool fallback=false;
        const float norm=local.step(frozen,flood && i>0,flood,rejected,fallback);
        if (fallback) profile::add("relax_bb_fallbacks");
        window.add_progess(1);
        // Preserve historical preliminary step + convergence test. The
        // explicit budget counts that preliminary step (default 61).
        if (i>0 && norm<0.00001f) { profile::set("relax_converged",1); break; }
    }
    profile::set("relax_rejected_steps",rejected);
    window.stop();
    { profile::Stage stage("relax.fetch_weights"); local.write(weights); }
}
} // namespace skin_brush

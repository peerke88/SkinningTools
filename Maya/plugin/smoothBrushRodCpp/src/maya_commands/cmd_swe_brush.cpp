#include "maya_commands/cmd_swe_brush.hpp"
#include "sbr_profile.hpp"
#include "sbr_parallel.hpp"
#include <array>
#include "data/brush_region.hpp"
#include "data/brush_strength.hpp"
#include "data/weight_constraints.hpp"
#include "maya_commands/brush_constraint_policy.hpp"
#include <algorithm>
#include <cmath>
#include "toolbox_maya/data/skin_output.hpp"

// -----------------------------------------------------------------------------

#include <maya/MArgList.h>
#include <maya/MGlobal.h>
#include <stdexcept>

// -----------------------------------------------------------------------------

#include <toolbox_maya/data/maya_skeleton_utils.hpp>
#include <toolbox_maya/utils/maya_error.hpp>
#include <toolbox_maya/utils/maya_dag_nodes.hpp>
#include <toolbox_maya/utils/type_conversion.hpp>
#include <toolbox_maya/utils/sub_mesh.hpp>
#include <toolbox_maya/utils/maya_mfnmesh_utils.hpp>

//--------
#include <toolbox_stl/vector.hpp>
#include <toolbox_mesh/iterators/first_ring_it.hpp>
#include <toolbox_maya/utils/find_node.hpp>

// -----------------------------------------------------------------------------

#include "toolbox_mesh/mesh_geometry.hpp"
#include "toolbox_mesh/mesh_topology.hpp"
//#include "maya_commands/cmd_swe_edit.hpp"
#include "toolbox_stl/time_tracker.hpp"
#include "operations/smoothing.hpp"

#include "operations/relax_grad_descent_optim.hpp"
#include "operations/smoothing.hpp"
#include "data/brush.hpp"
#include "data/rig.hpp"
#include "sbr_utils.hpp"
#include "toolbox_maya/data/maya_skin_weights.hpp"

using namespace tbx_maya;

// =============================================================================
namespace skin_brush {
// =============================================================================

char Cmd_swe_brush::_s_name[] = "SBR_brush";

// -----------------------------------------------------------------------------

static MString get_flag_string(const MArgList& args, const MString& str)
{
    MStatus status;
    unsigned len = args.length(&status);
    mayaCheck(status);
    MString name_arg;
    for(unsigned i = 0; i < len; ++i)
    {
        MString val = args.asString(i, &status);

        if( status == MS::kSuccess && str == val )
        {
            name_arg = args.asString(++i, &status);
            mayaCheck( status );
            break; // only one occurence is necessary.
        }
    }
    return name_arg;
}

// -----------------------------------------------------------------------------

/// fetch the argument "-smooth" string (skin_cluster_name)
static MString get_flag_smooth(const MArgList& args) {
    return get_flag_string(args, "-smooth");
}

// -----------------------------------------------------------------------------

/// fetch the argument "-brushContext" string (skin_cluster_name)
static MString get_flag_brush_context(const MArgList& args) {
    return get_flag_string(args, "-brushContext");
}

// -----------------------------------------------------------------------------

/// fetch the argument "-relaxation" string (skin_cluster_name)
static MString get_flag_relaxation(const MArgList& args) {
    return get_flag_string(args, "-relaxation");
}

// -----------------------------------------------------------------------------

/// fetch the argument "-buildCache" string (skin_cluster_name)
static MString get_flag_build_cache(const MArgList& args) {
    return get_flag_string(args, "-buildCache");
}

// -----------------------------------------------------------------------------

/// fetch the argument "-fixValues" double (min) double (max)
static weight_constraints::Ranges get_flag_fix_values(const MArgList& args)
{
    MStatus status;
    weight_constraints::Ranges constraints;
    unsigned len = args.length(&status);
    mayaCheck(status);

    for(unsigned i = 0; i < len; ++i)
    {
        MString val = args.asString(i, &status);

        if( status == MS::kSuccess && MString("-fixValues") == val )
        {

            double min = args.asDouble(++i, &status);
            if (!status) throw std::runtime_error("SBR: invalid fixValues minimum");
            double max = args.asDouble(++i, &status);
            if (!status || !std::isfinite(min) || !std::isfinite(max) || min > max)
                throw std::runtime_error("SBR: invalid fixValues range");
            constraints.emplace_back(min, max);
        }
    }
    return constraints;
}

// -----------------------------------------------------------------------------

static int get_flag_int(const MArgList& args,
                        const MString& str,
                        int default_value)
{
    MStatus status;
    unsigned len = args.length(&status);
    mayaCheck(status);
    int value = default_value;
    for(unsigned i = 0; i < len; ++i)
    {
        MString val = args.asString(i, &status);

        if( status == MS::kSuccess && str == val )
        {

            value = args.asInt(++i, &status);
            if (!status) throw std::runtime_error("SBR: invalid integer flag argument");
            break; // only one occurence is necessary.
        }
    }
    return value;
}

// -----------------------------------------------------------------------------

static double get_flag_double(const MArgList& args,
                              const MString& str,
                              double default_value)
{
    MStatus status;
    unsigned len = args.length(&status);
    mayaCheck(status);
    double value = default_value;
    for(unsigned i = 0; i < len; ++i)
    {
        MString val = args.asString(i, &status);

        if( status == MS::kSuccess && str == val )
        {

            value = args.asDouble(++i, &status);
            if (!status) throw std::runtime_error("SBR: invalid numeric flag argument");
            break; // only one occurence is necessary.
        }
    }
    return value;
}

// -----------------------------------------------------------------------------

/// fetch the argument "-maxInfluences" int
static int get_flag_max_influences(const MArgList& args) {
    return get_flag_int(args, "-maxInfluences", -1);
}

// -----------------------------------------------------------------------------

/// fetch the argument "-brushMask" int (slot) int (length array) int[] (vert_ids) float[] (brush_values)
/// @note the last two arguments are optional if length array is null.
/// Usually used with artUserPaintCtx -sac
static std::vector<Brush> get_flag_brush_mask(const MArgList& args)
{
    MStatus status;
    std::vector<Brush> mask;
    unsigned len = args.length(&status);
    mayaCheck(status);

    for(unsigned i = 0; i < len; ++i)
    {
        MString val = args.asString(i, &status);

        if( status == MS::kSuccess && MString("-brushMask") == val )
        {
            // no idea what the 'slot' value stand for but we have to skip it...
            args.asInt(++i, &status); // slot
            if (!status) throw std::runtime_error("SBR: invalid brush slot");
            int len = args.asInt(++i, &status);
            if (!status || len < 0) throw std::runtime_error("SBR: invalid brush mask length");
            MIntArray ints;
            MDoubleArray floats;
            if( len > 0 )
            {
                ints = args.asIntArray(++i, &status);
                if (!status) throw std::runtime_error("SBR: invalid brush index array");
                floats = args.asDoubleArray(++i, &status);
                if (!status) throw std::runtime_error("SBR: invalid brush value array");
            }

            if (ints.length() != floats.length() || ints.length() != static_cast<unsigned>(len))
                throw std::runtime_error("SBR: brush mask arrays do not match their declared length");
            for(unsigned j = 0; j < ints.length(); ++j)
                mask.push_back(Brush(ints[j], static_cast<float>(brush_strength::clamp(floats[j]))));
        }
    }
    return mask;
}

// -----------------------------------------------------------------------------

static bool has_flag(const MArgList& args, const MString& flag_name)
{
    MStatus status;
    unsigned len = args.length(&status);
    mayaCheck(status);
    for(unsigned i = 0; i < len; ++i)
    {
        MString val = args.asString(i, &status);

        if( status == MS::kSuccess && flag_name == val ) {
            return true;
        }
    }
    return false;
}

// -----------------------------------------------------------------------------

MStatus Cmd_swe_brush::doIt(const MArgList& args)
{
    profile::Session profiling("brush.doIt");
    MStatus status = MS::kSuccess;

    try
    {        

        MString raw_command = MString(_s_name)+" "+to_str(args);

        _skin_cluster_name = "";
        _locked_joints.clear();
        _action = eUndef;
        _has_result = false;



        if ( (_skin_cluster_name = get_flag_build_cache(args)).length() >0 )
        {
            _action = eBuildCache;
            profile::tag("action", "buildCache");
            MObject skin_cluster = get_MObject(_skin_cluster_name);
            MGlobal::displayInfo("Build cache make sure you are in bind pose");
            if (!Node_swe_cache::build_cache(skin_cluster)) return MS::kFailure;
            profile::set("success", 1);
            return MS::kSuccess;
        }


        // -------------
        // Extract flags
        // -------------
        _brush_context = get_flag_brush_context(args);
        _fixed_ranges = get_flag_fix_values(args);
        _constraints.clear();
        for (const auto& range : _fixed_ranges)
            _constraints.emplace_back(static_cast<float>(range.first), static_cast<float>(range.second));
        _max_influences = get_flag_max_influences( args );
        if (_max_influences < -1) throw std::runtime_error("SBR: invalid maxInfluences");
        const int relax_iterations = get_flag_int(args, "-relaxIterations", 61);
        if (relax_iterations < 1 || relax_iterations > 1000)
            throw std::runtime_error("SBR: relaxIterations must be 1 through 1000");
        _extra_links = has_flag( args , "-enableExtraLinks");

        std::vector<Brush> mask = get_flag_brush_mask( args ); // -brushMask int (slot) int (length array) int[] (vert_ids) float[] (brush_values)

        if( (_skin_cluster_name = get_flag_smooth( args )).length() > 0 ) // -smooth string (skin cluster)
        {
            _skin_cluster = get_MObject( _skin_cluster_name );
            _action = eSmooth;
        }        
        else if( (_skin_cluster_name = get_flag_relaxation( args )).length() > 0 ) // -relaxation string (skin cluster))
        {
            _skin_cluster = get_MObject( _skin_cluster_name );
            _action = eRelax;
        }               

        // -----
        // Check command flags
        // -----
        _flood = has_flag(args, "-flood");

        if( _action == eUndef){
            MGlobal::displayError("Incorrect command argument! Please check flags and argument are valid: ");
            MGlobal::displayError("(Undefined stroke, missing or wrong action flag such as -smooth, -relaxation etc.) ");
            MGlobal::displayError(raw_command);
            return MS::kFailure;
        } else if( _skin_cluster_name == "" ) {
            MGlobal::displayError("Incorrect command argument! Please check flags and argument are valid: ");
            MGlobal::displayError("(skin cluster name missing) ");
            MGlobal::displayError(raw_command);
            return MS::kFailure;
        } else if( _brush_context == "" && !_flood ) {
            MGlobal::displayError("Incorrect command argument! Please check flags and argument are valid: ");
            MGlobal::displayError("(brush context is missing) ");
            MGlobal::displayError(raw_command);
            return MS::kFailure;
        }

        // true when the user paints with a brush
        // false when user applies the brush by vertex/face/... selection.
        bool is_brush_stroke = has_flag(args, "-brushMask");
        profile::tag("action", _action == eSmooth ? "smooth" : "relax");
        // Artisan can send empty stamps; never turn them into a component flood.
        if (is_brush_stroke && (mask.empty() || std::none_of(mask.begin(), mask.end(),
                [](const Brush& b) { return b._val > 0.0f; }))) {
            profile::set("empty_mask_noop", 1);
            profile::set("success", 1);
            return MS::kSuccess;
        }
        profile::set("mask_vertices", mask.size());
        profile::set("is_brush_mask", is_brush_stroke);
        profile::set("flood", _flood);
        profile::set("volume_enabled", _extra_links);
        profile::tag("influence_limit_mode", _max_influences < 0 ? "skinCluster" : (_max_influences == 0 ? "unlimited" : "override"));
        _max_influences = constraint_policy::max_influences(_skin_cluster, _max_influences);
        profile::set("max_influences", _max_influences);

        if( (mask.size() > 0 || is_brush_stroke) && !_flood )
        {
            MObject mesh_shape;
            if( !resolve_skin_output(_skin_cluster, mesh_shape) ){
                mayaAbort("Can't find output mesh");
            }
        }

        auto lease = Node_swe_cache::ensure_reference(_skin_cluster);
        auto* _cache = lease.get(); // only borrowed during this invocation
        if (!_cache) {
            MGlobal::displayError("SBR: unable to reconstruct reference; capture the current pose explicitly if appropriate.");
            return MS::kFailure;
        }
        _cache->update(); // at most one conservative refresh per invocation
        const auto nb_verts = _cache->whole_mesh().size();
        profile::set("mesh_vertices", nb_verts);
        std::vector<int> selection;
        std::vector<std::pair<int,int>> weld_plan;
        brush_strength::Values strengths, explicit_strengths;
        if (is_brush_stroke) {
            for (const auto& b : mask) {
                brush_strength::add(explicit_strengths, b._v_idx, b._val, nb_verts);
                selection.push_back(b._v_idx);
            }
            selection = region::unique(selection, nb_verts);
            selection.erase(std::remove_if(selection.begin(), selection.end(), [&](int v) {
                return explicit_strengths.at(v) <= 0.0;
            }), selection.end());
            for (int v : selection) strengths.emplace(v, explicit_strengths.at(v));
            profile::set("positive_mask_vertices", selection.size());
        } else {
            build_selection(selection, _skin_cluster, mask);
            selection = region::unique(selection, nb_verts);
            if (selection.empty() && _flood) selection = _cache->whole_mesh().vertex_list();
            for (int v : selection) strengths.emplace(v, 1.0);
            explicit_strengths = strengths;
        }
        if (selection.empty()) {
            profile::set("success", 1);
            return MS::kSuccess;
        }
        if (!_cache->is_init()) return MS::kFailure;
        auto& rig = *_cache->get_rig();
        if (_extra_links) {
            profile::Stage stage("volume.precompute");
            _radius_extra_links = static_cast<float>(get_flag_double(args, "-enableExtraLinks", 0.0));
            if (!std::isfinite(_radius_extra_links) || _radius_extra_links <= 0.0f)
                throw std::runtime_error("SBR: volume radius must be finite and positive");
            const bool radius_changed = _radius_extra_links != rig.get_user_radius_extra_links();
            try {
                rig.precompute_extra_links(_radius_extra_links);
                if (radius_changed) _cache->reset_solver_data();
                if (selection.size() < nb_verts) {
                    brush_strength::propagate(selection, strengths, explicit_strengths, nb_verts,
                        [&](int v) -> const std::vector<int>& { return rig.get_weld_list()[v]; });
                    if (is_brush_stroke)
                        brush_strength::propagate(selection, strengths, explicit_strengths, nb_verts,
                            [&](int v) -> const std::vector<int>& { return rig.get_extra_vertex_links()[v]; });
                }
                weld_plan = region::weld_plan(selection, rig.get_weld_source_vertex());
            } catch (...) {
                // A failed/cancelled volume rebuild must not leave partially
                // initialized links or a solver with stale matrix dimensions.
                _cache->invalidate_reference();
                throw;
            }
        }
        const Sub_mesh sub_mesh(selection);
        // Smooth reads one ring: Jacobi iterations only update selected rows.
        // Relax's SVD rotations are evaluated for selected + direct neighbors,
        // and each rotation reads another ring. Include the exact second halo.
        const First_ring_it connectivity(_extra_links ? rig.get_augmented_first_ring() : rig.topo().first_ring());
        auto read_region = selection.size() == nb_verts ? selection :
            grow_selection(selection, connectivity, _action == eRelax ? 2 : 1);
        read_region = region::add_weld_reads(std::move(read_region), nb_verts, weld_plan);
        profile::set("query_region_vertices", read_region.size());
        profile::set("read_region_vertices", read_region.size());
        profile::set("write_region_vertices", selection.size());
        {
            _locked_joints = constraint_policy::locked_joints(*(_cache->get_skeleton()));            
            // Command owns both snapshots; never retain the registry lease in undo history.
            {
                profile::Stage stage("undo.snapshot");
                _snapshot.initialize(_skin_cluster, _cache->find_output_mesh(), sub_mesh.vertex_list());
                _original_weights = _snapshot.capture();
                _snapshot.sync_cache(_original_weights, _cache->get_skeleton()->_weights);
            }
            const auto halo = region::halo_only(read_region, selection);
            profile::set("read_halo_vertices", halo.size());
            skin_weights::get_subset_through_mplug(_skin_cluster, halo, _cache->get_skeleton()->_weights);
            profile::set("solver_vertices", sub_mesh.size());
            profile::set("influence_slots", _cache->get_skeleton()->get_max_size_bones());
            if (profile::active()) {
                profile::Stage stage("profile.weight_stats");
                const auto entries = BrushWeightSnapshot::entry_count(_original_weights);
                profile::set("undo_vertices", _original_weights.size());
                profile::set("undo_entries", entries);
                profile::set("undo_weight_payload_bytes", profile::weight_payload_bytes(_original_weights, entries));
                // Full cache payload is measured only during cold/dirty full reads.
                // Do not introduce a mesh-wide scan just for profiling.
            }
            status = solve_and_apply(*_cache, sub_mesh, weld_plan, strengths, relax_iterations);
            if (status != MS::kSuccess) return status;
            _has_result = true;
            std::vector<bool>().swap(_locked_joints);
            std::vector<tbx::Vec2>().swap(_constraints);
            weight_constraints::Ranges().swap(_fixed_ranges);
            if (profile::active()) {
                const auto entries = BrushWeightSnapshot::entry_count(_result_weights);
                profile::set("redo_entries", entries);
                profile::set("redo_weight_payload_bytes", profile::weight_payload_bytes(_result_weights, entries));
            }
        }

    }
    catch (std::exception& e)
    {
        MGlobal::displayError( e.what() );
        std::cerr << e.what();
        Node_swe_cache::mark_weights_dirty(_skin_cluster);
        status = MS::kFailure;
    }

    profile::set("success", status == MS::kSuccess);
    return status;
}

// -----------------------------------------------------------------------------

MStatus Cmd_swe_brush::solve_and_apply(Node_swe_cache& cache, const Sub_mesh& sub_mesh,
                                      const std::vector<std::pair<int,int>>& weld_plan,
                                      const brush_strength::Values& strengths, int relax_iterations)
{
    auto* _cache = &cache;
    profile::Session profiling("brush.solve");
    profile::Stage redo_stage("brush.redo");
    profile::tag("action", _action == eSmooth ? "smooth" : (_action == eRelax ? "relax" : "other"));
    profile::set("solver_vertices", sub_mesh.size());
    try
    {

        if (!_cache->is_init() || !_snapshot.valid())
            return MS::kFailure;
        if(_action == eUndef)
            return MS::kSuccess;        

        // shortcuts
        const Rig& rig = *(_cache->get_rig());        
        std::vector<std::map<int, float> >& weights = _cache->get_skeleton()->_weights;        

        // Keep infeasible source rows out of the solver so they cannot affect
        // neighboring Jacobi/ARAP results as if their weights had changed.
        std::vector<int> feasible_vertices;
        weight_constraints::FrozenRows source_rows;
        for (std::size_t i = 0; i < _snapshot.vertices().size(); ++i) {
            const int v = _snapshot.vertices()[i];
            if (weight_constraints::feasible(_original_weights[i], _locked_joints, _fixed_ranges, _max_influences)) {
                feasible_vertices.push_back(v);
                if (_action == eRelax) source_rows.emplace(v, _original_weights[i]);
            }
        }
        const Sub_mesh feasible_mesh(feasible_vertices);
        profile::set("solver_feasible_vertices", feasible_mesh.size());
        if (feasible_mesh.size()) switch (_action) {
        case eSmooth:
        {
            profile::Stage stage("solver.smooth");
            Smoothing_type type = eCOTAN;
            if(_extra_links) {
                type = eMIXED_LINK;
            }

            smooth_skin_weights_all_joints(weights, rig, _constraints, 0, _locked_joints, feasible_mesh, type,
                                           &_cache->smooth_workspace());
        }break;        
        case eRelax:
        {
            profile::Stage stage("solver.relax");
            relax_grad_descent_optim(_cache, weights, rig, _fixed_ranges, _locked_joints, source_rows, _extra_links, feasible_mesh, relax_iterations);

        }break;        

        default:
            break;
        }

        if (_extra_links) {
            profile::Stage stage("volume.weld_copy");
            profile::set("weld_scan_vertices", weld_plan.size());
            profile::set("weld_copies", weld_plan.size());
            region::apply_weld_plan(weights, weld_plan);
        }
        if (!_cache->is_init() || !_snapshot.valid())
            throw std::runtime_error("SBR: brush reference changed before commit");
        // One shared projection, AFTER the seam copy and falloff blend. Lock
        // preservation and a strict cap take precedence over seam equality.
        {
            profile::Stage stage("weights.constraints");
            _result_weights.clear();
            _result_weights.resize(_original_weights.size());
            struct Counts { std::size_t conflicts=0, invalid=0; };
            std::array<Counts,parallel::max_lanes> counts{};
            const unsigned lanes=parallel::lanes_for(_original_weights.size(),parallel::constraints_grain);
            profile::set("constraint_threads",lanes);
            // solver_row is a native-only lookup of captured logical IDs and
            // numeric weights; no Maya handles are queried or copied here.
            // All scene validation, commits and warnings remain on the caller.
            parallel::run_chunks(_original_weights.size(),lanes,[&](unsigned lane,std::size_t first,std::size_t last) {
                Counts local;
                for (std::size_t i=first;i<last;++i) {
                    BrushWeightSnapshot::Row candidate;
                    if (!_snapshot.solver_row(i, weights, _original_weights[i], candidate)) {
                        ++local.invalid;
                        _result_weights[i]=_original_weights[i];
                        continue;
                    }
                    auto result=weight_constraints::project(_original_weights[i], candidate,
                        strengths.at(_snapshot.vertices()[i]), _max_influences, _locked_joints, _fixed_ranges);
                    if (result.status == weight_constraints::Status::conflict) ++local.conflicts;
                    if (result.status == weight_constraints::Status::invalid) ++local.invalid;
                    _result_weights[i]=std::move(result.weights);
                }
                counts[lane]=local;
            });
            std::size_t conflicts=0, invalid=0;
            for (unsigned lane=0;lane<lanes;++lane) { conflicts+=counts[lane].conflicts; invalid+=counts[lane].invalid; }
            profile::set("constraint_conflicts", conflicts);
            profile::set("constraint_invalid_rows", invalid);
            // A summary per command, not a warning per vertex. No modal UI.
            if (conflicts || invalid) {
                MString warning("SBR: preserved ");
                warning += static_cast<int>(conflicts);
                warning += " over-constrained and ";
                warning += static_cast<int>(invalid);
                warning += " invalid vertex rows.";
                MGlobal::displayWarning(warning);
            }
        }
        _cache->begin_local_write(_snapshot.vertices());
        bool applied = false;
        try {
            _snapshot.apply(_result_weights, _original_weights, true);
            applied = true;
            {
                profile::Stage stage("undo.result_snapshot");
                const auto actual = _snapshot.capture();
                // A locked weight must remain exact. Direct plug writes should
                // not trigger implicit re-normalization or a different cap.
                // If Maya did alter the result, roll back rather than accept it.
                for (std::size_t i = 0; i < actual.size(); ++i) {
                    if (!weight_delta::changes(actual[i], _result_weights[i]).empty())
                        throw std::runtime_error("SBR: Maya modified the projected weights during commit");
                }
                _snapshot.sync_cache(actual, weights);
                _result_weights = actual;
            }
            _cache->end_local_write(true);
        } catch (...) {
            if (applied) {
                try { _snapshot.apply(_original_weights, _result_weights); }
                catch (...) { MGlobal::displayError("SBR: failed to restore weights after result capture failure"); }
            }
            _cache->end_local_write(false);
            throw;
        }
    }
    catch (std::exception& e)
    {
        _cache->_cache_skin_weights_dirty = true;
        MGlobal::displayError( e.what() );
        std::cerr << e.what();
        return MS::kFailure;
    }

    profile::set("success", 1);
    return MS::kSuccess;

}

// -----------------------------------------------------------------------------

// Undo/redo remain independent of cache lifetime. A valid, resident cache may
// be synchronized opportunistically; failure to sync must not invalidate a
// successfully restored scene. Never create/rebuild a cache during undo.
MStatus Cmd_swe_brush::restore_snapshot(const BrushWeightSnapshot::Rows& target,
                                       const BrushWeightSnapshot::Rows& rollback) {
    Node_swe_cache::Lease cache;
    bool tracking = false;
    try {
        cache = Node_swe_cache::acquire(_skin_cluster);
        if (cache && cache->validate_target()) {
            cache->begin_local_write(_snapshot.vertices());
            tracking = true;
        }
    } catch (...) {
        // Registry preparation is optional for undo/redo.
        if (cache) cache->_cache_skin_weights_dirty = true;
        cache.reset();
    }
    BrushWeightSnapshot::Rows actual;
    try {
        // The opposing snapshot is the expected state, not necessarily the
        // current scene state after an external non-undoable weight edit.
        (void)rollback;
        const auto previous = _snapshot.capture();
        _snapshot.apply(target, previous);
        try {
            actual = _snapshot.capture();
            for (std::size_t i = 0; i < actual.size(); ++i) {
                if (!weight_delta::changes(actual[i], target[i]).empty())
                    throw std::runtime_error("SBR: Maya modified the undo/redo weights during restoration");
            }
        } catch (...) {
            try { _snapshot.apply(previous, target); }
            catch (...) { MGlobal::displayError("SBR: undo/redo readback failed and rollback was incomplete"); }
            throw;
        }
    } catch (const std::exception& e) {
        if (tracking) cache->end_local_write(false);
        Node_swe_cache::mark_weights_dirty(_skin_cluster);
        MGlobal::displayError(e.what());
        return MS::kFailure;
    }
    if (tracking) {
        bool synced = false;
        try {
            profile::Stage stage("undo.cache_sync");
            if (cache->is_init()) {
                _snapshot.sync_cache(actual, cache->get_skeleton()->_weights);
                synced = true;
                profile::add("undo_cache_synced_vertices", _snapshot.vertices().size());
            }
        } catch (...) { /* next use will refresh; scene undo already succeeded */ }
        cache->end_local_write(synced);
    } else Node_swe_cache::mark_weights_dirty(_skin_cluster);
    profile::set("success", 1);
    return MS::kSuccess;
}
MStatus Cmd_swe_brush::redoIt() {
    profile::Session profiling("brush.redoIt");
    profile::tag("action", _action == eSmooth ? "smooth" : "relax");
    return _has_result ? restore_snapshot(_result_weights, _original_weights) : MS::kFailure;
}
MStatus Cmd_swe_brush::undoIt() {
    profile::Session profiling("brush.undoIt");
    profile::tag("action", _action == eSmooth ? "smooth" : "relax");
    return _has_result ? restore_snapshot(_original_weights, _result_weights) : MS::kFailure;
}

}// END skin_brush Namespace

#pragma once
#include <maya/MPxCommand.h>
#include <toolbox_maths/vector2.hpp>
#include "maya_nodes/node_swe_cache.hpp"
#include "maya_commands/brush_weight_snapshot.hpp"
#include "data/brush_strength.hpp"
#include "data/weight_constraints.hpp"

namespace skin_brush {
class Cmd_swe_brush : public MPxCommand {
public:
    static char _s_name[];
    static void* creator() { return new Cmd_swe_brush(); }
    Cmd_swe_brush() : _action(eUndef), _flood(false), _extra_links(false),
        _radius_extra_links(0.0f), _max_influences(-1), _has_result(false) {}
    ~Cmd_swe_brush() override = default;
    MStatus doIt(const MArgList&) final;
    MStatus redoIt() override;
    MStatus undoIt() override;
    bool isUndoable() const final { return _has_result; }
private:
    enum Action_e { eSmooth, eRelax, eBuildCache, eUndef };
    MStatus solve_and_apply(Node_swe_cache& cache, const Sub_mesh& sub_mesh,
                            const std::vector<std::pair<int,int>>& weld_plan,
                            const brush_strength::Values& strengths, int relax_iterations);
    MStatus restore_snapshot(const BrushWeightSnapshot::Rows& target,
                             const BrushWeightSnapshot::Rows& rollback);
    Action_e _action;
    MString _skin_cluster_name;
    MObject _skin_cluster;
    MString _brush_context;
    std::vector<tbx::Vec2> _constraints;
    weight_constraints::Ranges _fixed_ranges;
    bool _flood;
    bool _extra_links;
    float _radius_extra_links;
    int _max_influences;
    std::vector<bool> _locked_joints;
    BrushWeightSnapshot _snapshot;
    BrushWeightSnapshot::Rows _original_weights;
    BrushWeightSnapshot::Rows _result_weights;
    bool _has_result;
};
} // namespace skin_brush

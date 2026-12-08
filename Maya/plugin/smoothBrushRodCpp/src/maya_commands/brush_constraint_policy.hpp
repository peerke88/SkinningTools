#pragma once
#include "data/weight_constraints.hpp"
#include "toolbox_maya/data/maya_skeleton.hpp"
#include <maya/MFnDependencyNode.h>
#include <maya/MPlug.h>
#include <maya/MIntArray.h>
#include <stdexcept>

namespace skin_brush { namespace constraint_policy {
inline void require(const MStatus& status) {
    if (status != MS::kSuccess) throw std::runtime_error(status.errorString().asChar());
}
// -1 = respect the skinCluster's maintainMaxInfluences flag; 0 = explicit
// unlimited; positive = explicit cap, independent of the skinCluster setting.
inline int max_influences(MObject skin, int requested) {
    if (requested < -1) throw std::runtime_error("SBR: maxInfluences must be -1, 0, or positive");
    if (requested >= 0) return requested;
    MStatus status;
    MFnDependencyNode fn(skin, &status); require(status);
    MPlug maintain = fn.findPlug("maintainMaxInfluences", true, &status); require(status);
    bool enabled = maintain.asBool(&status); require(status);
    if (!enabled) return 0;
    MPlug max = fn.findPlug("maxInfluences", true, &status); require(status);
    int value = max.asInt(&status); require(status);
    if (value < 1) throw std::runtime_error("SBR: active skinCluster maxInfluences is invalid");
    return value;
}
// Read the sparse logical-index lock array directly, not one MEL command per
// influence. Missing array entries are unlocked. Existing connected plugs
// are evaluated by Maya, including the standard joint.liw connection.
inline std::vector<bool> locked_joints(const tbx_maya::Maya_skeleton& skeleton) {
    MStatus status;
    MObject skin = skeleton.skin_cluster();
    MFnDependencyNode fn(skin, &status); require(status);
    MPlug locks = fn.findPlug("lockWeights", true, &status); require(status);
    MIntArray indices;
    locks.getExistingArrayAttributeIndices(indices, &status); require(status);
    std::vector<bool> result(skeleton.get_max_size_bones(), false);
    for (unsigned i = 0; i < indices.length(); ++i) {
        const int logical = indices[i];
        if (logical < 0 || static_cast<std::size_t>(logical) >= result.size()) continue;
        MPlug p = locks.elementByLogicalIndex(static_cast<unsigned>(logical), &status); require(status);
        result[logical] = p.asBool(&status); require(status);
    }
    return result;
}
}} // namespace skin_brush::constraint_policy

#pragma once

#include <maya/MFnSkinCluster.h>
#include <maya/MObjectArray.h>
#include <maya/MFn.h>

namespace skin_brush {
// The brush is defined on one polygon mesh. Resolve the actual geometry-filter
// output and logical plug index, not outputGeometry[0] or an Orig name guess.
inline bool resolve_skin_output(MObject skin, MObject& shape, unsigned* index = nullptr) {
    shape = MObject::kNullObj;
    MStatus status;
    MFnSkinCluster fn(skin, &status);
    if (!status) return false;
    MObjectArray outputs;
    status = fn.getOutputGeometry(outputs);
    if (!status || outputs.length() != 1 || !outputs[0].hasFn(MFn::kMesh)) return false;
    const unsigned logical = fn.indexForOutputShape(outputs[0], &status);
    if (!status) return false;
    shape = outputs[0];
    if (index) *index = logical;
    return true;
}
}

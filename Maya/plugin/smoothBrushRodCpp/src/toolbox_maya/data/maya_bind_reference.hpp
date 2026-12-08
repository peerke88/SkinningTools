#pragma once

// Phase 02: read-only Maya adapter for reconstructing the virtual reference.
// No MDGModifier, temporary shape, dagPose, timeline or transform edits.
#include <maya/MFnDependencyNode.h>
#include <maya/MFnMatrixData.h>
#include <maya/MFnMesh.h>
#include <maya/MFnSkinCluster.h>
#include <maya/MDagPathArray.h>
#include <maya/MIntArray.h>
#include <maya/MPlug.h>
#include <maya/MPlugArray.h>
#include <maya/MPointArray.h>
#include <maya/MFloatVectorArray.h>
#include <maya/MVector.h>
#include <maya/MObjectHandle.h>
#include <maya/MMatrix.h>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <toolbox_maya/utils/type_conversion.hpp>
#include <toolbox_maya/data/maya_mesh.hpp>
#include <toolbox_mesh/mesh_geometry.hpp>
#include <toolbox_mesh/mesh_topology.hpp>
#include <toolbox_mesh/mesh_utils.hpp>
#include "toolbox_maya/data/skin_output.hpp"
#include "sbr_profile.hpp"

namespace skin_brush { namespace bind_reference {
inline void require(const MStatus& s, const char* what) {
    if (s != MS::kSuccess)
        throw std::runtime_error(std::string("SBR: ") + what + ": " + s.errorString().asChar());
}
inline bool finite_float(double value) {
    return std::isfinite(value) && std::abs(value) <= (std::numeric_limits<float>::max)();
}
inline void validate_matrix(const MMatrix& m, const char* name) {
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c)
            if (!finite_float(m[r][c]))
                throw std::runtime_error(std::string("SBR: invalid numeric value in ") + name);
    // Maya stores affine matrices using row vectors. The toolbox uses column vectors.
    if (std::abs(m[0][3]) > 1e-8 || std::abs(m[1][3]) > 1e-8 ||
        std::abs(m[2][3]) > 1e-8 || std::abs(m[3][3] - 1.0) > 1e-8 || m.isSingular())
        throw std::runtime_error(std::string("SBR: non-affine or singular ") + name);
    // Reject inverses too ill-conditioned for the existing float solver.
    const MMatrix inv = m.inverse();
    if (!(m * inv).isEquivalent(MMatrix::identity, 1e-6) ||
        !(inv * m).isEquivalent(MMatrix::identity, 1e-6))
        throw std::runtime_error(std::string("SBR: unstable inverse for ") + name);
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c)
            if (!finite_float(inv[r][c]))
                throw std::runtime_error(std::string("SBR: inverse outside float range for ") + name);
}
inline MMatrix read_matrix(const MPlug& plug, const char* what) {
    MObject data;
    require(plug.getValue(data), what);
    MStatus status;
    MFnMatrixData fn(data, &status); require(status, what);
    const MMatrix value = fn.matrix(&status); require(status, what);
    validate_matrix(value, what);
    return value;
}
struct Matrices {
    MMatrix geometry;
    std::map<unsigned, MMatrix> bind_world;
    bool driven = false;
};
inline Matrices read_matrices(MObject skin) {
    profile::Stage stage("reference.read_bind_matrices");
    MStatus status;
    MFnSkinCluster fn(skin, &status); require(status, "skinCluster");
    MFnDependencyNode dep(skin, &status); require(status, "skinCluster dependency node");
    // Component-based influence geometry has extra deformation data not
    // represented by bindPreMatrix. Do not silently approximate it here.
    MPlug use_components = dep.findPlug("useComponents", true, &status);
    if (status == MS::kSuccess) {
        bool enabled = false;
        require(use_components.getValue(enabled), "useComponents");
        if (enabled) throw std::runtime_error("SBR: automatic reference does not support component-based influences");
    }
    MPlug geom = dep.findPlug("geomMatrix", true, &status); require(status, "geomMatrix plug");
    MPlug pre = dep.findPlug("bindPreMatrix", true, &status); require(status, "bindPreMatrix plug");
    Matrices result;
    result.geometry = read_matrix(geom, "geomMatrix");
    result.driven = geom.isDestination();
    MIntArray existing;
    pre.getExistingArrayAttributeIndices(existing, &status); require(status, "bindPreMatrix indices");
    std::set<unsigned> present;
    for (unsigned i = 0; i < existing.length(); ++i)
        if (existing[i] >= 0) present.insert(static_cast<unsigned>(existing[i]));
    MDagPathArray paths;
    fn.influenceObjects(paths, &status); require(status, "influence objects");
    if (!paths.length()) throw std::runtime_error("SBR: skinCluster has no influences");
    for (unsigned i = 0; i < paths.length(); ++i) {
        const unsigned index = fn.indexForInfluenceObject(paths[i], &status); require(status, "logical influence index");
        if (!present.count(index))
            throw std::runtime_error("SBR: no stored bindPreMatrix for logical influence " + std::to_string(index));
        MPlug plug = pre.elementByLogicalIndex(index, &status); require(status, "bindPreMatrix element");
        MMatrix bind = read_matrix(plug, "bindPreMatrix").inverse();
        validate_matrix(bind, "inverse bindPreMatrix");
        if (!result.bind_world.emplace(index, bind).second)
            throw std::runtime_error("SBR: duplicate logical influence index");
        result.driven = result.driven || plug.isDestination();
    }
    profile::set("reference_bind_matrices", result.bind_world.size());
    profile::set("reference_driven_matrices", result.driven);
    return result;
}
inline bool same_matrices(const Matrices& a, const Matrices& b) {
    // Absolute tolerance in Maya matrix space. This is intentionally separate
    // from solver tolerances: an animated prebind matrix is a reference change.
    if (a.bind_world.size() != b.bind_world.size() || a.driven != b.driven ||
        !a.geometry.isEquivalent(b.geometry, 1e-9)) return false;
    for (const auto& pair : a.bind_world) {
        const auto it = b.bind_world.find(pair.first);
        if (it == b.bind_world.end() || !pair.second.isEquivalent(it->second, 1e-9)) return false;
    }
    return true;
}
struct Geometry {
    MObject data;
    MObjectHandle direct_mesh_source;
};
inline bool same_array(const MIntArray& a, const MIntArray& b) {
    if (a.length() != b.length()) return false;
    for (unsigned i = 0; i < a.length(); ++i) if (a[i] != b[i]) return false;
    return true;
}
inline Geometry read_geometry(MObject skin, MObject output, unsigned geometry_index) {
    profile::Stage stage("reference.read_input_geometry");
    MStatus status;
    MFnDependencyNode dep(skin, &status); require(status, "skinCluster dependency node");
    MPlug inputs = dep.findPlug("input", true, &status); require(status, "skinCluster input plug");
    MPlug element = inputs.elementByLogicalIndex(geometry_index, &status); require(status, "skinCluster input element");
    MObject attr = dep.attribute("inputGeometry", &status); require(status, "inputGeometry attribute");
    MPlug input = element.child(attr, &status); require(status, "inputGeometry child plug");
    Geometry result;
    require(input.getValue(result.data), "inputGeometry data");
    if (result.data.isNull()) throw std::runtime_error("SBR: skinCluster inputGeometry is empty");
    MFnMesh input_fn(result.data, &status); require(status, "inputGeometry mesh data");
    MFnMesh output_fn(output, &status); require(status, "output mesh");
    const int n = input_fn.numVertices(&status); require(status, "input vertex count");
    const int out_n = output_fn.numVertices(&status); require(status, "output vertex count");
    if (n <= 0 || n != out_n)
        throw std::runtime_error("SBR: skinCluster input/output vertex counts differ; cannot map brush IDs");
    // Same vertex count is insufficient after a downstream topology-changing
    // deformer. Require identical polygon connectivity/ID ordering at capture.
    MIntArray in_counts, in_indices, out_counts, out_indices;
    require(input_fn.getVertices(in_counts, in_indices), "input polygon connectivity");
    require(output_fn.getVertices(out_counts, out_indices), "output polygon connectivity");
    if (!same_array(in_counts, out_counts) || !same_array(in_indices, out_indices))
        throw std::runtime_error("SBR: input/output polygon connectivity differs; automatic reference is unsafe");
    MPlugArray sources;
    input.connectedTo(sources, true, false, &status); require(status, "inputGeometry source");
    if (sources.length() == 1 && sources[0].node().hasFn(MFn::kMesh))
        result.direct_mesh_source = MObjectHandle(sources[0].node());
    profile::set("reference_input_vertices", n);
    profile::set("reference_geometry_index", geometry_index);
    return result;
}
} } // namespace skin_brush::bind_reference

// Implemented inline in this adapter so the legacy qmake and CMake projects do
// not need another translation unit. MFnMesh supports data objects directly.
namespace tbx_maya {
inline void Maya_mesh::load_bind_reference(MObject mesh_data, const MMatrix& bind_geometry) {
    using skin_brush::bind_reference::require;
    using skin_brush::bind_reference::finite_float;
    MStatus status;
    MFnMesh mesh(mesh_data, &status); require(status, "reference mesh function set");
    MPointArray points;
    MFloatVectorArray normals;
    MIntArray triangle_counts, triangle_ids;
    require(mesh.getPoints(points, MSpace::kObject), "reference mesh points");
    require(mesh.getVertexNormals(false, normals, MSpace::kObject), "reference mesh normals");
    require(mesh.getTriangles(triangle_counts, triangle_ids), "reference mesh triangles");
    if (!points.length() || normals.length() != points.length() ||
        !triangle_ids.length() || triangle_ids.length() % 3)
        throw std::runtime_error("SBR: invalid automatic reference mesh data");
    clear();
    _geom->_vertices.resize(points.length());
    _attributes.normals().resize(points.length());
    for (unsigned i = 0; i < points.length(); ++i) {
        const MPoint p = points[i] * bind_geometry;
        const auto n = normals[i];
        const MVector v = MVector(n.x, n.y, n.z).transformAsNormal(bind_geometry);
        if (!finite_float(p.x) || !finite_float(p.y) || !finite_float(p.z) ||
            !finite_float(v.x) || !finite_float(v.y) || !finite_float(v.z))
            throw std::runtime_error("SBR: non-finite reference mesh coordinate or normal");
        _geom->_vertices[i] = to_vec3(p);
        _attributes.normals()[i] = to_vec3(v);
    }
    _geom->_triangles.reserve(triangle_ids.length() / 3);
    for (unsigned i = 0; i < triangle_ids.length(); i += 3) {
        tbx_mesh::Tri_face face;
        for (unsigned j = 0; j < 3; ++j) {
            const int id = triangle_ids[i + j];
            if (id < 0 || static_cast<unsigned>(id) >= points.length())
                throw std::runtime_error("SBR: invalid vertex ID in reference triangle");
            face[j] = id;
        }
        _geom->_triangles.push_back(face);
    }
    tbx_mesh::mesh_utils::flip_edge_corners(*_geom);
    _topo->update(*_geom);
    _attributes.reset_pointers(*_geom, *_topo);
}
} // namespace tbx_maya

#include "toolbox_maya/data/maya_skin_weights.hpp"
#include "sbr_profile.hpp"
#include "toolbox_maya/data/skin_output.hpp"
#include <maya/MFnMesh.h>
#include <cmath>
#include <stdexcept>
#include <unordered_set>

#include "toolbox_maya/utils/maya_error.hpp"
#include "toolbox_maya/utils/sub_mesh.hpp"
#include "toolbox_maya/utils/maya_mfnmesh_utils.hpp"
#include "toolbox_maya/utils/maya_attributes.hpp"

// ----------------------------

#include <maya/MDagPathArray.h>
#include <maya/MObject.h>
#include <maya/MFnDependencyNode.h>
#include <maya/MPlug.h>
#include <maya/MArrayDataBuilder.h>
#include <maya/MFnSkinCluster.h>
#include <maya/MDataBlock.h>
#include <maya/MDoubleArray.h>
#include <maya/MDagPath.h>
#include <maya/MItGeometry.h>
#include <maya/MFnSingleIndexedComponent.h>
#include <toolbox_stl/timer.hpp>
#include <maya/MItMeshVertex.h>

// =============================================================================
namespace tbx_maya {
// =============================================================================

// =============================================================================
namespace skin_weights {
// =============================================================================

void get_all_through_mfnskincluster(
        MObject skin_cluster_node,
        std::vector< std::map<tbx::bone::Id, float> >& weights)
{
    MStatus status = MStatus::kSuccess;
    MFnSkinCluster skin_cluster(skin_cluster_node, &status);
    mayaCheck(status);

    MDagPath mesh_dag_path;
    mayaCheck( skin_cluster.getPathAtIndex(0, mesh_dag_path) );

    MObject mesh = mesh_dag_path.node();
    MItMeshVertex geom_it(mesh, &status);
    mayaCheck(status);

    weights.clear();
    weights.resize( geom_it.count() );

    MDagPathArray influence_objs;
    skin_cluster.influenceObjects(influence_objs, &status);
    mayaCheck(status);


    for(int i = 0; !geom_it.isDone(); geom_it.next(), ++i )
    {        
        MObject component = geom_it.currentItem(&status);
        mayaCheck(status);

        MDoubleArray weights_per_joint;
        unsigned influence_count;
        status = skin_cluster.getWeights(mesh_dag_path, component, weights_per_joint, influence_count);
        mayaCheck(status);

        // Filter out weights without influence
        std::map<tbx::bone::Id, float> map;
        unsigned len = weights_per_joint.length();
        for(unsigned i = 0; i < len; ++i)
        {
            if( weights_per_joint[i] > 1e-6f ){
                unsigned j_id = skin_cluster.indexForInfluenceObject( influence_objs[i],  &status);
                mayaCheck(status);
                map[int(j_id)] = (float)weights_per_joint[i];
            }
        }

        weights[i] = map ;
    }

}

void get_subset_through_mfnskincluster(
        MObject skin_cluster_node,
        const std::vector<int>& vertex_list,
        std::vector< std::map<tbx::bone::Id, float> >& weights)
{
    MStatus status = MStatus::kSuccess;
    MFnSkinCluster skin_cluster(skin_cluster_node, &status);
    mayaCheck(status);

    MDagPath mesh_dag_path;
    mayaCheck( skin_cluster.getPathAtIndex(0, mesh_dag_path) );

    MObject mesh = mesh_dag_path.node();
    MItMeshVertex geom_it(mesh, &status);
    mayaCheck(status);


    MDagPathArray influence_objs;
    skin_cluster.influenceObjects(influence_objs, &status);
    mayaCheck(status);


    for(unsigned i = 0; i < vertex_list.size(); ++i )
    {
        int v_idx = vertex_list[i];
        int dummy;
        mayaCheck(geom_it.setIndex( v_idx, dummy ));
        MObject component = geom_it.currentItem(&status);
        mayaCheck(status);

        MDoubleArray weights_per_joint;
        unsigned influence_count;
        status = skin_cluster.getWeights(mesh_dag_path, component, weights_per_joint, influence_count);
        mayaCheck(status);

        // Filter out weights without influence
        std::map<tbx::bone::Id, float> map;
        unsigned len = weights_per_joint.length();
        for(unsigned j = 0; j < len; ++j)
        {
            if( weights_per_joint[j] > 1e-6f ){
                unsigned j_id = skin_cluster.indexForInfluenceObject( influence_objs[j],  &status);
                mayaCheck(status);
                map[int(j_id)] = (float)weights_per_joint[j];
            }
        }

        weights[i] = map ;
    }

}

// -----------------------------------------------------------------------------

namespace {
void require_read(const MStatus& status) {
    if (status != MS::kSuccess) throw std::runtime_error(status.errorString().asChar());
}
using SparseRows = std::vector<std::map<tbx::bone::Id, float>>;
std::unordered_set<unsigned> active_indices(MObject skin) {
    MStatus status;
    MFnSkinCluster fn(skin, &status); require_read(status);
    MDagPathArray paths;
    fn.influenceObjects(paths, &status); require_read(status);
    std::unordered_set<unsigned> ids;
    for (unsigned i = 0; i < paths.length(); ++i) {
        const auto index = fn.indexForInfluenceObject(paths[i], &status); require_read(status);
        ids.insert(index);
    }
    return ids;
}
void read_sparse_row(const MPlug& vertex, SparseRows::value_type& result,
                     skin_brush::profile::Count& entries,
                     const std::unordered_set<unsigned>& active) {
    MStatus status;
    const MPlug row = vertex.child(0, &status); require_read(status);
    const unsigned count = row.numElements(&status); require_read(status);
    entries += count;
    SparseRows::value_type values;
    for (unsigned j = 0; j < count; ++j) {
        const MPlug item = row.elementByPhysicalIndex(j, &status); require_read(status);
        const unsigned index = item.logicalIndex(&status); require_read(status);
        double w = 0.0;
        require_read(item.getValue(w));
        if (!std::isfinite(w)) throw std::runtime_error("SBR: non-finite source weight");
        if (w > 1e-6f) {
            if (!active.count(index)) throw std::runtime_error("SBR: source weight references missing influence");
            const float value = static_cast<float>(w);
            if (!std::isfinite(value)) throw std::runtime_error("SBR: source weight exceeds float range");
            values[static_cast<tbx::bone::Id>(index)] = value;
        }
    }
    result.swap(values);
}
}
void get_all_through_mplug(MObject skin_cluster_node, SparseRows& weights) {
    skin_brush::profile::Stage stage("maya.read_all");
    skin_brush::profile::Count entries = 0;
    MObject shape;
    if (!skin_brush::resolve_skin_output(skin_cluster_node, shape))
        throw std::runtime_error("SBR: cannot resolve skinCluster output mesh for weight read");
    MStatus status;
    MFnMesh mesh(shape, &status); require_read(status);
    const int vertex_count = mesh.numVertices(&status); require_read(status);
    MFnDependencyNode deformer(skin_cluster_node, &status); require_read(status);
    const MPlug list = deformer.findPlug("weightList", true, &status); require_read(status);
    const unsigned count = list.numElements(&status); require_read(status);
    const auto active = active_indices(skin_cluster_node);
    SparseRows result(static_cast<std::size_t>(vertex_count));
    for (unsigned i = 0; i < count; ++i) {
        const MPlug vertex = list.elementByPhysicalIndex(i, &status); require_read(status);
        const unsigned id = vertex.logicalIndex(&status); require_read(status);
        if (id >= result.size()) continue; // stale row after topology edit
        read_sparse_row(vertex, result[id], entries, active);
    }
    weights.swap(result);
    skin_brush::profile::add("full_read_vertices", vertex_count);
    skin_brush::profile::add("full_read_plugs", entries);
    if (skin_brush::profile::active()) {
        skin_brush::profile::Stage stats("profile.weight_stats");
        const auto retained = skin_brush::profile::weight_entries(weights);
        skin_brush::profile::set("cache_weight_entries", retained);
        skin_brush::profile::set("cache_weight_payload_bytes", skin_brush::profile::weight_payload_bytes(weights, retained));
    }
}

void get_subset_through_mplug(MObject skin_cluster_node,
        const std::vector<int>& vertex_list, SparseRows& weights) {
    if (vertex_list.empty()) return;
    skin_brush::profile::Stage stage("maya.read_subset");
    skin_brush::profile::Count entries = 0;
    MStatus status;
    MFnDependencyNode deformer(skin_cluster_node, &status); require_read(status);
    const MPlug list = deformer.findPlug("weightList", true, &status); require_read(status);
    const auto active = active_indices(skin_cluster_node);
    for (int id : vertex_list) {
        if (id < 0 || static_cast<std::size_t>(id) >= weights.size())
            throw std::runtime_error("SBR: weight read vertex outside cache");
        const MPlug vertex = list.elementByLogicalIndex(static_cast<unsigned>(id), &status);
        require_read(status);
        read_sparse_row(vertex, weights[id], entries, active);
    }
    skin_brush::profile::add("subset_read_vertices", vertex_list.size());
    skin_brush::profile::add("subset_read_plugs", entries);
}

// -----------------------------------------------------------------------------

void set_all_through_mfncluster(
        MObject skin_cluster_node,
        const std::vector< std::map<tbx::bone::Id, float> >& weights)
{
    MStatus status = MStatus::kSuccess;
    MFnSkinCluster skin_cluster(skin_cluster_node, &status);
    mayaCheck(status);

    MDagPath mesh_dag_path;
    mayaCheck( skin_cluster.getPathAtIndex(0, mesh_dag_path) );
    MObject mesh_node = mesh_dag_path.node(&status);
    mayaCheck(status);
    int nb_verts = get_nb_vertices( mesh_node );

    MDagPathArray influence_objs;
    skin_cluster.influenceObjects(influence_objs, &status);
    mayaCheck(status);

    unsigned max_logical_index = 0;
    for(unsigned i = 0; i < influence_objs.length(); ++i)
    {
        unsigned j_id = skin_cluster.indexForInfluenceObject( influence_objs[i],  &status);
        mayaCheck(status);
        if(max_logical_index < j_id )
            max_logical_index = j_id;
    }

    std::vector<int> logical_to_sparse(max_logical_index+1);
    for(unsigned i = 0; i < influence_objs.length(); ++i)
    {
        unsigned j_id = skin_cluster.indexForInfluenceObject( influence_objs[i],  &status);
        mayaCheck(status);
        logical_to_sparse[j_id] = i;
    }

    // vertex indices
    MFnSingleIndexedComponent component_builder;
    MObject list_of_vertex_components = component_builder.create(MFn::kMeshVertComponent);
    for(int i = 0; i < nb_verts; ++i){
        component_builder.addElement(i);
    }

    MIntArray sparse_joint_indices;
    unsigned nb_joints = influence_objs.length();//joint_logical_idx.length();
    sparse_joint_indices.setLength( nb_joints );
    for(unsigned i = 0; i < nb_joints; i++)
        sparse_joint_indices[i] = i;

    // weight values
    MDoubleArray values(nb_verts * nb_joints, 0.0);

    for(int i = 0; i < nb_verts; ++i)
    {
        for(const std::pair<tbx::bone::Id, float>& value : weights[i])
        {
            int sparse_idx = logical_to_sparse[value.first];
            values[i * nb_joints + sparse_idx] = value.second;
        }
    }

    mayaCheck( skin_cluster.setWeights(mesh_dag_path,
                                       list_of_vertex_components,
                                       sparse_joint_indices,
                                       values,
                                       false,
                                       nullptr) );
}

// -----------------------------------------------------------------------------

void set_all_through_mplug(
        MObject skin_cluster_node,
        const std::vector< std::map<tbx::bone::Id, float> >& weights)
{
    MStatus status;
    MFnDependencyNode deformer_node(skin_cluster_node, &status);
    mayaCheck(status);
    MPlug weight_list_plug = deformer_node.findPlug(("weightList"), true, &status);
    mayaCheck(status);
    unsigned nb_verts = weight_list_plug.numElements(&status);
    mayaCheck(status);
    mayaAssert(nb_verts == weights.size());
    for( unsigned i = 0; i < nb_verts; i++ )
    {
        // weightList[i]
        MPlug ith_weights_plug = weight_list_plug[i];

        // weightList[i].weight
        MPlug plug_weights = ith_weights_plug.child(0); // access first compound child

        // First reset values to zero:
        int nb_weights = plug_weights.numElements();
        for( int j = 0; j < nb_weights; j++ ) {
            MPlug weight_plug = plug_weights[j];
            // weightList[i].weight[j]
            mayaCheck( weight_plug.setDouble( 0.0f ) );
        }

        for(const std::pair<tbx::bone::Id, float>& value : weights[i]) {
            MPlug weight_plug = plug_weights.elementByLogicalIndex( value.first );
            mayaCheck(status);

            // weightList[i].weight[value.second]
            mayaCheck( weight_plug.setDouble( value.second ) );
        }
    }
}

// -----------------------------------------------------------------------------

void set_subset_through_mplug(
        MObject skin_cluster_node,
        const std::vector<int>& vertex_list,
        const std::vector< std::map<tbx::bone::Id, float> >& weights)
{
    skin_brush::profile::Stage stage("maya.write_subset");
    skin_brush::profile::Count reset_calls = 0, assign_calls = 0;

    MStatus status;
    MFnDependencyNode deformer_node(skin_cluster_node, &status);
    mayaCheck(status);
    MPlug weight_list_plug = deformer_node.findPlug(("weightList"), true, &status);
    mayaCheck(status);
    //unsigned nb_verts = weight_list_plug.numElements(&status);
    unsigned nb_verts = weight_list_plug.evaluateNumElements(&status);
    mayaCheck(status);
    mayaAssert(nb_verts == weights.size());
    for( unsigned l = 0; l < vertex_list.size(); l++ )
    {
        unsigned index_vert = vertex_list[l];
        // weightList[i]
        //MPlug ith_weights_plug = weight_list_plug.elementByPhysicalIndex(index_vert, &status);
        MPlug ith_weights_plug = weight_list_plug.elementByLogicalIndex(index_vert, &status);
        mayaCheck(status);

        // weightList[i].weight
        MPlug plug_weights = ith_weights_plug.child(0, &status); // access first compound child
        mayaCheck(status);


        // First reset values to zero:
        int nb_weights = plug_weights.numElements();
        reset_calls += nb_weights;
        assign_calls += weights[index_vert].size();
        for( int j = 0; j < nb_weights; j++ ) {
            MPlug weight_plug = plug_weights[j];
            // weightList[i].weight[j]
            mayaCheck( weight_plug.setDouble( 0.0 ) );
        }

        for(const std::pair<tbx::bone::Id, float>& value : weights[index_vert]) {
            MPlug weight_plug = plug_weights.elementByLogicalIndex( value.first );
            mayaCheck(status);

            // weightList[i].weight[value.second]
            mayaCheck( weight_plug.setDouble( value.second ) );
        }
    }
    skin_brush::profile::add("written_vertices", vertex_list.size());
    skin_brush::profile::add("write_zero_calls", reset_calls);
    skin_brush::profile::add("write_value_calls", assign_calls);
}

}// END skin_weights Namespace =================================================

}// END tbx_maya Namespace =====================================================

#include "toolbox_maya/data/maya_skeleton.hpp"

#include <toolbox_stl/timer.hpp>
// -----
#include <toolbox_stl/vector.hpp>
#include <toolbox_maths/skel/bone_type.hpp>
#include <toolbox_stl/map.hpp>
// -----
#include "toolbox_maya/utils/maya_dag_nodes.hpp"
#include "toolbox_maya/utils/maya_utils.hpp"
#include "toolbox_maya/utils/maya_transform.hpp"
#include "toolbox_maya/utils/maya_error.hpp"
#include "toolbox_maya/utils/find_node.hpp"
#include <toolbox_maya/utils/maya_attributes.hpp>
#include "toolbox_maya/data/maya_skin_weights.hpp"
#include "toolbox_maya/utils/type_conversion.hpp"
// -----
#include <maya/MFnSkinCluster.h>
#include <maya/MFnDagNode.h>
#include <maya/MDagPathArray.h>
#include <limits>
#include <stdexcept>
#include <cmath>

using namespace tbx;

// =============================================================================
namespace tbx_maya {
// =============================================================================

std::vector<tbx::bone::Id> Maya_skeleton::compute_children( tbx::bone::Id bone_id ) const
{
    mayaAssert(bone_id > -1 && bone_id < tbx::bone::Id(_bones.size()));
    mayaAssert(_bones[bone_id].id() > -1);

    MStatus status;
    MDagPath vert_joint_path = _dag_paths[ bone_id ];

    int nb_children = vert_joint_path.childCount(&status);
    mayaCheck(status);
    std::vector<tbx::bone::Id> children;
    children.reserve(nb_children);
    for(int i = 0; i < nb_children; ++i)
    {
        MObject child = vert_joint_path.child(i, &status);
        mayaCheck(status);
        if( child.hasFn(MFn::kJoint) )
        {
            MDagPath child_path = get_MDagPath( child );
            int child_id = tbx::find(_dag_paths, child_path);
            if( child_id > -1 )
                children.push_back( child_id );
        }
    }

    return children;
}

// -----------------------------------------------------------------------------

tbx::bone::Id Maya_skeleton::compute_parent( tbx::bone::Id bone_id ) const
{
    mayaAssert(bone_id > -1 && bone_id < _bones.size());
    mayaAssert(_bones[bone_id].id() > -1);

    MStatus status;
    MDagPath vert_joint_path = _dag_paths[ bone_id ];

    MFnDagNode dag_node( vert_joint_path );
    unsigned nb_parents = dag_node.parentCount( &status );
    mayaCheck(status);
    if( nb_parents > 0)
    {
        MObject parent = dag_node.parent(0, &status);
        mayaCheck(status);
        if( parent.hasFn(MFn::kJoint) )
        {
            MDagPath parent_path = get_MDagPath( parent );
            int parent_id = tbx::find(_dag_paths, parent_path);
            return parent_id;
        }
    }
    return -1;
}

// -----------------------------------------------------------------------------

bone::Id Maya_skeleton::rec_find_root(bone::Id id, std::vector<bool>& visited) const
{
    visited[id] = true;
    bone::Id parent = _parents[id];
    if( parent > -1){
        return rec_find_root(parent, visited);
    } else {
        return id;
    }
}

// -----------------------------------------------------------------------------

std::vector<bone::Id> Maya_skeleton::compute_root_joints() const
{
    std::vector<bone::Id> root_joints;
    std::vector<bool> visited(get_max_size_bones(), false);

    for(const tbx::Bone& bone : *this){
        if( !visited[bone.id()] ){
            tbx::push_unique( root_joints, rec_find_root(bone.id(), visited));
        }
    }
    return root_joints;
}

// -----------------------------------------------------------------------------

tbx::Transfo Maya_skeleton::get_skinning_transfo(tbx::bone::Id bone_id) const
{
    mayaAssert(bone_id > -1 && bone_id < _bones.size());
    mayaAssert(_bones[bone_id].id() > -1);

    Transfo bind = this->get_bind_global( bone_id );
    MDagPath path = this->get_dag_path( bone_id );
    return world_transfo(path) * bind.fast_inverse();
}

// -----------------------------------------------------------------------------

const std::vector<MDagPath>& Maya_skeleton::get_dag_paths() const
{
    return _dag_paths;
}

// -----------------------------------------------------------------------------

const tbx::Bone& Maya_skeleton::bone(tbx::bone::Id bone_id) const
{
    mayaAssert(bone_id > -1 && bone_id < _bones.size());
    mayaAssert(_bones[bone_id].id() > -1);
    return _bones[bone_id];
}

// -----------------------------------------------------------------------------

Transfo Maya_skeleton::get_bind_global(tbx::bone::Id bone_id) const
{
    mayaAssert(bone_id > -1 && bone_id < _bones.size());
    mayaAssert(_bones[bone_id].id() > -1);
    return _bind_global[bone_id];
}

// -----------------------------------------------------------------------------

Transfo Maya_skeleton::get_bind_local(bone::Id bone_id) const
{
    mayaAssert(bone_id > -1 && bone_id < _bones.size());
    mayaAssert(_bones[bone_id].id() > -1);
    Transfo bind_lcl;
    bone::Id parent_id = _parents[bone_id];

    if(parent_id == -1)
        //FIXME: parent_id == -1 only means there is no influencing object, it does not mean there is no parent.
        bind_lcl = get_bind_global(bone_id); // Root is local to itself.
    else
        bind_lcl = get_bind_global(parent_id).fast_inverse() * get_bind_global(bone_id);

    return bind_lcl;
}

// -----------------------------------------------------------------------------

tbx::Transfo Maya_skeleton::get_joint_transfo(tbx::bone::Id bone_id) const
{
    mayaAssert(bone_id > -1 && bone_id < _bones.size());
    MDagPath path = this->get_dag_path( bone_id );
    return world_transfo(path);
}

// -----------------------------------------------------------------------------

MDagPath Maya_skeleton::get_dag_path(tbx::bone::Id bone_id) const
{
    mayaAssert(bone_id > -1 && bone_id < _bones.size());
    mayaAssert(_bones[bone_id].id() > -1);
    return _dag_paths[bone_id];
}

// -----------------------------------------------------------------------------

tbx::bone::Id Maya_skeleton::to_bone_id(MDagPath path) const
{
    return tbx::find( _dag_paths, path );
    /*
         * Alternatively:
        MStatus status;
        unsigned lidx = skin_cluster.indexForInfluenceObject(path, &status);
        mayaCheck(status);
        Not sure which one is faster.
        */
}

// -----------------------------------------------------------------------------

Transfo Maya_skeleton::get_joint_transfo(const MDagPath& path) const
{
    return world_transfo(path);
}

// -----------------------------------------------------------------------------

tbx::Bone Maya_skeleton::make_bone(const MDagPath& joint_path,
                                   tbx::bone::Id bone_id) const
{
    /*
     * Note: we compute the length and direction of bones using parent and
     * children joints. (regardless if they have an influence or not)
    */

    MStatus status = MStatus::kSuccess;
    Transfo tr_start = get_joint_transfo(joint_path);

    Point3 start = Point3( tr_start.get_translation() );
    Point3 end   = start + tr_start.x().normalized();

    unsigned nb_children = joint_path.childCount(&status);
    mayaCheck(status);

    // By default we assume the joint is not a leaf or a root joint
    tbx::bone::Role role = tbx::bone::Role::eINTERNAL;

    // If there is a child joint we can enhance the end point of the bone.
    if( nb_children > 0 )
    {
        Point3 avg(0.0f);
        for(unsigned i = 0; i < nb_children; ++i)
        {
            MObject child = joint_path.child(i, &status);
            mayaCheck(status);
            if( child.hasFn(MFn::kJoint) )
            {
                MDagPath child_path = get_MDagPath( child );
                avg += Point3( get_joint_transfo(child_path).get_translation() );
            }
        }
        end = avg / (float)nb_children;

    } else { // no children well its a leaf
        role = tbx::bone::Role::eLEAF;
    }

    MFnDagNode dag_node( joint_path );

    unsigned nb_parents = dag_node.parentCount( &status );
    mayaCheck(status);
    if( nb_parents > 0) {
        MObject parent = dag_node.parent(0, &status);
        mayaCheck(status);
        if( !parent.hasFn(MFn::kJoint) ) { // no parent of type kJoint -> root
            role = tbx::bone::Role::eROOT;
        }
    } else { // no parent at all -> root
        role = tbx::bone::Role::eROOT;
    }

    return tbx::Bone(start, end, bone_id, role);
}

// -----------------------------------------------------------------------------

void Maya_skeleton::init(int size)
{
    clear();
    _parents.resize( size, -1 );
    _sons.resize( size );
    _bones.resize(size);
    _dag_paths.resize(size);
    _bind_global.resize(size);
    _initial_pose.resize(size);
}

// -----------------------------------------------------------------------------

void Maya_skeleton::clear()
{
    _parents.clear();
    _sons.clear();
    _bones.clear();
    _dag_paths.clear();
    _bind_global.clear();
    _initial_pose.clear();
    _automatic_reference = false;
}

// -----------------------------------------------------------------------------

static int max_influence_obj_index(const MDagPathArray& influence_objs,
                                   const MFnSkinCluster& skin_cluster)
{
    MStatus status;
    int max_idx = 0;
    for(int i = 0; i < (int)influence_objs.length(); ++i)
    {
        const MDagPath& path = influence_objs[i];
        mayaCheck(status);
        unsigned idx = skin_cluster.indexForInfluenceObject( path, &status);
        mayaCheck(status);
        if((int)idx > max_idx)
            max_idx = idx;
    }
    return max_idx;
}

// -----------------------------------------------------------------------------

MTransformationMatrix Maya_skeleton::get_initial_pose(tbx::bone::Id bone_id) const
{
    if (_automatic_reference)
        throw std::runtime_error("SBR: automatic reference has no authored Maya joint channels to restore");
    mayaAssert(bone_id > -1 && bone_id < _bones.size());
    mayaAssert(_bones[bone_id].id() > -1);
    return _initial_pose[bone_id];
}

// -----------------------------------------------------------------------------

void Maya_skeleton::load(MObject skin_cluster_node)
{
    clear();
    _src_skin_cluster = skin_cluster_node;

    MStatus status = MStatus::kSuccess;
    MFnSkinCluster skin_cluster(skin_cluster_node, &status);
    mayaCheck(status);

    MDagPathArray influence_objs;
    skin_cluster.influenceObjects(influence_objs, &status);
    mayaCheck(status);

    // Search maximum logical index in influence_objs:
    int max_idx = max_influence_obj_index(influence_objs, skin_cluster);

    int nb_bones = max_idx+1;
    init( nb_bones );

    for(int i = 0; i < (int)influence_objs.length(); ++i)
    {
        const MDagPath& path = influence_objs[i];
        mayaCheck(status);
        unsigned idx = skin_cluster.indexForInfluenceObject( path, &status);
        mayaCheck(status);
        // ------
        _dag_paths[idx] = path;
        _bones[idx] = make_bone( path, idx);
        _bind_global[idx] = get_joint_transfo(path);
        _initial_pose[idx] = get_MTransformationMatrix( get_MObject(path) );
        // ------
    }

    // Build bone geometry:
    for(int i = 0; i < (int)influence_objs.length(); ++i)
    {
        const MDagPath& path = influence_objs[i];
        mayaCheck(status);
        unsigned idx = skin_cluster.indexForInfluenceObject( path, &status);
        mayaCheck(status);

    }

    _parents.clear();
    _parents.resize( nb_bones, -1);
    for(const tbx::Bone& bone : *this)
    {
        tbx::bone::Id id = bone.id();
        _parents[id] = compute_parent  (id);
        _sons[id]    = compute_children(id);
    }

    //skin_weights::get_all_through_mfnskincluster(_src_skin_cluster, _weights);
    skin_weights::get_all_through_mplug(_src_skin_cluster, _weights);
}

// -----------------------------------------------------------------------------
// Automatic reference skeleton. Use only DAG relationships and supplied matrices;
// all geometric and kinematic information is computed in bind space.
void Maya_skeleton::load_bind_reference(MObject skin_cluster_node,
                                         const std::map<unsigned, MMatrix>& bind_world)
{
    auto require = [](const MStatus& s) {
        if (s != MS::kSuccess) throw std::runtime_error(s.errorString().asChar());
    };
    MStatus status;
    MFnSkinCluster skin(skin_cluster_node, &status); require(status);
    MDagPathArray paths;
    skin.influenceObjects(paths, &status); require(status);
    if (!paths.length() || paths.length() != bind_world.size() ||
        bind_world.rbegin()->first >= static_cast<unsigned>((std::numeric_limits<int>::max)()))
        throw std::runtime_error("SBR: invalid automatic reference influence layout");

    init(static_cast<int>(bind_world.rbegin()->first + 1));
    _src_skin_cluster = skin_cluster_node;
    _automatic_reference = true;
    std::map<unsigned, MDagPath> active_paths;
    for (unsigned i = 0; i < paths.length(); ++i) {
        const unsigned index = skin.indexForInfluenceObject(paths[i], &status); require(status);
        const auto matrix = bind_world.find(index);
        if (matrix == bind_world.end() || !active_paths.emplace(index, paths[i]).second)
            throw std::runtime_error("SBR: missing or duplicate logical bind matrix");
        _dag_paths[index] = paths[i];
        _bind_global[index] = to_transfo(matrix->second); // Maya row-vector -> toolbox column-vector
    }

    // Collapse non-influencing joints/groups into the nearest influencing
    // ancestor. No live transform of an omitted joint is needed: the relative
    // reference transform is derived from the two stored world bind matrices.
    for (const auto& item : active_paths) {
        const auto index = item.first;
        MDagPath ancestor = item.second;
        while (ancestor.length() > 1) {
            require(ancestor.pop());
            int id = -1;
            for (const auto& candidate : active_paths) {
                if (ancestor == candidate.second) { id = static_cast<int>(candidate.first); break; }
            }
            if (id >= 0) {
                _parents[index] = id;
                _sons[id].push_back(static_cast<int>(index));
                break;
            }
        }
    }
    for (const auto& item : active_paths) {
        const unsigned index = item.first;
        const auto& matrix = _bind_global[index];
        Point3 start(matrix.get_translation());
        Vec3 axis = matrix.x();
        // The bind matrix has already been validated; avoid zero-length bones
        // even for coincident joints or symmetric child positions.
        if (!(axis.norm() > 1e-8f)) axis = Vec3::unit_x();
        Point3 end = start + axis.normalized();
        if (!_sons[index].empty()) {
            Point3 avg(0.0f);
            for (auto child : _sons[index]) avg += Point3(_bind_global[child].get_translation());
            avg = avg / static_cast<float>(_sons[index].size());
            if ((avg - start).norm() > 1e-8f) end = avg;
        }
        const auto role = _parents[index] < 0 ? bone::Role::eROOT :
            (_sons[index].empty() ? bone::Role::eLEAF : bone::Role::eINTERNAL);
        _bones[index] = tbx::Bone(start, end, static_cast<int>(index), role);
    }
    skin_weights::get_all_through_mplug(_src_skin_cluster, _weights);
    // Don't allow stale/non-influence IDs to index sparse holes in the solver.
    for (const auto& row : _weights)
        for (const auto& value : row)
            if (value.first < 0 || !active_paths.count(static_cast<unsigned>(value.first)))
                throw std::runtime_error("SBR: weight references a missing influence");
}

}// END tbx_maya Namespace =====================================================

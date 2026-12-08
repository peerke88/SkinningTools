#ifndef NODE_SBR_CACHE_HPP
#define NODE_SBR_CACHE_HPP

#include <memory>
#include <vector>
#include <map>
#include <unordered_set>
#include "toolbox_maths/skel/bone_type.hpp"
#include "toolbox_stl/memory.hpp"
#include <maya/MPxNode.h>
#include <maya/MNodeMessage.h>
#include <maya/MObjectHandle.h>
#include <maya/MDagPath.h>
#include <maya/MObject.h>
#include <maya/MString.h>
#include <maya/MTypeId.h>
#include "toolbox_maya/utils/sub_mesh.hpp"
#include "operations/sparse_smoothing.hpp"

namespace tbx_maya {
struct Maya_skeleton;
struct Maya_mesh;
}
namespace skin_brush {
class Rig;
struct User_data;
class BrushCacheRegistry;
namespace bind_reference { struct Matrices; }

// Phase 01: this historical C++ type name is kept for solver source compatibility.
// It is NOT an MPxNode. The registry owns this memory; no scene objects are created.
class Node_swe_cache {
public:
    using Lease = std::shared_ptr<Node_swe_cache>;
    ~Node_swe_cache();
    Node_swe_cache(const Node_swe_cache&) = delete;
    Node_swe_cache& operator=(const Node_swe_cache&) = delete;

    static MStatus initialize_registry();
    static MStatus shutdown_registry();
    static unsigned clear_all();
    static unsigned cache_count();
    static void mark_weights_dirty(MObject skin_cluster);
    static Lease acquire(MObject skin_cluster);
    // Non-mutating lookup remains available to undo/diagnostic callers.
    // Brush activation and invocation use ensure_reference() for lazy rebuilds.
    static Lease ensure_reference(MObject skin_cluster);
    static Node_swe_cache* build_cache(MObject skin_cluster); // legacy manual capture
    static Node_swe_cache* build_automatic(MObject skin_cluster);
    bool automatic_reference() const { return _automatic_reference; }
    static void destroy_from_skin_cluster(MObject skin_cluster);
    static bool find_valid_cache(MObject skin_cluster, Node_swe_cache*& cache);
    static bool has_cache(MObject skin_cluster) { return bool(acquire(skin_cluster)); }

    void update();
    // Expected local writes are synchronized from actual Maya readback. Unknown
    // or out-of-region edits still mark the full cache dirty.
    void begin_local_write(const std::vector<int>& vertices);
    void end_local_write(bool success) noexcept;
    void reset_solver_data();
    sparse_smoothing::Workspace& smooth_workspace() { return _smooth_workspace; }
    bool validate_target() const;
    bool _cache_skin_weights_dirty;
    void invalidate_reference() { _reference_invalid = true; }
    bool is_init() const { return _is_init && !_reference_invalid; }
    MObject find_skin_cluster() const;
    MObject find_output_mesh() const;
    const tbx_maya::Sub_mesh& whole_mesh() const;
    tbx_maya::Maya_skeleton* get_skeleton() const;
    tbx_maya::Maya_mesh* get_mesh() const;
    Rig* get_rig() const;
    User_data* get_user_data() const;

private:
    friend class BrushCacheRegistry;
    Node_swe_cache();
    void initialize_cache(MObject skin_cluster, bool automatic);
    bool valid() const;
    bool depends_on(const MObject& node) const;
    void add_callbacks(MObject skin_cluster, MObject mesh);
    void remove_callbacks() noexcept;
    void attribute_changed(MNodeMessage::AttributeMessage msg, MPlug& plug);
    void source_changed(MNodeMessage::AttributeMessage msg, MPlug& plug);

    MObjectHandle _skin;
    MObjectHandle _shape;
    MObjectHandle _reference_source;
    bool _has_reference_source = false;
    bool _automatic_reference = false;
    unsigned _geometry_index = 0;
    std::unique_ptr<bind_reference::Matrices> _reference_matrices;
    std::map<unsigned, MObjectHandle> _influences;
    std::map<unsigned, std::vector<MObjectHandle>> _influence_ancestry;
    std::unique_ptr<tbx_maya::Maya_skeleton> _maya_skeleton;
    std::unique_ptr<tbx_maya::Maya_mesh> _maya_mesh;
    std::unique_ptr<Rig> _rig;
    std::unique_ptr<User_data> _user_data;
    sparse_smoothing::Workspace _smooth_workspace;
    tbx_maya::Sub_mesh _mesh_it;
    bool _is_init;
    bool _reference_invalid;
    std::vector<MCallbackId> _callbacks;
    bool _local_write_active = false;
    std::unordered_set<int> _local_write_vertices;
};

// Compatibility shell for scenes saved by older SkinningTools versions.
// Same node name, ID, and message attribute; intentionally stores no brush data.
// New brush commands NEVER instantiate it. Explicit migration is separate.
class Legacy_swe_cache_node : public MPxNode {
public:
    static MString _s_name;
    static MTypeId _s_id;
    static MPxNode::Type _s_type;
    static void* creator();
    static MStatus initialize();
private:
    static MObject _s_link;
};
}
#endif // NODE_SBR_CACHE_HPP

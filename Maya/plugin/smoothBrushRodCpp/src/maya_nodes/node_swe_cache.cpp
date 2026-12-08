#include "maya_nodes/node_swe_cache.hpp"
#include "sbr_profile.hpp"
#include "toolbox_maya/data/maya_bind_reference.hpp"

#include <algorithm>
#include <string>
#include <stdexcept>
#include <maya/MFnMesh.h>
#include <maya/MMessage.h>
#include <maya/MDGMessage.h>
#include <maya/MSceneMessage.h>
#include <maya/MPolyMessage.h>
#include <maya/MFnMessageAttribute.h>
#include <maya/MPlug.h>
#include <maya/MFileObject.h>
#include <maya/MFnSkinCluster.h>
#include <maya/MDagPathArray.h>
#include <maya/MGlobal.h>
#include <toolbox_maya/utils/maya_error.hpp>
#include <toolbox_maya/utils/maya_utils.hpp>
#include <toolbox_maya/utils/maya_dag_nodes.hpp>
#include <toolbox_maya/utils/maya_dependency_nodes.hpp>
#include <toolbox_maya/utils/find_node.hpp>
#include <toolbox_maya/data/maya_skeleton.hpp>
#include <toolbox_maya/data/maya_mesh.hpp>
#include <toolbox_maya/data/maya_skin_weights.hpp>
#include <toolbox_mesh/mesh_utils.hpp>
#include "data/rig.hpp"
#include "data/user_data.hpp"
#include "sbr_utils.hpp"

namespace skin_brush {
using namespace tbx_maya;

namespace {
bool live(const MObjectHandle& h) { return h.isAlive() && h.isValid(); }
// The toolbox mayaCheck macro does not check status in Release builds.
void require(const MStatus& status) {
    if (status != MS::kSuccess) throw std::runtime_error(status.errorString().asChar());
}
std::vector<MObjectHandle> ancestry(MDagPath path) {
    std::vector<MObjectHandle> result;
    for (;;) {
        result.emplace_back(path.node());
        if (path.length() <= 1) break;
        require(path.pop());
    }
    return result;
}
bool same_ancestry(const std::vector<MObjectHandle>& a, const std::vector<MObjectHandle>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (!live(a[i]) || !live(b[i]) || !(a[i] == b[i])) return false;
    return true;
}
// Callback IDs that Maya has already retired (for example on node destruction)
// may fail removal. Never throw from a destructor or an API callback.
void remove_ids(std::vector<MCallbackId>& ids) noexcept {
    for (auto id : ids) MMessage::removeCallback(id);
    ids.clear();
}
}

// The registry is main-thread only, like the existing MPxCommand brush.
// A short-lived lease protects an in-flight command. Undo records do not own it.
// Retain per-mesh references until explicit clear or invalidation. Automatic
// references are rebuilt lazily; manual captures remain explicit overrides.
class BrushCacheRegistry {
public:
    static BrushCacheRegistry& instance() { static BrushCacheRegistry value; return value; }
    using Lease = Node_swe_cache::Lease;

    MStatus start() {
        if (!_scene_ids.empty()) return MS::kSuccess;
        try {
            _scene_ids.reserve(5);
            MStatus status;
            auto add_scene = [&](MSceneMessage::Message msg) {
                auto id = MSceneMessage::addCallback(msg, scene_reset, this, &status);
                require(status);
                _scene_ids.push_back(id);
            };
            add_scene(MSceneMessage::kBeforeNew);
            add_scene(MSceneMessage::kBeforeOpen);
            add_scene(MSceneMessage::kBeforeRemoveReference);
            // Conservative invalidation: unload can remove dependencies across rigs.
            auto id = MSceneMessage::addReferenceCallback(
                MSceneMessage::kBeforeUnloadReference, reference_reset, this, &status);
            require(status);
            _scene_ids.push_back(id);
            id = MDGMessage::addNodeRemovedCallback(node_removed, "dependNode", this, &status);
            require(status);
            _scene_ids.push_back(id);
            return MS::kSuccess;
        } catch (const std::exception&) {
            remove_ids(_scene_ids);
            return MS::kFailure;
        }
    }
    MStatus stop() {
        clear();
        // Global scene callbacks should still be registered until shutdown.
        // Keep failed IDs so an unload can be refused/retried rather than
        // unloading code that Maya might still call.
        std::vector<MCallbackId> failed;
        for (auto id : _scene_ids) if (MMessage::removeCallback(id) != MS::kSuccess) failed.push_back(id);
        _scene_ids.swap(failed);
        return _scene_ids.empty() ? MS::kSuccess : MS::kFailure;
    }
    unsigned clear() {
        auto count = static_cast<unsigned>(_entries.size());
        for (const auto& cache : _entries) cache->invalidate_reference();
        _entries.clear();
        return count;
    }
    void prune() {
        _entries.erase(std::remove_if(_entries.begin(), _entries.end(),
            [](const Lease& cache) { return !cache->valid(); }), _entries.end());
    }
    unsigned count() { prune(); return static_cast<unsigned>(_entries.size()); }
    void mark_dirty(MObject skin) {
        for (const auto& cache : _entries)
            if (cache->_skin == skin) cache->_cache_skin_weights_dirty = true;
    }
    Lease acquire(MObject skin) {
        profile::Stage stage("cache.lookup");
        prune();
        for (const auto& cache : _entries)
            if (cache->_skin == skin) {
                profile::add("cache_hits");
                return cache;
            }
        prune();
        profile::add("cache_misses");
        return Lease();
    }
    void remove(MObject skin) {
        for (const auto& cache : _entries)
            if (cache->_skin == skin) cache->invalidate_reference();
        prune();
    }
    Node_swe_cache* build(MObject skin, bool automatic) {
        profile::Stage stage("cache.build");
        // Build off-registry: a failed capture must not replace a valid cache.
        Lease cache(new Node_swe_cache());
        cache->initialize_cache(skin, automatic);
        if (!cache->valid()) return nullptr;
        remove(skin);
        _entries.push_back(cache);
        profile::set("runtime_cache_count", _entries.size());
        return cache.get();
    }
private:
    std::vector<Lease> _entries;
    std::vector<MCallbackId> _scene_ids;

    static void scene_reset(void* client) {
        static_cast<BrushCacheRegistry*>(client)->clear();
    }
    static void reference_reset(const MObject&, const MFileObject&, void* client) {
        scene_reset(client);
    }
    // Callback client data is the plugin-lifetime registry, not an entry that
    // may have been evicted by a scene event. No dangling entry client pointer.
public:
    static void weight_attribute_changed(MNodeMessage::AttributeMessage msg, MPlug& plug, MPlug&, void* client) {
        auto* self = static_cast<BrushCacheRegistry*>(client);
        MObject node = plug.node();
        for (const auto& cache : self->_entries) {
            if (cache->_skin == node) cache->attribute_changed(msg, plug);
            else if (cache->_has_reference_source && cache->_reference_source == node)
                cache->source_changed(msg, plug);
        }
    }
    static void topology_changed(MObject& node, void* client) {
        auto* self = static_cast<BrushCacheRegistry*>(client);
        for (const auto& cache : self->_entries)
            if (cache->_shape == node || (cache->_has_reference_source && cache->_reference_source == node))
                cache->invalidate_reference();
    }
private:
    static void node_removed(MObject& node, void* client) {
        // A DG removal callback must not modify scene contents. Invalidate and
        // release registry ownership only. The active command lease, if any,
        // survives until the command returns; no deleted node is dereferenced.
        auto* self = static_cast<BrushCacheRegistry*>(client);
        for (const auto& cache : self->_entries)
            if (cache->depends_on(node)) cache->invalidate_reference();
        self->prune();
    }
};

MStatus Node_swe_cache::initialize_registry() { return BrushCacheRegistry::instance().start(); }
MStatus Node_swe_cache::shutdown_registry() { return BrushCacheRegistry::instance().stop(); }
unsigned Node_swe_cache::clear_all() { return BrushCacheRegistry::instance().clear(); }
unsigned Node_swe_cache::cache_count() { return BrushCacheRegistry::instance().count(); }
void Node_swe_cache::mark_weights_dirty(MObject skin) { BrushCacheRegistry::instance().mark_dirty(skin); }
Node_swe_cache::Lease Node_swe_cache::acquire(MObject skin) { return BrushCacheRegistry::instance().acquire(skin); }
Node_swe_cache* Node_swe_cache::build_cache(MObject skin) { return BrushCacheRegistry::instance().build(skin, false); }
Node_swe_cache* Node_swe_cache::build_automatic(MObject skin) { return BrushCacheRegistry::instance().build(skin, true); }
Node_swe_cache::Lease Node_swe_cache::ensure_reference(MObject skin) {
    profile::Stage stage("reference.ensure");
    auto lease = acquire(skin);
    if (lease && lease->validate_target()) {
        profile::tag("reference_mode", lease->automatic_reference() ? "automatic" : "manual");
        return lease;
    }
    if (lease) {
        const bool was_manual = !lease->automatic_reference();
        lease->invalidate_reference();
        destroy_from_skin_cluster(skin);
        if (was_manual)
            MGlobal::displayWarning("SBR: manual reference became invalid; reconstructing from skinCluster data");
        lease.reset();
    }
    profile::add("reference_lazy_rebuilds");
    if (!build_automatic(skin)) return Lease();
    return acquire(skin);
}
void Node_swe_cache::destroy_from_skin_cluster(MObject skin) { BrushCacheRegistry::instance().remove(skin); }
bool Node_swe_cache::find_valid_cache(MObject skin, Node_swe_cache*& cache) {
    auto lease = acquire(skin);
    cache = lease.get(); // borrowed for existing synchronous solver utilities
    return cache != nullptr;
}

Node_swe_cache::Node_swe_cache()
    : _cache_skin_weights_dirty(false), _is_init(false), _reference_invalid(false) {}
Node_swe_cache::~Node_swe_cache() { remove_callbacks(); }

bool Node_swe_cache::valid() const {
    if (!is_init() || !live(_skin) || !live(_shape) ||
        (_has_reference_source && !live(_reference_source))) return false;
    for (const auto& influence : _influences) if (!live(influence.second)) return false;
    return true;
}
bool Node_swe_cache::depends_on(const MObject& node) const {
    if (_skin == node || _shape == node || (_has_reference_source && _reference_source == node)) return true;
    for (const auto& influence : _influences) if (influence.second == node) return true;
    return false;
}
MObject Node_swe_cache::find_skin_cluster() const {
    return live(_skin) ? _skin.object() : MObject::kNullObj;
}
MObject Node_swe_cache::find_output_mesh() const {
    return live(_shape) ? _shape.object() : MObject::kNullObj;
}

void Node_swe_cache::initialize_cache(MObject skin_cluster, bool automatic) {
    MObject out_mesh_shape;
    if (!resolve_skin_output(skin_cluster, out_mesh_shape, &_geometry_index))
        throw std::runtime_error("SBR: skinCluster must have a single polygon mesh output");
    _skin = MObjectHandle(skin_cluster);
    _shape = MObjectHandle(out_mesh_shape);
    _automatic_reference = automatic;
    profile::tag("reference_mode", automatic ? "automatic" : "manual");
    if (automatic) {
        // Read bind matrices and the evaluated input mesh, not the deformed shape.
        // All snapshots are independent of Maya's current joint transformations.
        _reference_matrices.reset(new bind_reference::Matrices(bind_reference::read_matrices(skin_cluster)));
        auto reference = bind_reference::read_geometry(skin_cluster, out_mesh_shape, _geometry_index);
        _reference_source = reference.direct_mesh_source;
        _has_reference_source = live(_reference_source);
        {
            profile::Stage stage("cache.geometry");
            _maya_mesh.reset(new Maya_mesh());
            _maya_mesh->load_bind_reference(reference.data, _reference_matrices->geometry);
        }
        {
            profile::Stage stage("cache.skeleton");
            _maya_skeleton.reset(new Maya_skeleton());
            _maya_skeleton->load_bind_reference(skin_cluster, _reference_matrices->bind_world);
        }
    } else {
        {
            profile::Stage stage("cache.skeleton");
            _maya_skeleton.reset(new Maya_skeleton(skin_cluster));
        }
        {
            profile::Stage stage("cache.geometry");
            // Legacy/manual reference capture intentionally samples the visible pose.
            _maya_mesh.reset(new Maya_mesh(out_mesh_shape, tbx_maya::world_mmatrix(out_mesh_shape)));
        }
    }
    {
        profile::Stage stage("cache.rig");
        _rig.reset(new Rig(*_maya_mesh, *_maya_skeleton));
    }
    _user_data.reset(new User_data());
    _mesh_it.set(_maya_mesh->nb_vertices());
    profile::set("mesh_vertices", _maya_mesh->nb_vertices());
    profile::set("influence_slots", _maya_skeleton->get_max_size_bones());
    MStatus status;
    MFnSkinCluster fn(skin_cluster, &status);
    require(status);
    MDagPathArray influences;
    fn.influenceObjects(influences, &status);
    require(status);
    for (unsigned i = 0; i < influences.length(); ++i) {
        const unsigned index = fn.indexForInfluenceObject(influences[i], &status); require(status);
        _influences.emplace(index, MObjectHandle(influences[i].node()));
        _influence_ancestry.emplace(index, ancestry(influences[i]));
    }
    if (_maya_skeleton->_weights.size() != _maya_mesh->nb_vertices())
        throw std::runtime_error("SBR: reference mesh and skin weight dimensions differ");
    add_callbacks(skin_cluster, out_mesh_shape);
    _is_init = true;
}

void Node_swe_cache::add_callbacks(MObject skin, MObject mesh) {
    _callbacks.reserve(_has_reference_source ? 4 : 2);
    MStatus status;
    auto* registry = &BrushCacheRegistry::instance();
    auto id = MNodeMessage::addAttributeChangedCallback(skin, BrushCacheRegistry::weight_attribute_changed, registry, &status);
    require(status);
    _callbacks.push_back(id);
    id = MPolyMessage::addPolyTopologyChangedCallback(mesh, BrushCacheRegistry::topology_changed, registry, &status);
    require(status);
    _callbacks.push_back(id);
    if (_has_reference_source && !(_reference_source == mesh)) {
        MObject source = _reference_source.object();
        id = MNodeMessage::addAttributeChangedCallback(source, BrushCacheRegistry::weight_attribute_changed, registry, &status);
        require(status); _callbacks.push_back(id);
        id = MPolyMessage::addPolyTopologyChangedCallback(source, BrushCacheRegistry::topology_changed, registry, &status);
        require(status); _callbacks.push_back(id);
    }
}
void Node_swe_cache::remove_callbacks() noexcept { remove_ids(_callbacks); }
void Node_swe_cache::attribute_changed(MNodeMessage::AttributeMessage msg, MPlug& plug) {
    try {
        const unsigned flags = static_cast<unsigned>(msg);
        const unsigned changes = MNodeMessage::kAttributeSet | MNodeMessage::kAttributeArrayAdded |
            MNodeMessage::kAttributeArrayRemoved | MNodeMessage::kConnectionMade | MNodeMessage::kConnectionBroken;
        if (!(flags & changes)) return;
        // The attribute path starts after the node name, which may contain namespaces.
        // This works for weightList[i].weights[j] including sparse logical indices.
        MStatus status;
        const MString plug_name = plug.name(&status); require(status);
        const std::string full(plug_name.asChar());
        const auto start = full.find('.');
        if (start == std::string::npos) return;
        const auto end = full.find_first_of("[.", start + 1);
        const auto name = full.substr(start + 1, end == std::string::npos ? end : end - start - 1);
        if (name == "weightList" || name == "wl") {
            // Only suppress exact, expected vertex callbacks while a transaction
            // owns those rows. Ambiguous notifications are conservative.
            bool expected = false;
            if (_local_write_active && end != std::string::npos && full[end] == '[') {
                const auto close = full.find(']', end + 1);
                if (close != std::string::npos && close > end + 1) {
                    const auto index = full.substr(end + 1, close - end - 1);
                    if (index.find_first_not_of("0123456789") == std::string::npos)
                        expected = _local_write_vertices.count(std::stoi(index)) != 0;
                }
            }
            if (!expected) _cache_skin_weights_dirty = true;
        }
        else if (name == "bindPreMatrix" || name == "pm" || name == "geomMatrix" || name == "gm") invalidate_reference();
        else if ((name == "matrix" || name == "ma" || name == "input" || name == "ip" ||
                  name == "outputGeometry" || name == "og") &&
                 (flags & (MNodeMessage::kConnectionMade | MNodeMessage::kConnectionBroken |
                           MNodeMessage::kAttributeArrayAdded | MNodeMessage::kAttributeArrayRemoved)))
            invalidate_reference();
        // Current joint matrix evaluation and pose changes are NOT invalidations.
    } catch (...) { invalidate_reference(); }
}

void Node_swe_cache::source_changed(MNodeMessage::AttributeMessage msg, MPlug& plug) {
    try {
        const unsigned flags = static_cast<unsigned>(msg);
        const unsigned changes = MNodeMessage::kAttributeSet | MNodeMessage::kAttributeArrayAdded |
            MNodeMessage::kAttributeArrayRemoved | MNodeMessage::kConnectionMade | MNodeMessage::kConnectionBroken;
        if (!(flags & changes)) return;
        MStatus status;
        const std::string full(plug.name(&status).asChar()); require(status);
        const auto start = full.find('.');
        if (start == std::string::npos) return;
        const auto end = full.find_first_of("[.", start + 1);
        const auto name = full.substr(start + 1, end == std::string::npos ? end : end - start - 1);
        if (name == "pnts" || name == "pt" || name == "controlPoints" || name == "vrts" ||
            name == "inMesh" || name == "i" || name == "outMesh" || name == "o")
            invalidate_reference();
    } catch (...) { invalidate_reference(); }
}

const Sub_mesh& Node_swe_cache::whole_mesh() const { if (!_is_init) throw std::runtime_error("SBR: uninitialized cache"); return _mesh_it; }
Maya_skeleton* Node_swe_cache::get_skeleton() const { if (!_is_init) throw std::runtime_error("SBR: uninitialized cache"); return _maya_skeleton.get(); }
Rig* Node_swe_cache::get_rig() const { if (!_is_init) throw std::runtime_error("SBR: uninitialized cache"); return _rig.get(); }
Maya_mesh* Node_swe_cache::get_mesh() const { if (!_is_init) throw std::runtime_error("SBR: uninitialized cache"); return _maya_mesh.get(); }
User_data* Node_swe_cache::get_user_data() const { if (!_is_init) throw std::runtime_error("SBR: uninitialized cache"); return _user_data.get(); }
bool Node_swe_cache::validate_target() const {
    // Check once before the brush indexes reference adjacency. Registry lookup
    // itself remains direct; no message connection or DAG traversal per lookup.
    profile::Stage stage("cache.validate_target");
    if (!valid()) return false;
    MObject output;
    MObject skin = _skin.object();
    unsigned geometry_index = 0;
    if (!resolve_skin_output(skin, output, &geometry_index) || !(_shape == output) ||
        geometry_index != _geometry_index) return false;
    MStatus status;
    MFnMesh mesh(output, &status); require(status);
    const auto count = mesh.numVertices(&status); require(status);
    if (static_cast<unsigned>(count) != _mesh_it.size()) return false;
    MFnSkinCluster fn(skin, &status); require(status);
    MDagPathArray paths;
    fn.influenceObjects(paths, &status); require(status);
    if (paths.length() != _influences.size()) return false;
    for (unsigned i = 0; i < paths.length(); ++i) {
        const unsigned index = fn.indexForInfluenceObject(paths[i], &status); require(status);
        auto found = _influences.find(index);
        if (found == _influences.end() || !(found->second == paths[i].node())) return false;
        const auto cached = _influence_ancestry.find(index);
        if (cached == _influence_ancestry.end() || !same_ancestry(cached->second, ancestry(paths[i]))) return false;
    }
    // Connected bind/geometry matrices can change without kAttributeSet on
    // the skinCluster. Check their values at the point of use, but do not read
    // static bind arrays or animated mesh input points on every brush callback.
    if (_automatic_reference && _reference_matrices && _reference_matrices->driven &&
        !bind_reference::same_matrices(*_reference_matrices, bind_reference::read_matrices(skin)))
        return false;
    return true;
}
void Node_swe_cache::update() {
    profile::Stage stage("cache.update");
    if (!valid()) throw std::runtime_error("SBR: reference invalidated; retry the stroke to rebuild");
    // Maya_mesh builds the complete topology at reference construction.
    // Topology callbacks invalidate the reference; weight changes do not.
    if (!_cache_skin_weights_dirty) return;
    profile::add("cache_full_weight_refreshes");
    skin_weights::get_all_through_mplug(find_skin_cluster(), _maya_skeleton->_weights);
    _cache_skin_weights_dirty = false;
}

void Node_swe_cache::begin_local_write(const std::vector<int>& vertices) {
    if (_local_write_active) throw std::runtime_error("SBR: nested weight transaction");
    _local_write_vertices.clear();
    _local_write_vertices.insert(vertices.begin(), vertices.end());
    _local_write_active = true;
}
void Node_swe_cache::end_local_write(bool success) noexcept {
    _local_write_active = false;
    _local_write_vertices.clear();
    if (!success) _cache_skin_weights_dirty = true;
}
void Node_swe_cache::reset_solver_data() {
    _user_data.reset(new User_data());
    // Called when the Volume radius changes. Cotangent stencils still refer
    // to the same reference mesh; only the mixed-link coefficients are stale.
    _smooth_workspace.coefficients.invalidate(3u);
}

MString Legacy_swe_cache_node::_s_name("SBR_cacheNode");
MTypeId Legacy_swe_cache_node::_s_id(0x00131770);
MPxNode::Type Legacy_swe_cache_node::_s_type(MPxNode::kDependNode);
MObject Legacy_swe_cache_node::_s_link;
void* Legacy_swe_cache_node::creator() { return new Legacy_swe_cache_node(); }
MStatus Legacy_swe_cache_node::initialize() {
    MStatus status;
    MFnMessageAttribute msg;
    _s_link = msg.create("link", "lnk", &status);
    if (!status) return status;
    status = msg.setArray(true); if (!status) return status;
    status = msg.setIndexMatters(false); if (!status) return status;
    return addAttribute(_s_link);
}
} // namespace skin_brush

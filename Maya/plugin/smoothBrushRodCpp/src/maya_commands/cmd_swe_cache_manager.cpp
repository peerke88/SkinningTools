#include "maya_commands/cmd_swe_cache_manager.hpp"
#include "sbr_profile.hpp"
#include "sbr_parallel.hpp"

// -----------------------------------------------------------------------------

#include <maya/MSyntax.h>
#include <maya/MArgParser.h>
#include <maya/MDoubleArray.h>
#include <toolbox_maya/data/maya_mesh.hpp>
#include <toolbox_maya/data/maya_skeleton.hpp>

#include "sbr_utils.hpp"
#include <toolbox_stl/vector.hpp>
#include "toolbox_maya/utils/type_conversion.hpp"
#include <toolbox_maya/utils/maya_dependency_nodes.hpp>
#include <toolbox_maya/utils/maya_dag_nodes.hpp>
#include <toolbox_maya/data/maya_skeleton_utils.hpp>

#include "maya_nodes/node_swe_cache.hpp"
// =============================================================================
namespace skin_brush {
// =============================================================================

char Cmd_swe_cache_manager::_s_name[] = "SBR_cache_manager";

// -----------------------------------------------------------------------------
// -----------------------------------------------------------------------------

MStatus Cmd_swe_cache_manager::doIt(const MArgList& args)
{

    MString raw_command = MString(_s_name) + " " + to_str(args);
    try {
        MStatus status;
        MSyntax syntax;

        syntax.addFlag("-fca", "-findCache", MSyntax::kString /*skin cluster*/);
        syntax.addFlag("-gtb", "-goToBindPose", MSyntax::kString /*skin cluster*/);
        syntax.addFlag("-rvc", "-removeCache", MSyntax::kString /*skin cluster*/);
        syntax.addFlag("-lkc", "-lockCache", MSyntax::kString /*skin cluster*/, MSyntax::kBoolean);
        syntax.addFlag("-cca", "-clearCaches");
        syntax.addFlag("-nca", "-cacheCount");

        // Force rebuilding the cache (with the current skeleton pose)
        syntax.addFlag("-bca", "-buildCache", MSyntax::kString /*skin cluster*/);
        syntax.addFlag("-crf", "-captureReference", MSyntax::kString);
        syntax.addFlag("-bar", "-buildAutomatic", MSyntax::kString);
        syntax.addFlag("-erf", "-ensureReference", MSyntax::kString);
        syntax.addFlag("-rmd", "-referenceMode", MSyntax::kString);
        syntax.addFlag("-rpt", "-referencePoint", MSyntax::kString, MSyntax::kLong);
        syntax.addFlag("-rmt", "-referenceMatrix", MSyntax::kString, MSyntax::kLong);
        syntax.addFlag("-rpa", "-referenceParent", MSyntax::kString, MSyntax::kLong);
        syntax.addFlag("-prf", "-profile", MSyntax::kBoolean);
        syntax.addFlag("-prp", "-profilePath", MSyntax::kString);
        syntax.addFlag("-prs", "-profileSeed", MSyntax::kLong);
        syntax.addFlag("-pth", "-parallelThreads", MSyntax::kLong);
        syntax.addFlag("-pqt", "-parallelThreadSetting");
        syntax.addFlag("-pwc", "-parallelWorkerCount");
        syntax.addFlag("-psw", "-stopParallelWorkers");
        syntax.addFlag("-rli", "-releaseInfo");

        //syntax.setObjectType(MSyntax::kStringObjects);
        MArgParser parser(syntax, args, &status);
        if (!status) {
            MGlobal::displayError("Incorrect command argument! Please check flags and argument are valid: ");
            MGlobal::displayError(raw_command);
            return MS::kFailure;
        }

        //-*---------

        // Read-only identity check; reject stale installed binaries before tests.
        if (parser.isFlagSet("-releaseInfo")) {
            setResult(MString("SBR-phase08-rc1"));
            return MS::kSuccess;
        }
        if (parser.isFlagSet("-parallelThreads")) {
            int count=-1;
            if (!parser.getFlagArgument("-parallelThreads",0,count) || count<0 || count>static_cast<int>(parallel::max_lanes)) {
                MGlobal::displayError("SBR: parallelThreads must be 0 (automatic) or 1 through 8");
                return MS::kFailure;
            }
            // Release idle threads when explicitly decreasing the limit. They
            // will be recreated lazily only if the next dispatch needs them.
            if (count>0 && parallel::pool().worker_count()>=static_cast<unsigned>(count)) parallel::shutdown();
            parallel::configure(static_cast<unsigned>(count));
            setResult(count);
            return MS::kSuccess;
        }
        if (parser.isFlagSet("-parallelThreadSetting")) {
            setResult(static_cast<int>(parallel::requested())); return MS::kSuccess;
        }
        if (parser.isFlagSet("-parallelWorkerCount")) {
            setResult(static_cast<int>(parallel::pool().worker_count())); return MS::kSuccess;
        }
        if (parser.isFlagSet("-stopParallelWorkers")) {
            parallel::shutdown(); setResult(0); return MS::kSuccess;
        }
        if (parser.isFlagSet("-profile")) {
            bool enable = false;
            int seed = -1;
            MString path;
            mayaCheck(parser.getFlagArgument("-profile", 0, enable));
            if (parser.isFlagSet("-profilePath"))
                mayaCheck(parser.getFlagArgument("-profilePath", 0, path));
            if (parser.isFlagSet("-profileSeed"))
                mayaCheck(parser.getFlagArgument("-profileSeed", 0, seed));
            if (!profile::configure(enable, path.asChar(), seed)) {
                MGlobal::displayError("SBR: invalid profile path or seed, or profiling is active inside a command.");
                return MS::kFailure;
            }
            return MS::kSuccess;
        }
        profile::Session profiling("cache.manager");

        if (parser.isFlagSet("-clearCaches")) {
            profile::tag("action", "clearCaches");
            setResult(int(Node_swe_cache::clear_all()));
            profile::set("success", 1);
            return MS::kSuccess;
        }
        if (parser.isFlagSet("-cacheCount")) {
            setResult(int(Node_swe_cache::cache_count()));
            return MS::kSuccess;
        }
        if (parser.isFlagSet("-findCache")) {
            profile::tag("action", "findCache");
            MString skin_cluster_name;
            mayaCheck(parser.getFlagArgument("-findCache", 0, skin_cluster_name));
            MObject skin_cluster = get_MObject(skin_cluster_name);
            Node_swe_cache* cache_node;
            if (Node_swe_cache::find_valid_cache(skin_cluster, cache_node))
                // Retain string truthiness for legacy callers, but never return a node name.
                setResult(MString("runtime"));
            else
                setResult("");

            return MS::kSuccess;
        }

        // Read-only diagnostic queries, deliberately do not initialize a cache.
        if (parser.isFlagSet("-referenceMode")) {
            MString name;
            if (!parser.getFlagArgument("-referenceMode", 0, name)) return MS::kFailure;
            auto cache = Node_swe_cache::acquire(get_MObject(name));
            setResult(MString(cache ? (cache->automatic_reference() ? "automatic" : "manual") : ""));
            return MS::kSuccess;
        }
        const char* query = parser.isFlagSet("-referencePoint") ? "-referencePoint" :
            parser.isFlagSet("-referenceMatrix") ? "-referenceMatrix" :
            parser.isFlagSet("-referenceParent") ? "-referenceParent" : nullptr;
        if (query) {
            MString name; int index = -1;
            if (!parser.getFlagArgument(query, 0, name) || !parser.getFlagArgument(query, 1, index) || index < 0)
                return MS::kFailure;
            auto cache = Node_swe_cache::acquire(get_MObject(name));
            if (!cache || !cache->validate_target()) return MS::kFailure;
            MDoubleArray data;
            if (parser.isFlagSet("-referencePoint")) {
                if (static_cast<unsigned>(index) >= cache->whole_mesh().size()) return MS::kFailure;
                const auto p = cache->get_mesh()->vertex(index);
                data.append(double(p.x)); data.append(double(p.y)); data.append(double(p.z));
            } else {
                bool found = false;
                for (const auto& bone : *cache->get_skeleton()) if (bone.id() == index) { found = true; break; }
                if (!found) return MS::kFailure;
                if (parser.isFlagSet("-referenceParent")) {
                    setResult(int(cache->get_skeleton()->parent(index)));
                    return MS::kSuccess;
                }
                const auto transform = cache->get_skeleton()->get_bind_global(index);
                // The toolbox stores column-vector matrices. Return Maya row order.
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 4; ++c) data.append(double(transform(c, r)));
            }
            setResult(data);
            return MS::kSuccess;
        }
        if (parser.isFlagSet("-ensureReference") || parser.isFlagSet("-buildAutomatic")) {
            const bool ensure = parser.isFlagSet("-ensureReference");
            const char* flag = ensure ? "-ensureReference" : "-buildAutomatic";
            MString name;
            if (!parser.getFlagArgument(flag, 0, name)) return MS::kFailure;
            MObject skin = get_MObject(name);
            profile::tag("action", ensure ? "ensureReference" : "buildAutomatic");
            if (ensure) {
                auto cache = Node_swe_cache::ensure_reference(skin);
                if (!cache) return MS::kFailure;
                setResult(MString(cache->automatic_reference() ? "automatic" : "manual"));
            } else {
                if (!Node_swe_cache::build_automatic(skin)) return MS::kFailure;
                setResult(MString("automatic"));
            }
            profile::set("success", 1);
            return MS::kSuccess;
        }

        if (parser.isFlagSet("-goToBindPose")) {
            profile::tag("action", "goToBindPose");
            MString skin_cluster_name;
            mayaCheck(parser.getFlagArgument("-goToBindPose", 0, skin_cluster_name));
            MObject skin_cluster = get_MObject(skin_cluster_name);
            auto cache = Node_swe_cache::acquire(skin_cluster);
            if (cache && cache->validate_target()) {
                if (cache->automatic_reference()) {
                    MGlobal::displayWarning("SBR: automatic reference is virtual, not a restorable set of Maya joint channels");
                    return MS::kFailure;
                }
                restore_initial_pose(*(cache->get_skeleton()));
            }
            else {
                MGlobal::displayWarning("SBR: no valid associated runtime cache. Capture BP again.");
                return MS::kFailure;
            }

            return MS::kSuccess;
        }

        if (parser.isFlagSet("-buildCache") || parser.isFlagSet("-captureReference")) {
            profile::tag("action", "buildCache");
            MString skin_cluster_name;
            const char* flag = parser.isFlagSet("-captureReference") ? "-captureReference" : "-buildCache";
            if (!parser.getFlagArgument(flag, 0, skin_cluster_name)) return MS::kFailure;
            MObject skin_cluster = get_MObject(skin_cluster_name);

            MGlobal::displayInfo("SBR: capturing current pose as a manual reference.");
            if (!Node_swe_cache::build_cache(skin_cluster)) return MS::kFailure;
            profile::set("success", 1);

            return MS::kSuccess;
        }
        else if (parser.isFlagSet("-removeCache")) {
            profile::tag("action", "removeCache");
            MString skin_cluster_name;
            mayaCheck(parser.getFlagArgument("-removeCache", 0, skin_cluster_name));
            MObject skin_cluster = get_MObject(skin_cluster_name);
            bool cache_exists = Node_swe_cache::has_cache(skin_cluster);
            Node_swe_cache::destroy_from_skin_cluster(skin_cluster);

            setResult(int(cache_exists));
            profile::set("success", 1);
            return MS::kSuccess;
        }


    }
    catch (std::exception& e) {
        MGlobal::displayError("The command \"" + raw_command + "\" failed with the following error: ");
        MGlobal::displayError(e.what());
        MGlobal::displayError("Check input arguments or flags are valid.");
        std::cerr << e.what();
        return MS::kFailure;
    }
    return MS::kSuccess;
}

} // END Namespace =============================================================

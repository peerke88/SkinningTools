#include <maya/MFnPlugin.h>

#include <maya/MFnPluginData.h>
#include <maya/MGlobal.h>

//// -----------------------------------------------------------------------------

#include "sbr_settings.hpp"
#include "sbr_profile.hpp"
#include "sbr_parallel.hpp"
#include "maya_nodes/node_swe_cache.hpp"
#include "maya_commands/cmd_swe_brush.hpp"
#include "maya_commands/cmd_swe_cache_manager.hpp"

//// ------
#include <toolbox_stl/time_tracker.hpp>
#include "toolbox_maya/utils/maya_error.hpp"

/**
 * @file plugin.cpp
 * @brief entry point of the Maya plugin.
 *
 * <code>MStatus initializePlugin(MObject obj)</code> is the equivalent of
 * <code>void main(){ }</code> for Maya plugins
*/

using namespace skin_brush;


/// @brief first function executed by Maya when loading the plugin
#if __APPLE
extern
#endif    
MStatus initializePlugin(MObject obj)
{
    try {

        MStatus status;


        std::string plugin_name = "Skin brushes";

        g_timer = Time_tracker(g_time_tracking_on);
        g_timer.set_display_func( [](std::string msge){ MGlobal::displayInfo( MString(msge.c_str()) ); } );

        if (g_debug_mode)
            MGlobal::displayWarning("SWE: DEBUG MODE ON");

        MFnPlugin plugin(obj, "Rodolphe Vaillant", "1.0.0", "Any", &status);
        if (!status) return status;
        // Keep this registration for loading legacy scenes only.
        status = plugin.registerNode(Legacy_swe_cache_node::_s_name, Legacy_swe_cache_node::_s_id,
                                    Legacy_swe_cache_node::creator, Legacy_swe_cache_node::initialize,
                                    Legacy_swe_cache_node::_s_type);
        if (!status) return status;
        status = plugin.registerCommand(Cmd_swe_brush::_s_name, Cmd_swe_brush::creator);
        if (!status) {
            plugin.deregisterNode(Legacy_swe_cache_node::_s_id);
            return status;
        }
        status = plugin.registerCommand(Cmd_swe_cache_manager::_s_name, Cmd_swe_cache_manager::creator);
        if (!status) {
            plugin.deregisterCommand(Cmd_swe_brush::_s_name);
            plugin.deregisterNode(Legacy_swe_cache_node::_s_id);
            return status;
        }
        status = Node_swe_cache::initialize_registry();
        if (!status) {
            plugin.deregisterCommand(Cmd_swe_cache_manager::_s_name);
            plugin.deregisterCommand(Cmd_swe_brush::_s_name);
            plugin.deregisterNode(Legacy_swe_cache_node::_s_id);
            return status;
        }

    }
    catch (std::exception& e) {
        maya_print_error(e);
        return MS::kFailure;
    }
    return MS::kSuccess;
}

// -----------------------------------------------------------------------------

/// @brief last function executed by Maya when unloading the plugin
#if __APPLE
extern
#endif
MStatus uninitializePlugin(MObject obj)
{

    try {
        MFnPlugin plugin(obj);
        // Stop callbacks before deregistering anything. Never use a forced unload.
        // Synchronous jobs have finished; join idle workers before unloading code.
        parallel::shutdown();
        MStatus status = Node_swe_cache::shutdown_registry();
        if (!status) return status;
        status = plugin.deregisterCommand(Cmd_swe_cache_manager::_s_name);
        if (!status) {
            Node_swe_cache::initialize_registry();
            return status;
        }
        status = plugin.deregisterCommand(Cmd_swe_brush::_s_name);
        if (!status) {
            plugin.registerCommand(Cmd_swe_cache_manager::_s_name, Cmd_swe_cache_manager::creator);
            Node_swe_cache::initialize_registry();
            return status;
        }
        status = plugin.deregisterNode(Legacy_swe_cache_node::_s_id);
        if (!status) {
            plugin.registerCommand(Cmd_swe_brush::_s_name, Cmd_swe_brush::creator);
            plugin.registerCommand(Cmd_swe_cache_manager::_s_name, Cmd_swe_cache_manager::creator);
            Node_swe_cache::initialize_registry();
            return status;
        }
        profile::configure(false);

    }
    catch (std::exception& e) {
        maya_print_error(e);
        return MS::kFailure;
    }

    return MS::kSuccess;
}



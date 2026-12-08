cmake_minimum_required(VERSION 3.16) 

project(smooth_brush_maya LANGUAGES CXX)
option(SBR_BUILD_MAYA_PLUGIN "Build the Maya plugin" ON)
option(SBR_BUILD_NATIVE_TESTS "Build standalone regression suite" OFF)
option(SBR_EXTENDED_TESTS "Run extended parallel stress tests" OFF)
set(SBR_EIGEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/externals/include" CACHE PATH "Directory containing Eigen/Core")
set(SBR_MAYA_CXX_STANDARD "" CACHE STRING "Override Maya plugin C++ standard")
set(SBR_MAYA_INCLUDE_DIR "" CACHE PATH "Exact Maya SDK include directory")
set(SBR_MAYA_LIBRARY_DIR "" CACHE PATH "Exact Maya SDK library directory")
if(NOT SBR_BUILD_MAYA_PLUGIN AND NOT SBR_BUILD_NATIVE_TESTS)
    message(FATAL_ERROR "Enable at least one build target")
endif()
if(NOT EXISTS "${SBR_EIGEN_DIR}/Eigen/Core")
    message(FATAL_ERROR "Eigen/Core missing; merge into full repository or set SBR_EIGEN_DIR")
endif()
set(THREADS_PREFER_PTHREAD_FLAG TRUE)
find_package(Threads REQUIRED)

if(SBR_BUILD_MAYA_PLUGIN)

# this is required by osx, might be deprecated in the future
set(CMAKE_MACOSX_RPATH 1)
if(NOT DEFINED MAYA_VERSION)
    set(MAYA_VERSION 2019 CACHE STRING "Target Maya API year")
endif()
if(SBR_MAYA_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD ${SBR_MAYA_CXX_STANDARD})
elseif(MAYA_VERSION GREATER_EQUAL 2024)
    set(CMAKE_CXX_STANDARD 17)
else()
    set(CMAKE_CXX_STANDARD 11)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE TRUE)

if(POLICY CMP0072)
    # force the application to take new gl functions instead of legacy
    cmake_policy(SET CMP0072 NEW)
endif()



if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/lib/maya${MAYA_VERSION}" CACHE PATH "Plugin install prefix" FORCE)
endif()

set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} ${CMAKE_CURRENT_SOURCE_DIR})

# setup third party libs (Eigen)
include_directories(SYSTEM "${SBR_EIGEN_DIR}")

#-------------------------------------------------------------------------------
# Only production translation units; never glob build or benchmark directories.
file(GLOB_RECURSE SOURCE_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp") 

add_definitions( -DTBX_MAYA_ENABLE_USING_NAMESPACE_TBX_MAYA )
add_definitions( -DTBX_MESH_ENABLE_USING_NAMESPACE_TBX_MESH )
add_definitions( -DTBX_ENABLE_USING_NAMESPACE_TBX )
add_compile_definitions(MNoVersionString)

if(SBR_MAYA_INCLUDE_DIR OR SBR_MAYA_LIBRARY_DIR)
    if(NOT EXISTS "${SBR_MAYA_INCLUDE_DIR}/maya/MFn.h" OR NOT IS_DIRECTORY "${SBR_MAYA_LIBRARY_DIR}")
        message(FATAL_ERROR "Both explicit Maya SDK paths must be valid")
    endif()
    set(MAYA_INCLUDE_DIR "${SBR_MAYA_INCLUDE_DIR}")
    set(MAYA_LIBRARIES "")
    foreach(lib OpenMaya OpenMayaAnim Foundation OpenMayaFX OpenMayaRender OpenMayaUI)
        unset(SBR_SDK_LIB_${lib} CACHE)
        find_library(SBR_SDK_LIB_${lib} NAMES ${lib} PATHS "${SBR_MAYA_LIBRARY_DIR}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
        if(NOT SBR_SDK_LIB_${lib})
            message(FATAL_ERROR "Missing ${lib} in explicit SDK directory ${SBR_MAYA_LIBRARY_DIR}")
        endif()
        list(APPEND MAYA_LIBRARIES "${SBR_SDK_LIB_${lib}}")
    endforeach()
    unset(SBR_SDK_CLEW CACHE)
    find_library(SBR_SDK_CLEW NAMES clew PATHS "${SBR_MAYA_LIBRARY_DIR}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(SBR_SDK_CLEW)
        list(APPEND MAYA_LIBRARIES "${SBR_SDK_CLEW}")
    endif()
    find_package(OpenGL REQUIRED)
    list(APPEND MAYA_LIBRARIES ${OPENGL_LIBRARIES})
else()
    find_package(Maya REQUIRED)
endif()
# Phase 07: portable C++11 worker-pool thread support.
include_directories(${MAYA_INCLUDE_DIR})
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src)



add_library(${PROJECT_NAME} SHARED ${SOURCE_FILES})
target_link_libraries(${PROJECT_NAME} ${MAYA_LIBRARIES} Threads::Threads)
if(WIN32)
    target_compile_definitions(${PROJECT_NAME} PRIVATE NOMINMAX NT_PLUGIN)
endif()

# Preserve the original loader's exact platform file name in both SDK modes.
if(WIN32)
    set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "" SUFFIX ".mll")
    if(MSVC)
        target_link_options(${PROJECT_NAME} PRIVATE /export:initializePlugin /export:uninitializePlugin)
    endif()
elseif(APPLE)
    set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "" SUFFIX ".bundle")
    target_compile_definitions(${PROJECT_NAME} PRIVATE _DARWIN OSMac_MachO)
else()
    set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "" SUFFIX ".so")
    target_compile_definitions(${PROJECT_NAME} PRIVATE LINUX _LINUX LINUX_64)
endif()
if(MAYA_COMPILE_DEFINITIONS)
    target_compile_definitions(${PROJECT_NAME} PRIVATE ${MAYA_COMPILE_DEFINITIONS})
endif()

#-------------------------------------------------------------------------------

# Multi-config generators must install Debug into debug, never overwrite Release.
install(TARGETS ${PROJECT_NAME}
    RUNTIME DESTINATION "$<IF:$<CONFIG:Debug>,debug,release>"
    LIBRARY DESTINATION "$<IF:$<CONFIG:Debug>,debug,release>")
#-------------------------------------------------------------------------------


add_definitions(-D_BOOL -DREQUIRE_IOSTREAM -DMAYA_VERSION=${MAYA_VERSION} )


if (APPLE)
   add_definitions(-DOSMac_ -DMAC_PLUGIN)
endif()

endif() # SBR_BUILD_MAYA_PLUGIN

if(SBR_BUILD_NATIVE_TESTS)
    enable_testing()
    function(sbr_native_test name source)
        add_executable(${name} "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/${source}")
        set_target_properties(${name} PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_include_directories(${name} SYSTEM PRIVATE "${SBR_EIGEN_DIR}")
        target_link_libraries(${name} PRIVATE Threads::Threads)
        # Some native suites use assert; keep assertions enabled in Release.
        if(MSVC)
            target_compile_options(${name} PRIVATE /UNDEBUG)
        else()
            target_compile_options(${name} PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME ${name} COMMAND ${name} ${ARGN})
        set_tests_properties(${name} PROPERTIES TIMEOUT 600)
    endfunction()
    sbr_native_test(sbr_region_delta phase03/test_native.cc)
    sbr_native_test(sbr_constraints phase04/test_native.cc)
    sbr_native_test(sbr_smooth_reference phase05/test_native.cc)
    sbr_native_test(sbr_relax_reference phase06/test_native.cc)
    sbr_native_test(sbr_worker_pool phase07/test_pool.cc)
    if(SBR_EXTENDED_TESTS)
        sbr_native_test(sbr_smooth_parallel phase07/test_smooth.cc)
        sbr_native_test(sbr_relax_parallel phase07/test_relax.cc)
    else()
        sbr_native_test(sbr_smooth_parallel phase07/test_smooth.cc --quick)
        sbr_native_test(sbr_relax_parallel phase07/test_relax.cc --quick)
    endif()
endif()

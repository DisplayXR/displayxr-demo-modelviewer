# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# The in-app model browser's build pieces, shared by every leg: include()d by
# android/src/main/cpp/CMakeLists.txt (compiled into the app's library) and by
# model_common/CMakeLists.txt (the desktop `model_browser` static library).
#
# Sets:
#   MV_BROWSER_DIR           this directory
#   MV_BROWSER_SOURCES       the browser's sources, every leg (no log shim: the caller
#                            adds log_android.cpp or log_desktop.cpp)
#   MV_BROWSER_INCLUDE_DIRS  what those sources include (plus displayxr::browser,
#                            displayxr::ui, Vulkan, the OpenXR headers, json.hpp,
#                            stb_image.h and the generated grid_3d.{vert,frag}.h shader
#                            headers (model_common/shaders.cmake), which each caller
#                            already has)
# The caller links displayxr::ui (displayxr-common's common/ui: Dear ImGui, the ImGui
# HUD layer, icons, text, style and the viewer chrome) -- the pieces this browser used to
# carry as copies of the media player's. Input comes through browser_hud's own entry
# points (no ImGui platform backend).

set(MV_BROWSER_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(MV_FROM_PLAYER "${MV_BROWSER_DIR}/from_mediaplayer")

set(MV_BROWSER_SOURCES
    # Verbatim from the media player (do not edit; see README.md).
    ${MV_FROM_PLAYER}/browser/ThumbnailAtlas.cpp
    # The model viewer's own browser, and its viewer chrome (browser_hud.cpp).
    ${MV_BROWSER_DIR}/browser_hud.cpp
    ${MV_BROWSER_DIR}/desktop_places.cpp
    ${MV_BROWSER_DIR}/gltf_info.cpp
    ${MV_BROWSER_DIR}/grid_3d_renderer.cpp   # needs grid_3d.{vert,frag}.h (shaders.cmake)
    ${MV_BROWSER_DIR}/model_browser.cpp
    ${MV_BROWSER_DIR}/model_provider.cpp)

set(MV_BROWSER_INCLUDE_DIRS
    ${MV_BROWSER_DIR}                                  # browser_hud.h, model_browser.h, ...
    ${MV_FROM_PLAYER})                                 # "browser/ThumbnailAtlas.h", "Log.h", "ColorPolicy.h"

# Desktop: put the browser's Samples next to `target`'s executable: the four animated
# models in assets/, the fetched ones from the sample cache (sample.glb and
# material_grid.glb are copied by each leg already) and the committed thumbnails, in thumbs/. desktop_places.cpp lists them from there; the
# installers ship the same files (installer/).
# (Cache variables: the function runs in each leg's directory scope, not this one.)
get_filename_component(_mv_repo_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(MV_REPO_ROOT "${_mv_repo_root}" CACHE INTERNAL "")
set(MV_SAMPLE_EXTRA_MODELS Fox CesiumMan CACHE INTERNAL "")
set(MV_SAMPLE_THUMBS_DIR "${_mv_repo_root}/android/src/main/assets/thumbs" CACHE INTERNAL "")

# The samples too large for git (assets/remote_samples.json): fetched, sha256-verified,
# into the sample cache at configure time by scripts/fetch_samples.cmake, the one fetcher
# every build path uses. A warm cache configures offline. Android's Gradle runs the same
# script before its build (android/build.gradle), so its CMake does not.
if(DEFINED ENV{DXR_MV_SAMPLE_CACHE} AND NOT "$ENV{DXR_MV_SAMPLE_CACHE}" STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{DXR_MV_SAMPLE_CACHE}" _mv_sample_cache)
else()
    set(_mv_sample_cache "${_mv_repo_root}/.sample-cache")
endif()
set(MV_SAMPLE_CACHE_DIR "${_mv_sample_cache}" CACHE INTERNAL "")
set(_mv_remote_manifest "${_mv_repo_root}/assets/remote_samples.json")
file(READ "${_mv_remote_manifest}" _mv_remote_json)
string(JSON _mv_remote_n LENGTH "${_mv_remote_json}" files)
set(_mv_remote_files "")
math(EXPR _mv_remote_last "${_mv_remote_n} - 1")
foreach(_i RANGE ${_mv_remote_last})
    string(JSON _f GET "${_mv_remote_json}" files ${_i} file)
    list(APPEND _mv_remote_files "${_f}")
endforeach()
set(MV_SAMPLE_REMOTE_FILES "${_mv_remote_files}" CACHE INTERNAL "")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_mv_remote_manifest}")
if(NOT ANDROID)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -DMANIFEST=${_mv_remote_manifest} -DCACHE_DIR=${_mv_sample_cache}
                -P "${_mv_repo_root}/scripts/fetch_samples.cmake"
        RESULT_VARIABLE _mv_fetch_rc)
    if(NOT _mv_fetch_rc EQUAL 0)
        message(FATAL_ERROR "Fetching the sample models failed (see above). They are listed in "
                            "assets/remote_samples.json; scripts/fetch_samples.cmake explains the cache.")
    endif()
endif()

function(mv_copy_browser_samples target)
    foreach(_m ${MV_SAMPLE_EXTRA_MODELS})
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${MV_REPO_ROOT}/assets/${_m}.glb" "$<TARGET_FILE_DIR:${target}>/${_m}.glb"
            VERBATIM)
    endforeach()
    foreach(_f ${MV_SAMPLE_REMOTE_FILES})
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${MV_SAMPLE_CACHE_DIR}/${_f}" "$<TARGET_FILE_DIR:${target}>/${_f}"
            VERBATIM)
    endforeach()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/thumbs"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${MV_SAMPLE_THUMBS_DIR}" "$<TARGET_FILE_DIR:${target}>/thumbs"
        COMMENT "Copying the browser's sample models and thumbnails next to ${target}"
        VERBATIM)
endfunction()

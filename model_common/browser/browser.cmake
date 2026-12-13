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
#   MV_IMGUI_SOURCES         Dear ImGui at the media player's tag, Vulkan backend only
#   MV_BROWSER_INCLUDE_DIRS  what those sources include (plus displayxr::browser, Vulkan,
#                            the OpenXR headers, json.hpp, stb_image.h, vk_frame_ring.h and
#                            the generated grid_3d.{vert,frag}.h shader headers
#                            (model_common/shaders.cmake), which each caller already has)
# and generates ui_font.h. Compile with MEDIAPLAYER_WITH_IMGUI=1 and without the
# player's SDL / X11 defines: input comes through browser_hud's own entry points.

set(MV_BROWSER_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(MV_FROM_PLAYER "${MV_BROWSER_DIR}/from_mediaplayer")

include(FetchContent)
# Dear ImGui at the media player's tag, Vulkan backend only: no platform backend. Touch is
# fed through ImGuiLayer::PushPointer (Android), the mouse and keys through browser_hud's
# pointer_* / key (desktop). The browser's generic pieces (library, grid, scrolling,
# thumbnail slots) are displayxr::browser from displayxr-common; the player's drawing
# pieces (ImGui layer, icons, text, the Vulkan thumbnail atlas) are copied verbatim under
# from_mediaplayer/ (see README.md); shim/ supplies the few player headers they include.
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.5
    GIT_SHALLOW    TRUE)
FetchContent_GetProperties(imgui)
if(NOT imgui_POPULATED)
    FetchContent_Populate(imgui)
endif()
set(MV_IMGUI_SOURCES
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)

# The UI font (Inter SemiBold, OFL-1.1, third_party/fonts/inter) compiled in as ui_font.h,
# the way the player's cmake/UiFont.cmake does it: no font file to ship.
set(MV_UI_FONT "${MV_BROWSER_DIR}/third_party/fonts/inter/Inter-SemiBold.ttf")
set(MV_UI_FONT_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/ui_font")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MV_UI_FONT}")
if(NOT EXISTS "${MV_UI_FONT_INCLUDE_DIR}/ui_font.h" OR "${MV_UI_FONT}" IS_NEWER_THAN "${MV_UI_FONT_INCLUDE_DIR}/ui_font.h")
    file(READ "${MV_UI_FONT}" _mv_ui_font_hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _mv_ui_font_bytes "${_mv_ui_font_hex}")
    string(REPEAT "0x..," 32 _mv_ui_font_row)
    string(REGEX REPLACE "(${_mv_ui_font_row})" "\\1\n" _mv_ui_font_bytes "${_mv_ui_font_bytes}")
    file(CONFIGURE OUTPUT "${MV_UI_FONT_INCLUDE_DIR}/ui_font.h" @ONLY
         CONTENT "static const unsigned char kUiFontTtf[] = {\n${_mv_ui_font_bytes}};\n")
endif()

set(MV_BROWSER_SOURCES
    # Verbatim from the media player (do not edit; see README.md).
    ${MV_FROM_PLAYER}/browser/ThumbnailAtlas.cpp
    ${MV_FROM_PLAYER}/ui/Icons.cpp
    ${MV_FROM_PLAYER}/ui/ImGuiLayer.cpp
    ${MV_FROM_PLAYER}/ui/UiText.cpp
    # Shim for the player header the copies include (the log shim is the caller's).
    ${MV_BROWSER_DIR}/shim/transport_ui_shim.cpp
    # The model viewer's own browser.
    ${MV_BROWSER_DIR}/browser_hud.cpp
    ${MV_BROWSER_DIR}/desktop_places.cpp
    ${MV_BROWSER_DIR}/gltf_info.cpp
    ${MV_BROWSER_DIR}/grid_3d_renderer.cpp   # needs grid_3d.{vert,frag}.h (shaders.cmake)
    ${MV_BROWSER_DIR}/model_browser.cpp
    ${MV_BROWSER_DIR}/model_provider.cpp)

set(MV_BROWSER_INCLUDE_DIRS
    ${MV_BROWSER_DIR}                                  # browser_hud.h, model_browser.h, ...
    ${MV_FROM_PLAYER}                                  # "browser/ThumbnailAtlas.h", "ui/...", "Log.h"
    ${MV_BROWSER_DIR}/shim                             # "ui/TransportUI.h"
    ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends   # Dear ImGui + the Vulkan backend
    ${MV_UI_FONT_INCLUDE_DIR})                         # ui_font.h

# Desktop: put the browser's Samples next to `target`'s executable: the four animated
# models in assets/, the fetched ones from the sample cache (sample.glb is copied by
# each leg already) and the committed thumbnails, in thumbs/. desktop_places.cpp lists them from there; the
# installers ship the same files (installer/).
# (Cache variables: the function runs in each leg's directory scope, not this one.)
get_filename_component(_mv_repo_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(MV_REPO_ROOT "${_mv_repo_root}" CACHE INTERNAL "")
set(MV_SAMPLE_EXTRA_MODELS CesiumMan CACHE INTERNAL "")
set(MV_SAMPLE_THUMBS_DIR "${_mv_repo_root}/android/src/main/assets/thumbs" CACHE INTERNAL "")

# The samples too large for git (assets/remote_samples.json): fetched, sha256-verified,
# into the sample cache at configure time by scripts/fetch_samples.cmake, the one fetcher
# every build path uses. A warm cache configures offline. Android's Gradle runs the same
# script before its build (android/build.gradle), so its CMake does not.
# A relative override is relative to the repository root, the same rule as the fetcher,
# Gradle and the packaging scripts: made absolute here, once, so the configure-time fetch
# and the build-time copy (which runs in the build tree) name the same folder.
if(DEFINED ENV{DXR_MV_SAMPLE_CACHE} AND NOT "$ENV{DXR_MV_SAMPLE_CACHE}" STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{DXR_MV_SAMPLE_CACHE}" _mv_sample_cache)
    get_filename_component(_mv_sample_cache "${_mv_sample_cache}" ABSOLUTE BASE_DIR "${_mv_repo_root}")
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

# The copy is its own target, `<target>_samples`, that `target` depends on, NOT a POST_BUILD
# step: POST_BUILD runs only when `target` relinks, so a manifest change that keeps a model's
# file name (the cache is refreshed at configure) or a new thumbnail left the old files next
# to the binary, and the Windows installer packages from there. A custom target with no
# OUTPUT is checked on every build; copy_if_different leaves an up-to-date file alone.
function(mv_copy_browser_samples target)
    set(_dir "$<TARGET_FILE_DIR:${target}>")
    set(_cmds COMMAND ${CMAKE_COMMAND} -E make_directory "${_dir}/thumbs")
    foreach(_m ${MV_SAMPLE_EXTRA_MODELS})
        list(APPEND _cmds COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${MV_REPO_ROOT}/assets/${_m}.glb" "${_dir}/${_m}.glb")
    endforeach()
    foreach(_f ${MV_SAMPLE_REMOTE_FILES})
        list(APPEND _cmds COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${MV_SAMPLE_CACHE_DIR}/${_f}" "${_dir}/${_f}")
    endforeach()
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.26)
        set(_copy_dir copy_directory_if_different)
    else()
        set(_copy_dir copy_directory)
    endif()
    list(APPEND _cmds COMMAND ${CMAKE_COMMAND} -E ${_copy_dir} "${MV_SAMPLE_THUMBS_DIR}" "${_dir}/thumbs")
    add_custom_target(${target}_samples ${_cmds}
        COMMENT "Syncing the browser's sample models and thumbnails next to ${target}"
        VERBATIM)
    add_dependencies(${target} ${target}_samples)
endfunction()

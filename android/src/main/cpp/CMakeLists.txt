# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Native build for the Android leg of displayxr-demo-modelviewer (glTF 2.0 PBR
# viewer). Reuses the cube_handle_vk_android OpenXR-Android harness (loader →
# instance → Vulkan device → stereo atlas swapchains → session) and binds to
# the DisplayXR runtime out-of-process (ADR-025). The renderer is the SHARED
# model_common/ sources, referenced by relative path — NOT copied — so the
# Android leg and the windows/ + macos/ legs build the exact same renderer.
#
# glTF-only on Android: the OBJ/STL/FBX/USD backends (+ tinyobjloader / ufbx /
# tinyusdz) are gated out via `#if !defined(__ANDROID__)` in model_loader.cpp,
# so they are neither compiled nor listed here. tinygltf + glm via FetchContent.

cmake_minimum_required(VERSION 3.22.1)
project(model_viewer_vk_android C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)          # model_renderer / glm require C++20
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Repo root is four levels up from android/src/main/cpp.
get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)
set(MODEL_COMMON "${REPO_ROOT}/model_common")

# ── glTF 2.0 (tinygltf, header-only; bundles nlohmann/json + stb) ─────────
include(FetchContent)
FetchContent_Declare(tinygltf
    GIT_REPOSITORY https://github.com/syoyo/tinygltf.git
    GIT_TAG        v2.9.3)
set(TINYGLTF_HEADER_ONLY ON CACHE INTERNAL "" FORCE)
set(TINYGLTF_INSTALL OFF CACHE INTERNAL "" FORCE)
set(TINYGLTF_BUILD_LOADER_EXAMPLE OFF CACHE INTERNAL "" FORCE)
FetchContent_MakeAvailable(tinygltf)

# ── glm (math, header-only) ───────────────────────────────────────────────
FetchContent_Declare(glm
    GIT_REPOSITORY https://github.com/g-truc/glm.git
    GIT_TAG        1.0.1)
FetchContent_MakeAvailable(glm)

# ── displayxr-common (header-only rules: dxr_view_config.h; displayxr::browser) ──
# DxrSelectViewConfigType + DxrAliasInactiveViews (runtime #1486 / ADR-041)
# come from displayxr-common — the ONE shared implementation every leg uses.
# The header-only common/ dir is appended LAST to the include path so no local
# header is shadowed. Only displayxr::browser's own CMake runs (below), never
# the repo's top-level one.
#
# >= v2.40.1: mode_keys.h, the Ctrl+Shift+1/2/3 2D/3D keys; >= v2.39.0: the browser's 3D grid; >= v2.38.0: displayxr::browser; >= v2.37.0: mode_table.h live table + worst
# case (ADR-066); >= v2.35.0: robust_frame.h (#92).
FetchContent_Declare(displayxr_common_rules
    GIT_REPOSITORY https://github.com/DisplayXR/displayxr-common.git
    # feat/ui-kit (displayxr-common#106): displayxr::ui.
    # >= v2.44.0: RobustScreenPlaneShiftForView and samplePoints, the per-orientation
    #   screen plane (displayxr-common#107).
    # displayxr-common#109: dxr::AutoRenderScale. A commit of its branch: move to the tag
    #   that ships it before a release.
    GIT_TAG        a546eab3989ce4ebf642a763e096b3e593d3376e
    GIT_SHALLOW    FALSE)
FetchContent_GetProperties(displayxr_common_rules)
if(NOT displayxr_common_rules_POPULATED)
    FetchContent_Populate(displayxr_common_rules)
endif()

# displayxr::browser: the content browser shared by the viewers (item, provider,
# library, grid view, touch scrolling, thumbnail slots). Pure C++17, no UI
# library, no graphics API, no OpenXR, no dependency. Its CMakeLists.txt is
# self-contained, so only that subdirectory is added; its public include root
# holds only dxr_browser/ ("dxr_browser/<file>.h").
add_subdirectory(${displayxr_common_rules_SOURCE_DIR}/common/browser
                 ${displayxr_common_rules_BINARY_DIR}/dxr_browser EXCLUDE_FROM_ALL)

# displayxr::ui: the viewers' control kit (Dear ImGui + the Vulkan backend, the ImGui HUD
# layer, icons, the dark-glass style and the viewer chrome: top bar, dock, More, sheets).
# Self-contained like the browser; it fetches Dear ImGui itself.
add_subdirectory(${displayxr_common_rules_SOURCE_DIR}/common/ui
                 ${displayxr_common_rules_BINARY_DIR}/dxr_ui EXCLUDE_FROM_ALL)

# ── In-app model browser (model_common/browser/, shared with desktop) ─────
# The runtime's overlay covers the window, so the NativeActivity input queue never
# sees a touch: touches reach the browser through browser_hud's push_touch (JNI).
# browser.cmake lists the shared sources (Dear ImGui comes with displayxr::ui);
# only the logcat shim, the APK-asset reader and the places the activity hands over live
# here, in browser/.
include(${MODEL_COMMON}/browser/browser.cmake)
list(APPEND MV_BROWSER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/browser/log_android.cpp      # mp::Log -> logcat
    ${CMAKE_CURRENT_SOURCE_DIR}/browser/asset_model_io.cpp   # ModelIo over the APK's assets
    ${CMAKE_CURRENT_SOURCE_DIR}/browser/android_places.cpp)  # Samples, Recent, the user's folders (from the activity)

# ── PBR/IBL shaders → SPIR-V header arrays ────────────────────────────────
# Compiled from the SHARED model_common/shaders. var name = <name>_<stage>_data,
# header = <name>.<stage>.h (matches the #includes in model_renderer.cpp).
find_program(GLSLANGVALIDATOR_COMMAND glslangValidator)
if(NOT GLSLANGVALIDATOR_COMMAND)
    message(FATAL_ERROR "glslangValidator required — install the Vulkan SDK on the build host")
endif()
set(SHADER_DIR "${MODEL_COMMON}/shaders")
# Shader list is shared with the desktop build — see model_common/shaders.cmake.
# Do NOT re-list shaders here; adding one in only one place is how the Android
# build broke with a missing generated header.
include(${MODEL_COMMON}/shaders.cmake)
set(MV_SHADERS ${MV_SHADER_NAMES})
set(MV_SHADER_INCLUDE_PATHS "")
foreach(_n ${MV_SHADER_INCLUDE_NAMES})
    list(APPEND MV_SHADER_INCLUDE_PATHS ${SHADER_DIR}/${_n})
endforeach()
set(SHADER_HEADERS "")
foreach(S ${MV_SHADERS})
    string(REPLACE "." "_" VN "${S}")          # pbr.vert -> pbr_vert
    set(HDR "${CMAKE_CURRENT_BINARY_DIR}/${S}.h")
    add_custom_command(
        OUTPUT ${HDR}
        COMMAND ${GLSLANGVALIDATOR_COMMAND}
            -V --target-env vulkan1.2 -I${SHADER_DIR}
            ${SHADER_DIR}/${S} --vn ${VN}_data -o ${HDR}
        DEPENDS ${SHADER_DIR}/${S} ${MV_SHADER_INCLUDE_PATHS}
        COMMENT "Compiling SPIR-V: ${S}")
    list(APPEND SHADER_HEADERS ${HDR})
endforeach()
foreach(_v ${MV_SHADER_VARIANTS})              # see model_common/shaders.cmake
    string(REPLACE "|" ";" _parts "${_v}")
    list(GET _parts 0 S)
    list(GET _parts 1 _src)
    list(GET _parts 2 _def)
    string(REPLACE "." "_" VN "${S}")
    set(HDR "${CMAKE_CURRENT_BINARY_DIR}/${S}.h")
    add_custom_command(
        OUTPUT ${HDR}
        COMMAND ${GLSLANGVALIDATOR_COMMAND}
            -V --target-env vulkan1.2 -I${SHADER_DIR} -D${_def}
            ${SHADER_DIR}/${_src} --vn ${VN}_data -o ${HDR}
        DEPENDS ${SHADER_DIR}/${_src} ${MV_SHADER_INCLUDE_PATHS}
        COMMENT "Compiling SPIR-V: ${S} (${_src} -D${_def})")
    list(APPEND SHADER_HEADERS ${HDR})
endforeach()

# ── NativeActivity glue (ships with the NDK) ─────────────────────────────
add_library(native_app_glue STATIC
    ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
target_include_directories(native_app_glue PUBLIC
    ${ANDROID_NDK}/sources/android/native_app_glue)

find_package(OpenXR REQUIRED CONFIG)

add_library(model_viewer_vk_android SHARED
    main.cpp
    stb_impl.cpp
    # ── SHARED renderer (model_common/), gltf-only subset ──
    ${MODEL_COMMON}/model_renderer.cpp
    ${MODEL_COMMON}/model_load_queue.cpp
    ${MODEL_COMMON}/model_raycast.cpp
    ${MODEL_COMMON}/model_alpha.cpp             # glTF alphaMode: pass classification + BLEND sort
    ${MODEL_COMMON}/model_loader.cpp
    ${MODEL_COMMON}/model_loader_gltf.cpp
    ${MODEL_COMMON}/gltf_accessor_check.cpp
    ${MODEL_COMMON}/model_loader_material.cpp
    ${MODEL_COMMON}/model_vulkan_utils.cpp
    ${displayxr_common_rules_SOURCE_DIR}/common/auto_render_scale.cpp  # dxr::AutoRenderScale (render_quality.h)
    ${MODEL_COMMON}/orbit_motion.cpp            # fling inertia + reset glide (docs/orbit-motion.md)
    ${MV_BROWSER_SOURCES}
    ${SHADER_HEADERS})

target_include_directories(model_viewer_vk_android PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}                 # generated *.vert.h / *.frag.h
    ${MODEL_COMMON}                             # model_renderer.h, model_loader.h, ...
    ${tinygltf_SOURCE_DIR}                      # tiny_gltf.h + json.hpp + stb_image.h
    ${glm_SOURCE_DIR}                           # glm/ (header-only)
    ${REPO_ROOT}/openxr_includes                # DisplayXR XR_EXT_* headers
    ${MV_BROWSER_INCLUDE_DIRS}                  # model_common/browser/ + the player's remaining copies
    ${CMAKE_CURRENT_SOURCE_DIR}/browser         # asset_model_io.h
    ${REPO_ROOT}/common                         # model_fit.h (the framing rule, shared with the desktop legs)
    ${displayxr_common_rules_SOURCE_DIR}/common) # dxr_view_config.h, vk_frame_ring.h (displayxr-common, LAST)


set_target_properties(model_viewer_vk_android PROPERTIES
    LINK_FLAGS "-u ANativeActivity_onCreate")

target_link_libraries(model_viewer_vk_android
    displayxr::browser                          # "dxr_browser/<file>.h" (displayxr-common)
    displayxr::ui                               # "dxr_ui/<file>.h" + Dear ImGui (displayxr-common)
    native_app_glue
    OpenXR::openxr_loader
    vulkan
    android
    log)

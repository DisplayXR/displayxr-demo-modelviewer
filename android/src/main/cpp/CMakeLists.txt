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

# ── stb (stb_truetype.h for the button-bar glyph bake; header-only, no
# CMakeLists so MakeAvailable just populates the source dir) ───────────────
FetchContent_Declare(stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG        master)
FetchContent_MakeAvailable(stb)

# ── displayxr-common (header-only rules: dxr_view_config.h; displayxr::browser) ──
# DxrSelectViewConfigType + DxrAliasInactiveViews (runtime #1486 / ADR-041)
# come from displayxr-common — the ONE shared implementation every leg uses.
# The header-only common/ dir is appended LAST to the include path so no local
# header is shadowed. Its CMake runs only for displayxr::browser (below), with
# the OpenXR-typed targets and the tests switched off.
#
# Pinned to a commit, not a tag: displayxr::browser is displayxr-common#98
# (feat/browser-module), not tagged yet. Move this to v2.38.0 once it is tagged
# (and put GIT_SHALLOW TRUE back: a shallow clone needs a tag or branch name).
# >= v2.38.0: displayxr::browser; >= v2.37.0: mode_table.h live table + worst
# case (ADR-066); >= v2.35.0: robust_frame.h (#92).
FetchContent_Declare(displayxr_common_rules
    GIT_REPOSITORY https://github.com/DisplayXR/displayxr-common.git
    GIT_TAG        a25cdf221958d8969ba36928e196edee6c76e5c0)  # -> v2.38.0 once tagged
FetchContent_GetProperties(displayxr_common_rules)
if(NOT displayxr_common_rules_POPULATED)
    FetchContent_Populate(displayxr_common_rules)
endif()

# displayxr::browser: the content browser shared by the viewers (item, provider,
# library, grid view, touch scrolling, thumbnail slots). Pure C++17, no UI
# library, no graphics API, no OpenXR. EXCLUDE_FROM_ALL: only what the app
# links is built; with DISPLAYXR_BUILD_MATH_OPENXR off the project fetches
# nothing and defines no OpenXR-typed target.
set(DISPLAYXR_BUILD_MATH_OPENXR OFF)
set(DISPLAYXR_COMMON_BUILD_TESTS OFF)
add_subdirectory(${displayxr_common_rules_SOURCE_DIR} ${displayxr_common_rules_BINARY_DIR} EXCLUDE_FROM_ALL)

# ── In-app model browser (browser/) ────────────────────────────────────────
# Dear ImGui at the media player's tag, Vulkan backend only: no platform backend,
# touch is fed through ImGuiLayer::PushPointer (the runtime's overlay covers the
# window, so the NativeActivity input queue never sees a touch). The browser's
# generic pieces (library, grid, scrolling, thumbnail slots) are displayxr::browser
# from displayxr-common; the player's drawing pieces (ImGui layer, icons, text, the
# Vulkan thumbnail atlas) are copied verbatim under browser/from_mediaplayer/ (see
# browser/README.md); browser/shim/ supplies the few player headers they include.
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.5
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(imgui)
set(MV_IMGUI_SOURCES
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)

# The UI font (Inter SemiBold, OFL-1.1, android/third_party/fonts/inter) compiled in as
# ui_font.h, the way the player's cmake/UiFont.cmake does it: no font file in the APK.
set(MV_UI_FONT "${CMAKE_CURRENT_SOURCE_DIR}/../../../third_party/fonts/inter/Inter-SemiBold.ttf")
set(MV_UI_FONT_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/ui_font")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MV_UI_FONT}")
file(READ "${MV_UI_FONT}" _mv_ui_font_hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _mv_ui_font_bytes "${_mv_ui_font_hex}")
string(REPEAT "0x..," 32 _mv_ui_font_row)
string(REGEX REPLACE "(${_mv_ui_font_row})" "\\1\n" _mv_ui_font_bytes "${_mv_ui_font_bytes}")
file(CONFIGURE OUTPUT "${MV_UI_FONT_INCLUDE_DIR}/ui_font.h" @ONLY
     CONTENT "static const unsigned char kUiFontTtf[] = {\n${_mv_ui_font_bytes}};\n")

set(MV_BROWSER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/browser")
set(MV_FROM_PLAYER "${MV_BROWSER_DIR}/from_mediaplayer")
set(MV_BROWSER_SOURCES
    # Verbatim from the media player (do not edit; see browser/README.md).
    ${MV_FROM_PLAYER}/browser/ThumbnailAtlas.cpp
    ${MV_FROM_PLAYER}/ui/Icons.cpp
    ${MV_FROM_PLAYER}/ui/ImGuiLayer.cpp
    ${MV_FROM_PLAYER}/ui/UiText.cpp
    # Shims for the player headers the copies include.
    ${MV_BROWSER_DIR}/shim/log_android.cpp
    ${MV_BROWSER_DIR}/shim/transport_ui_shim.cpp
    # The model viewer's own browser.
    ${MV_BROWSER_DIR}/browser_hud.cpp
    ${MV_BROWSER_DIR}/model_browser.cpp
    ${MV_BROWSER_DIR}/sample_provider.cpp)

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

# ── NativeActivity glue (ships with the NDK) ─────────────────────────────
add_library(native_app_glue STATIC
    ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
target_include_directories(native_app_glue PUBLIC
    ${ANDROID_NDK}/sources/android/native_app_glue)

find_package(OpenXR REQUIRED CONFIG)

add_library(model_viewer_vk_android SHARED
    main.cpp
    hud_bar.cpp
    stb_impl.cpp
    # ── SHARED renderer (model_common/), gltf-only subset ──
    ${MODEL_COMMON}/model_renderer.cpp
    ${MODEL_COMMON}/model_raycast.cpp
    ${MODEL_COMMON}/model_loader.cpp
    ${MODEL_COMMON}/model_loader_gltf.cpp
    ${MODEL_COMMON}/gltf_accessor_check.cpp
    ${MODEL_COMMON}/model_loader_material.cpp
    ${MODEL_COMMON}/model_vulkan_utils.cpp
    ${MODEL_COMMON}/orbit_motion.cpp            # fling inertia + reset glide (docs/orbit-motion.md)
    ${MV_BROWSER_SOURCES}
    ${MV_IMGUI_SOURCES}
    ${SHADER_HEADERS})

target_include_directories(model_viewer_vk_android PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}                 # generated *.vert.h / *.frag.h
    ${MODEL_COMMON}                             # model_renderer.h, model_loader.h, ...
    ${tinygltf_SOURCE_DIR}                      # tiny_gltf.h + json.hpp + stb_image.h
    ${glm_SOURCE_DIR}                           # glm/ (header-only)
    ${stb_SOURCE_DIR}                           # stb_truetype.h (button bar)
    ${REPO_ROOT}/openxr_includes                # DisplayXR XR_EXT_* headers
    ${MV_BROWSER_DIR}                           # browser_hud.h, model_browser.h, sample_provider.h
    ${MV_FROM_PLAYER}                           # the player's copies: "browser/ThumbnailAtlas.h", "ui/...", "Log.h"
    ${MV_BROWSER_DIR}/shim                      # "ui/TransportUI.h"
    ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends  # Dear ImGui + the Vulkan backend
    ${MV_UI_FONT_INCLUDE_DIR}                   # ui_font.h
    ${displayxr_common_rules_SOURCE_DIR}/common) # dxr_view_config.h, vk_frame_ring.h (displayxr-common, LAST)

# The copied ImGuiLayer builds WITH ImGui but without the player's SDL / X11 backends.
target_compile_definitions(model_viewer_vk_android PRIVATE MEDIAPLAYER_WITH_IMGUI=1)

set_target_properties(model_viewer_vk_android PROPERTIES
    LINK_FLAGS "-u ANativeActivity_onCreate")

target_link_libraries(model_viewer_vk_android
    displayxr::browser                          # "browser/<file>.h" (displayxr-common)
    native_app_glue
    OpenXR::openxr_loader
    vulkan
    android
    log)

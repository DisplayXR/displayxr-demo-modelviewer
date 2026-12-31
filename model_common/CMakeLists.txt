# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Standalone build (displayxr-demo-modelviewer repo). Builds the
# vendor-neutral glTF/PBR model renderer library (`model_renderer`) that the
# platform executables (windows/, macos/) link against. Mirrors the role
# 3dgs_common/ plays in displayxr-demo-gaussiansplat.
#
# The renderer is intended to be ported from the MIT-licensed
# SaschaWillems/Vulkan-glTF-PBR reference (vkglTF::Model loader + PBR/IBL
# shaders). See ../PORTING.md for the exact files to lift.

cmake_minimum_required(VERSION 3.21)
project(model_renderer_lib LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(Vulkan REQUIRED)

# ── glTF 2.0 loading (tinygltf, header-only, MIT) ─────────────────────────
# tinygltf pulls in nlohmann/json + stb internally. Header-only, so we expose
# it as an INTERFACE target and let model_loader.cpp define the implementation
# (TINYGLTF_IMPLEMENTATION) in exactly one translation unit.
include(FetchContent)
FetchContent_Declare(tinygltf
    GIT_REPOSITORY https://github.com/syoyo/tinygltf.git
    GIT_TAG        v2.9.3
)
set(TINYGLTF_HEADER_ONLY  ON  CACHE INTERNAL "" FORCE)
set(TINYGLTF_INSTALL      OFF CACHE INTERNAL "" FORCE)
set(TINYGLTF_BUILD_LOADER_EXAMPLE OFF CACHE INTERNAL "" FORCE)
FetchContent_MakeAvailable(tinygltf)

# ── glm (math, header-only) ───────────────────────────────────────────────
# The PBR reference renderer uses glm for matrices/quaternions. The demo's
# own Kooima view math lives in common/dxr_math.h; glm is for the model
# node hierarchy / skinning transforms inside model_common only.
FetchContent_Declare(glm
    GIT_REPOSITORY https://github.com/g-truc/glm.git
    GIT_TAG        1.0.1
)
FetchContent_MakeAvailable(glm)

# ── USD / USDZ loading (tinyusdz, Apache-2.0) ─────────────────────────────
# The one heavy import dependency (vs the vendored single-file OBJ/FBX libs).
# tydra's RenderScene flattens a USD stage into triangulated meshes +
# UsdPreviewSurface materials → mapped 1:1 into ModelData by model_loader_usd.cpp.
# tinyusdz includes <windows.h> without NOMINMAX, whose min/max macros mangle
# its own std::min/std::max calls — define it before adding the subproject.
if(WIN32)
    add_compile_definitions(NOMINMAX)
endif()
# v0.9.9-rc7, not v0.9.4: v0.9.4's CompositeSublayers() leaves the shared
# asset resolver pointing at the PREVIOUS sibling sublayer's directory, so a
# scene whose sublayers live in different folders (the ASWF OpenPBR Shader
# Playground: cameras/, materials/, assets/) fails on its second sublayer.
# rc7 resets the resolver per sublayer. It is the newest tag before upstream's
# TinyUSDZ -> LightUSD rename (v1.0.0-rc2+), which changes the namespace.
FetchContent_Declare(tinyusdz
    GIT_REPOSITORY https://github.com/lighttransport/tinyusdz.git
    GIT_TAG        v0.9.9-rc7
    GIT_SHALLOW    TRUE
)
set(TINYUSDZ_BUILD_TESTS        OFF CACHE INTERNAL "" FORCE)
# Upstream's own switch for its -Weverything -Werror; the per-diagnostic
# demotions below stay for the GCC path, where upstream injects -Werror late.
set(TINYUSDZ_NO_WERROR          ON  CACHE INTERNAL "" FORCE)
# OpenPBR/MaterialX content ships its maps as (LZW) TIFF; TinyDNG decodes them.
set(TINYUSDZ_WITH_TIFF          ON  CACHE INTERNAL "" FORCE)
# rc7 adds image-writer.cc, which compiles stb_image_write's implementation.
# displayxr::common provides one on Windows and macOS (atlas capture), so take
# tinyusdz's out THERE -- two copies are a duplicate-symbol link error. Linux
# gets no stb_image_write from common, so tinyusdz's copy must stay: turning
# it off everywhere left image-writer.cc with undefined stbi_write_* symbols.
if(WIN32 OR APPLE)
    set(TINYUSDZ_NO_STB_IMAGE_WRITE_IMPLEMENTATION ON  CACHE INTERNAL "" FORCE)
else()
    set(TINYUSDZ_NO_STB_IMAGE_WRITE_IMPLEMENTATION OFF CACHE INTERNAL "" FORCE)
endif()
set(TINYUSDZ_BUILD_EXAMPLES     OFF CACHE INTERNAL "" FORCE)
set(TINYUSDZ_WITH_OPENSUBDIV    OFF CACHE INTERNAL "" FORCE)
set(TINYUSDZ_WITH_AUDIO         OFF CACHE INTERNAL "" FORCE)
set(TINYUSDZ_WITH_EXR           OFF CACHE INTERNAL "" FORCE)
FetchContent_MakeAvailable(tinyusdz)

# tinyusdz v0.9.4 builds with -Werror; newer Apple clang (Command Line Tools
# 26.x) promotes -Wthread-safety-negative inside its logger.hh, which breaks
# the build. We don't control upstream's warning flags, so demote that one
# diagnostic on the imported targets. -Wthread-safety-negative is a CLANG-ONLY
# flag: GCC (the Linux toolchain) errors out with "no option
# '-Wthread-safety-negative'", so gate it on Clang. On GCC the diagnostic
# doesn't exist, so no demotion is needed.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    foreach(_tu tinyusdz_static tinyusdz)
        if(TARGET ${_tu})
            target_compile_options(${_tu} PRIVATE
                -Wno-error=thread-safety-negative -Wno-thread-safety-negative)
        endif()
    endforeach()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC (Linux): tinyusdz v0.9.4's upstream -Werror trips on GCC-specific
    # warnings that don't fire under the Clang toolchain the dep targets.
    # Upstream injects "-Wall -Werror" through a property that lands AFTER
    # this target's COMPILE_OPTIONS on the command line, so a blanket
    # -Wno-error appended here loses to it. The diagnostic-specific
    # -Wno-error=<diag> form overrides a blanket -Werror regardless of
    # position, so demote each offending diagnostic explicitly:
    # GCC 15 (Ubuntu 26.04) flags tinyusdz's TypedTimeSamples<T>::Sample
    # with -Wmaybe-uninitialized ("may be used") and, for the bool
    # specialization, its sibling -Wuninitialized ("is used").
    foreach(_tu tinyusdz_static tinyusdz)
        if(TARGET ${_tu})
            target_compile_options(${_tu} PRIVATE
                -Wno-error -Wno-error=maybe-uninitialized -Wno-error=uninitialized)
        endif()
    endforeach()
endif()

# ── SPIR-V shader compilation ─────────────────────────────────────────────
find_program(GLSLANGVALIDATOR_COMMAND glslangValidator)
if(NOT GLSLANGVALIDATOR_COMMAND)
    message(FATAL_ERROR "glslangValidator required — install the Vulkan SDK")
endif()

set(SHADER_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
# Shader list is shared with the Android build — see model_common/shaders.cmake.
include(${CMAKE_CURRENT_SOURCE_DIR}/shaders.cmake)
set(SHADER_SOURCES "")
foreach(_n ${MV_SHADER_NAMES})
    list(APPEND SHADER_SOURCES shaders/${_n})
endforeach()
set(SHADER_INCLUDES "")
foreach(_n ${MV_SHADER_INCLUDE_NAMES})
    list(APPEND SHADER_INCLUDES ${SHADER_INCLUDE_DIR}/${_n})
endforeach()

set(SHADER_HEADERS "")
foreach(GLSL_REL ${SHADER_SOURCES})
    get_filename_component(GLSL_NAME ${GLSL_REL} NAME)
    string(MAKE_C_IDENTIFIER ${GLSL_NAME} IDENTIFIER)
    set(VARNAME "${IDENTIFIER}_data")
    set(HEADER "${CMAKE_CURRENT_BINARY_DIR}/${GLSL_NAME}.h")
    set(GLSL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/${GLSL_REL}")
    add_custom_command(
        OUTPUT ${HEADER}
        COMMAND ${GLSLANGVALIDATOR_COMMAND}
            -V --target-env vulkan1.2
            -I${SHADER_INCLUDE_DIR}
            ${GLSL_SRC}
            --vn ${VARNAME}
            -o ${HEADER}
        DEPENDS ${GLSL_SRC} ${SHADER_INCLUDES}
        COMMENT "Compiling SPIR-V: ${GLSL_NAME}"
    )
    list(APPEND SHADER_HEADERS ${HEADER})
endforeach()
foreach(_v ${MV_SHADER_VARIANTS})
    string(REPLACE "|" ";" _parts "${_v}")
    list(GET _parts 0 GLSL_NAME)
    list(GET _parts 1 _src)
    list(GET _parts 2 _def)
    string(MAKE_C_IDENTIFIER ${GLSL_NAME} IDENTIFIER)
    set(HEADER "${CMAKE_CURRENT_BINARY_DIR}/${GLSL_NAME}.h")
    set(GLSL_SRC "${SHADER_INCLUDE_DIR}/${_src}")
    add_custom_command(
        OUTPUT ${HEADER}
        COMMAND ${GLSLANGVALIDATOR_COMMAND}
            -V --target-env vulkan1.2
            -I${SHADER_INCLUDE_DIR}
            -D${_def}
            ${GLSL_SRC}
            --vn ${IDENTIFIER}_data
            -o ${HEADER}
        DEPENDS ${GLSL_SRC} ${SHADER_INCLUDES}
        COMMENT "Compiling SPIR-V: ${GLSL_NAME} (${_src} -D${_def})"
    )
    list(APPEND SHADER_HEADERS ${HEADER})
endforeach()

# ── Rigged hand mesh (embedded) ───────────────────────────────────────────
# The Ultraleap GenericHand (Apache-2.0, assets/hands/THIRD_PARTY.md),
# converted to .glb by scripts/convert_ultraleap_hand.py, is compiled into the
# binary as a byte array: no installer, app bundle or APK has to carry it.
set(HAND_MESH_GLB "${CMAKE_CURRENT_SOURCE_DIR}/assets/hands/ultraleap_generic_hand_left.glb")
set(HAND_MESH_HEADER "${CMAKE_CURRENT_BINARY_DIR}/hand_mesh_glb.h")
add_custom_command(
    OUTPUT ${HAND_MESH_HEADER}
    COMMAND ${CMAKE_COMMAND} -DIN=${HAND_MESH_GLB} -DOUT=${HAND_MESH_HEADER} -DVAR=kHandMeshGlb
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_binary.cmake
    DEPENDS ${HAND_MESH_GLB} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_binary.cmake
    COMMENT "Embedding the rigged hand mesh"
)

add_library(model_renderer STATIC
    model_renderer.h
    model_renderer.cpp
    model_load_queue.cpp       # models load in the background (worker parse + per-frame upload)
    model_auto_animation.h     # the clip picker's state on every leg: Auto or one looping clip
    model_raycast.h
    model_raycast.cpp          # CPU ray cast (per-cluster BVH) for the depth-aware cursor
    model_alpha.h
    model_alpha.cpp            # glTF alphaMode: pass classification + BLEND sort (pure; tests/model_alpha_tests.cpp)
    transmission_bounds.h      # screen bounds of the transmissive pass (pure; tests/transmission_bounds_tests.cpp)
    model_loader.h
    model_loader_backends.h
    model_loader.cpp           # format dispatcher + path helpers
    model_loader_gltf.cpp      # .glb/.gltf backend (tinygltf, defines its impl)
    gltf_accessor_check.h
    gltf_accessor_check.cpp    # accessor + animation-channel range checks (tests/gltf_anim_tests.cpp)
    gltf_siblings.h
    gltf_siblings.cpp          # .gltf external buffer/image URI policy (#114)
    model_loader_material.h
    model_loader_material.cpp  # shared texture/material shim (OBJ + FBX)
    model_loader_stl.cpp       # .stl backend (hand-rolled, no dep)
    model_loader_obj.cpp       # .obj backend (tinyobjloader, vendored)
    model_loader_fbx.cpp       # .fbx backend (ufbx, vendored)
    third_party/ufbx.c         # ufbx implementation (C TU)
    model_loader_usd.cpp       # .usdz/.usd backend (tinyusdz)
    model_loader_mtlx.cpp      # MaterialX OpenPBR -> ModelMaterial for .mtlx-bound USD looks
    model_vulkan_utils.h
    model_vulkan_utils.cpp
    hand_gestures.h
    hand_gestures.cpp         # pinch-gesture math (pure; tests/hand_gestures_tests.cpp)
    orbit_motion.h
    orbit_motion.cpp          # fling inertia + reset glide (pure; tests/orbit_motion_tests.cpp)
    hand_tracking.h
    hand_tracking.cpp         # XR_EXT_hand_tracking consumer + display->world joint map
    hand_renderer.h
    hand_renderer.cpp         # translucent ghost hand (skinned mesh / capsules) via the overlay hook
    hand_skin.h
    hand_skin.cpp             # rigged-hand CPU skinning from the 26 joints (pure; tests/hand_skin_tests.cpp)
    hand_skin_gltf.cpp        # the rigged hand's .glb reader (tinygltf)
    ${HAND_MESH_HEADER}
    ${SHADER_HEADERS}
)

target_include_directories(model_renderer PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)
# common/ provides stb_image.h declarations; the stb *implementation* is linked
# from common/d3d11_renderer.cpp into the final executable (see model_loader.cpp).
target_include_directories(model_renderer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../common
    ${tinyusdz_SOURCE_DIR}/src        # tinyusdz.hh + tydra/render-data.hh
    ${CMAKE_CURRENT_SOURCE_DIR}/../openxr_includes   # hand_tracking.cpp: XR_EXT_hand_tracking + XR_DXR_view_rig headers only
)

target_link_libraries(model_renderer PUBLIC
    Vulkan::Vulkan
    glm::glm
    displayxr::rules   # robust_frame.h (displayxr-common v2.35.0+), included by model_renderer.h
)
target_link_libraries(model_renderer PRIVATE
    tinygltf
    tinyusdz::tinyusdz_static
)

# ── In-app model browser (browser/, shared with Android) ──────────────────
# The desktop legs' browser: Samples, Recent and the user's folders, drawn by the
# media player's ImGui pieces over displayxr-common's displayxr::browser. The same
# sources compile into the Android app (android/src/main/cpp/CMakeLists.txt);
# browser.cmake lists them. See browser/README.md.
include(${CMAKE_CURRENT_SOURCE_DIR}/browser/browser.cmake)
add_library(model_browser STATIC
    ${MV_BROWSER_SOURCES}
    ${MV_BROWSER_DIR}/log_desktop.cpp   # mp::Log -> the app's log
)
target_include_directories(model_browser PUBLIC
    ${MV_BROWSER_DIR}                                  # browser_hud.h, desktop_places.h, sample_models.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../openxr_includes     # openxr/*.h + XR_DXR_*.h
)
target_include_directories(model_browser PRIVATE
    ${MV_BROWSER_INCLUDE_DIRS}
    ${CMAKE_CURRENT_BINARY_DIR})                       # grid_3d.{vert,frag}.h (SHADER_HEADERS)
add_dependencies(model_browser model_renderer)         # ... generated by model_renderer's build
if(NOT TARGET displayxr::ui)
    message(FATAL_ERROR "displayxr::ui (displayxr-common common/ui) was not built: it needs the Vulkan headers")
endif()
target_link_libraries(model_browser PUBLIC
    Vulkan::Vulkan
    displayxr::browser   # "dxr_browser/<file>.h" (displayxr-common >= v2.39.0)
    displayxr::ui        # "dxr_ui/<file>.h" + Dear ImGui: the HUD, the viewer chrome (displayxr-common, ui kit)
)
target_link_libraries(model_browser PRIVATE
    tinygltf             # json.hpp (gltf_info.cpp), stb_image_write.h (thumbnail_cache.cpp)
    displayxr::rules     # stb_image.h (model_provider.cpp)
)
# model_thumbnail.cpp renders through the model renderer, and frames with common/model_orbit.h.
target_link_libraries(model_browser PUBLIC model_renderer)
target_include_directories(model_browser PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common)
if(MSVC)
    target_compile_options(model_browser PRIVATE /utf-8)
endif()

# ── Unit tests ────────────────────────────────────────────────────────────
# gltf_siblings.cpp is the security boundary of the multi-file .gltf fetch
# (#114): it decides which URIs inside a downloaded JSON document the viewer
# will fetch and write to disk. A live download can never demonstrate that a
# hostile URI is refused, so the validator is tested directly, in a tiny
# console exe with no framework (exit 0 = all cases pass). It compiles
# gltf_siblings.cpp on its own — no Vulkan, no shaders, no renderer — so it
# builds and runs on every platform's CI in about a second.
option(MODELVIEWER_BUILD_TESTS "Build the model_common unit tests" ON)
if(MODELVIEWER_BUILD_TESTS)
    add_executable(gltf_uri_tests
        tests/gltf_uri_tests.cpp
        gltf_siblings.cpp
    )
    target_include_directories(gltf_uri_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(gltf_uri_tests PRIVATE tinygltf)   # nlohmann json.hpp
    if(MSVC)
        target_compile_options(gltf_uri_tests PRIVATE /utf-8)
    endif()
    add_test(NAME gltf_uri_tests COMMAND gltf_uri_tests)

    # The pinch-gesture math behind the hand controls: pinch hysteresis,
    # one-hand orbit, two-hand zoom/roll, tracking-loss re-anchoring and the
    # EMA. Pure C++ (no OpenXR, no Vulkan), so it runs on every CI leg.
    add_executable(hand_gestures_tests
        tests/hand_gestures_tests.cpp
        hand_gestures.cpp
    )
    target_include_directories(hand_gestures_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME hand_gestures_tests COMMAND hand_gestures_tests)

    # Orbit motion (docs/orbit-motion.md): throw-vs-place detection, the coast
    # physics and the reset glide. Pure C++, runs on every CI leg.
    add_executable(orbit_motion_tests
        tests/orbit_motion_tests.cpp
        orbit_motion.cpp
    )
    target_include_directories(orbit_motion_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME orbit_motion_tests COMMAND orbit_motion_tests)

    # The load-time framing rule (common/model_fit.h): the web rule on a
    # landscape canvas, the portrait rule below aspect 1. Header-only; needs
    # displayxr::rules for auto_fit.h.
    add_executable(model_fit_tests
        tests/model_fit_tests.cpp
    )
    target_include_directories(model_fit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common)
    target_link_libraries(model_fit_tests PRIVATE displayxr::rules)
    add_test(NAME model_fit_tests COMMAND model_fit_tests)

    # "Auto" animation (common/model_clip_sequencer.h): which clip plays next, and
    # when. Header-only, pure C++.
    add_executable(model_clip_sequencer_tests
        tests/model_clip_sequencer_tests.cpp
    )
    target_include_directories(model_clip_sequencer_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common)
    add_test(NAME model_clip_sequencer_tests COMMAND model_clip_sequencer_tests)

    # The wait while a model loads (load_wait.h): the animation's fade and phase, and
    # when the old model is hidden. Header-only, pure C++.
    add_executable(load_wait_tests
        tests/load_wait_tests.cpp
    )
    target_include_directories(load_wait_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME load_wait_tests COMMAND load_wait_tests)

    # The depth cursor's CPU ray cast (model_raycast.h): the nearest hit, and a
    # build that stops when told to (a cancelled background load). Pure C++.
    add_executable(model_raycast_tests
        tests/model_raycast_tests.cpp
        model_raycast.cpp
    )
    target_include_directories(model_raycast_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME model_raycast_tests COMMAND model_raycast_tests)

    # The browser's caches (browser/library_cache.h): the one key function, the 500-file
    # limit, name sanitising, the Android copies' eviction; the thumbnail writer
    # (browser/thumbnail_cache.h); and the capture's pure maths
    # (browser/thumbnail_shot.h). No Vulkan, no renderer. stb_image_write.h from tinygltf.
    add_executable(thumbnail_tests
        tests/thumbnail_tests.cpp
        browser/library_cache.cpp
        browser/thumbnail_cache.cpp
        browser/thumbnail_shot.cpp
        browser/thumbnail_backfill_pick.cpp
        browser/thumbnail_slots.cpp
    )
    target_include_directories(thumbnail_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/browser
        ${CMAKE_CURRENT_SOURCE_DIR}/browser/from_mediaplayer)   # Log.h
    target_link_libraries(thumbnail_tests PRIVATE
        tinygltf               # stb_image_write.h
        displayxr::browser)    # ThumbnailFeeder / ThumbnailCache / the grid layout (thumbnail_slots)
    add_test(NAME thumbnail_tests COMMAND thumbnail_tests)

    # The rect the model is framed in (the whole window; the chrome's safe rect with
    # the comparison knob) and the look-around room inside it
    # (common/model_safe_area.h). Header-only. Run once per knob state: it is read once.
    add_executable(model_safe_area_tests
        tests/model_safe_area_tests.cpp
    )
    target_include_directories(model_safe_area_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common)
    target_include_directories(model_safe_area_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../openxr_includes)  # model_orbit.h
    target_link_libraries(model_safe_area_tests PRIVATE displayxr::rules)  # robust_frame.h (model_orbit.h)
    add_test(NAME model_safe_area_tests COMMAND model_safe_area_tests)
    add_test(NAME model_safe_area_tests_knob COMMAND model_safe_area_tests)
    set_tests_properties(model_safe_area_tests_knob PROPERTIES
        ENVIRONMENT "DXR_MODELVIEWER_FIT_SAFE_AREA=1")

    # glTF alphaMode: the pass each material lands in and the back-to-front
    # order of BLEND primitives (one order per frame, stable on ties). Pure C++.
    add_executable(model_alpha_tests
        tests/model_alpha_tests.cpp
        model_alpha.cpp
    )
    target_include_directories(model_alpha_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME model_alpha_tests COMMAND model_alpha_tests)

    # The Render quality setting: the choices, what viewer.txt remembers and when Auto
    # may measure, and its lines in the Info panel (render_info.h). The controller's own
    # rules are tested in displayxr-common.
    add_executable(render_quality_tests
        tests/render_quality_tests.cpp
    )
    target_include_directories(render_quality_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(render_quality_tests PRIVATE displayxr::auto_render_scale)
    add_test(NAME render_quality_tests COMMAND render_quality_tests)

    # The user's 3D settings (common/depth_settings.h): the steps, what depth.txt remembers,
    # the hand-over with the - / = keys and a view reset, and the screen plane they move.
    add_executable(depth_settings_tests
        tests/depth_settings_tests.cpp
    )
    target_include_directories(depth_settings_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common)
    target_include_directories(depth_settings_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../openxr_includes)  # model_orbit.h
    target_link_libraries(depth_settings_tests PRIVATE displayxr::rules)  # robust_frame.h (model_orbit.h)
    add_test(NAME depth_settings_tests COMMAND depth_settings_tests)

    # Transmission bounds: conservative boxes (rigid, morphed, skinned,
    # refracted) and screen rects, and a CPU model of the scene copy showing the
    # region-limited mip chain samples bit-identically to the full one.
    # Header-only, pure C++.
    add_executable(transmission_bounds_tests
        tests/transmission_bounds_tests.cpp
    )
    target_include_directories(transmission_bounds_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME transmission_bounds_tests COMMAND transmission_bounds_tests)

    # The skinned ghost hand: bone-name -> XR joint map, bone frames, and the
    # blend, run against the embedded asset itself. Pure C++ + tinygltf (its
    # implementation compiled into the test), no OpenXR, no Vulkan.
    add_executable(hand_skin_tests
        tests/hand_skin_tests.cpp
        hand_skin.cpp
        hand_skin_gltf.cpp
        ${HAND_MESH_HEADER}
    )
    target_include_directories(hand_skin_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(hand_skin_tests PRIVATE tinygltf)
    if(MSVC)
        target_compile_options(hand_skin_tests PRIVATE /utf-8)
    endif()
    add_test(NAME hand_skin_tests COMMAND hand_skin_tests)

    # The checks the glTF backend runs before reading an animation channel's
    # sampler accessors (missing bufferView, short output, wrong output type,
    # out-of-range sampler / target node). Hand-built tinygltf documents, no
    # file, no tinygltf implementation, no GPU.
    add_executable(gltf_anim_tests
        tests/gltf_anim_tests.cpp
        gltf_accessor_check.cpp
    )
    target_include_directories(gltf_anim_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    # displayxr::rules: gltf_accessor.h, which gltf_accessor_check.cpp includes.
    target_link_libraries(gltf_anim_tests PRIVATE tinygltf displayxr::rules)
    if(MSVC)
        target_compile_options(gltf_anim_tests PRIVATE /utf-8)
    endif()
    add_test(NAME gltf_anim_tests COMMAND gltf_anim_tests)

    # Integer-stored and sparse vertex attributes (#184): the check the glTF
    # backend runs before reading a float attribute, and the values
    # dxr::gltf::ReadFloats then returns — u16 normalized UVs, BYTE/SHORT
    # normals and positions through a byteStride and byteOffset, a sparse morph
    # delta. Hand-built tinygltf documents, no file, no GPU.
    add_executable(gltf_attr_tests
        tests/gltf_attr_tests.cpp
        gltf_accessor_check.cpp
    )
    target_include_directories(gltf_attr_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(gltf_attr_tests PRIVATE tinygltf displayxr::rules)
    if(MSVC)
        target_compile_options(gltf_attr_tests PRIVATE /utf-8)
    endif()
    add_test(NAME gltf_attr_tests COMMAND gltf_attr_tests)
endif()

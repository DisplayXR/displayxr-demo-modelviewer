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
# models (sample.glb and material_grid.glb are copied by each leg already) and the
# committed thumbnails, in thumbs/. desktop_places.cpp lists them from there; the
# installers ship the same files (installer/).
# (Cache variables: the function runs in each leg's directory scope, not this one.)
get_filename_component(_mv_repo_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(MV_REPO_ROOT "${_mv_repo_root}" CACHE INTERNAL "")
set(MV_SAMPLE_EXTRA_MODELS Fox CesiumMan BoxAnimated AnimatedMorphCube CACHE INTERNAL "")
set(MV_SAMPLE_THUMBS_DIR "${_mv_repo_root}/android/src/main/assets/thumbs" CACHE INTERNAL "")
function(mv_copy_browser_samples target)
    foreach(_m ${MV_SAMPLE_EXTRA_MODELS})
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${MV_REPO_ROOT}/assets/${_m}.glb" "$<TARGET_FILE_DIR:${target}>/${_m}.glb"
            VERBATIM)
    endforeach()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/thumbs"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${MV_SAMPLE_THUMBS_DIR}" "$<TARGET_FILE_DIR:${target}>/thumbs"
        COMMENT "Copying the browser's sample models and thumbnails next to ${target}"
        VERBATIM)
endfunction()

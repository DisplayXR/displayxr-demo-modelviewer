// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  glTF 2.0 PBR model renderer for the DisplayXR model-viewer demo.
 *
 * Vendor-neutral analog of 3dgs_common/gs_renderer.h. Loads a .glb/.gltf model
 * via model_loader (tinygltf) and rasterises it with a metallic-roughness PBR
 * pass into an internal colour image, then blits that into the per-eye
 * swapchain viewport region — reusing the exact viewport-copy + transparency
 * scaffolding the GS renderer uses, so it drops into the platform code with a
 * mechanical rename.
 *
 * v1 scope: static geometry, material FACTORS (base color, metallic,
 * roughness, emissive), one directional light + flat ambient. Textures, IBL,
 * skinning and animation are follow-ups; the shader/CMake hooks are in place.
 * See ../PORTING.md.
 */

#pragma once

#include <vulkan/vulkan.h>
#include <string>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <memory>
#include <vector>
#include "model_vulkan_utils.h"
#include "model_loader.h"
#include "model_raycast.h"
#include "robust_frame.h"  // displayxr-common v2.35.0+: dxr::RobustFrameSampler (#92)
#include "transmission_bounds.h"
// MV_TEX_SLOTS / MV_MAT_VEC4S. A GLSL file, included here on purpose: it holds
// nothing but #defines, and shaders/pbr.frag includes the same bytes. The
// material SSBO's stride is a function of both numbers, so they cannot be
// allowed to be written down twice. See the file's header and issue #81.
#include "shaders/material_slots.glsl"
#include "shaders/scene_lights.glsl"
// MV_FEAT_*: pbr.frag's specialization bits (same idea: #defines only).
#include "shaders/pbr_features.glsl"

// The Sky rig's weights (LightingMode::Sky; kSkyLooks in model_renderer.cpp).
// One struct so the look switches as a whole: DXR_MODELVIEWER_SKY_LOOK picks a
// named preset, DXR_MODELVIEWER_SKY_RIG overrides single weights.
struct MvSkyLook {
    float keyI;         // key, x the shader's 3.0
    float headI;        // camera headlight
    float headSpec;     // headlight specular scale (1 = full lobe)
    float hemiI;        // hemisphere fill (diffuse only)
    float hemiSky, hemiGround;   // its grey at the zenith / nadir
    float iblDiffuse, iblSpecular;   // the analytic sky's two halves
    float aoPow;        // AO exponent (1 = as authored)
    float fillDir;      // 0 = uniform fill, 1 = fill from the front right only (pbr.frag)
    float contrast;     // pre-curve contrast about 0.18 (0 = none)
    float wallGain;     // backdrop wall luminance, linear (1 = as authored)
};

struct ModelRenderer {
    bool init(VkInstance instance,
              VkPhysicalDevice physicalDevice,
              VkDevice device,
              VkQueue queue,
              uint32_t queueFamilyIndex,
              uint32_t renderWidth,
              uint32_t renderHeight);

    // Render scale: each view is drawn at this fraction of its rect's width and height,
    // into a corner of the internal targets, and the copy into the swapchain scales it up
    // (linear filter). Only what renderEye() draws: the HUD and the Library are other
    // layers. 1 = every pixel, the default. Nothing is re-created on a change. A
    // beginFrame()/endFrame() bracket keeps the scale it began with, so all of a
    // frame's views agree. DXR_MODELVIEWER_RENDER_SCALE (debug.dxr.mv.scale), read at
    // init(), wins over it.
    void  setRenderScale(float scale);
    float renderScale() const {
        return captureFull_ ? 1.0f : renderScaleForced_ > 0.0f ? renderScaleForced_ : renderScale_;
    }
    bool  renderScaleForced() const { return renderScaleForced_ > 0.0f; }

    // Default MSAA level when DXR_MODELVIEWER_MSAA is unset (1, 2, 4 or 8).
    // Call before init(). The Android app lowers it to 2: 4x puts an Adreno 740
    // tablet over the frame budget; the knob still wins.
    void setDefaultMsaa(uint32_t n) { defaultMsaa_ = n; }

    // Share what a second renderer would otherwise make again from `source`, an
    // initialised renderer on the same device and queue:
    //  - its pipeline cache: this renderer's pipelines are the source's, so the driver
    //    returns what it already compiled instead of compiling them again;
    //  - its image-based lighting (BRDF and sheen tables, irradiance and prefiltered
    //    cubes), by a GPU copy instead of a bake. Every later bake (setEnvironment, a
    //    lighting mode that swaps the room in) copies too while the source's environment
    //    is the one this renderer would bake, and bakes otherwise.
    // Call before init(); `source` must outlive this renderer (its cache is borrowed). The
    // Library's offscreen picture renderer uses it (thumbnail_backfill.cpp).
    void setShareSource(const ModelRenderer* source) { shareSource_ = source; }

    // Load synchronously: prepareModel() + adoptModel() in one call, on the render
    // thread. An .hdr goes to setEnvironment(). Kept for the MCP tool, deterministic
    // runs and tests; the legs load through ModelLoadQueue (model_load_queue.h).
    bool loadModel(const char* gltfPath);
    bool loadDebugModel();

    // ── Loading in two halves (model_load_queue.h) ───────────────────────────
    // 1. prepareModel(), ANY thread: read, parse, decode the textures and do every
    //    CPU derivation finalize needs (surface statistics, the animated framing
    //    box, the backdrop tint, the ray-cast BVH), into a ModelPrepared that
    //    touches no Vulkan object. `config` is prepareConfig() of the renderer
    //    that will adopt it, taken on the render thread. Null on failure. `control`
    //    (optional): cancel + decoded-texture budget (model_loader.h).
    // 2. beginAdopt() + adoptStep(), render thread, outside beginFrame/endFrame:
    //    upload into new GPU objects while the old model keeps rendering, at most
    //    `byteBudget` bytes a call (a texture is never split), then swap the new
    //    model in at once. adoptStep: 1 = the new model is on screen, 0 = call again
    //    (next frame), -1 = failed (the old model is untouched). abortAdopt() drops
    //    an adoption in progress; cleanup() does too.
    struct PrepareConfig {
        bool backdropModelTint = true;
        int  backdropMode = 0;
        float backdropRestDepthVH = 1.08f, backdropContrast = 0.05f;
    };
    PrepareConfig prepareConfig() const;
    static std::unique_ptr<struct ModelPrepared> prepareModel(const char* path, const PrepareConfig& config,
                                                              struct ModelLoadControl* control = nullptr);
    bool beginAdopt(std::unique_ptr<struct ModelPrepared> prepared);
    int  adoptStep(uint64_t byteBudget);
    void abortAdopt();
    bool adopting() const { return adopt_ != nullptr; }
    // The next adopted model takes its backdrop tint at once instead of easing to it
    // from the one on screen (an offscreen renderer that captures right away).
    void setBackdropEase(bool ease) { backdropEase_ = ease; }
    // For a second, offscreen renderer that must render like this one (ThumbnailBackfill).
    uint32_t defaultMsaa() const { return defaultMsaa_; }
    VkInstance vkInstance() const { return instance_; }
    bool hasModel() const;
    // Drop the model (GPU and CPU), and any adoption in progress: the renderer is as
    // after init(). Render thread, outside beginFrame()/endFrame().
    void unloadModel();
    // An idle offscreen renderer (ThumbnailBackfill) frees its render targets, the bulk
    // of its memory, and keeps what is slow to make again (pipelines, environment, IBL).
    // restoreTargets() makes them again at w x h (as does the next render at another
    // size). Render thread, outside beginFrame()/endFrame().
    void releaseTargets() { releaseTargets(false); }
    // viewW x viewH: the size of the views to come.
    bool restoreTargets(uint32_t w, uint32_t h, uint32_t viewW, uint32_t viewH) {
        return fitTargets_ ? ensureTargets(w, h, viewW, viewH) : ensureTargets(w, h);
    }
    bool hasTargets() const { return framebuffer_ != VK_NULL_HANDLE; }
    const std::string& modelPath() const;
    uint32_t primitiveCount() const;

    // ── Viewing conditions (issue #70 phase 0) ───────────────────────────────
    // A material comparison against an authoring tool is only meaningful when
    // the environment, the exposure and the tone curve are all pinned and
    // written down. These are the knobs that pin them; the HUD reports the
    // active values so a reference capture is self-documenting.

    // Load an equirectangular HDRI (.hdr / .exr-as-float via stb) as the IBL
    // source and rebake the irradiance + prefiltered cubes from it. Passing
    // nullptr or an empty path reverts to the procedural analytic sky.
    // Rebaking is a handful of blocking fullscreen passes (~100 ms), so call it
    // off the frame loop — at startup or on an explicit user action.
    // Returns false and KEEPS the current environment if the file won't decode.
    bool setEnvironment(const char* hdriPath);
    bool hasHdriEnvironment() const { return envIsHdri_; }
    // Basename of the loaded HDRI, or "analytic sky" when none is set.
    const std::string& environmentName() const { return envName_; }
    // The HDRI file setEnvironment() loaded, or empty (the analytic environment).
    const std::string& environmentPath() const { return envPath_; }

    // Exposure in stops; the shader multiplies linear radiance by 2^EV.
    void  setExposureEV(float ev);
    float exposureEV() const { return exposureEV_; }

    enum class ToneCurve { Clamp = 0, PbrNeutral = 1, Aces = 2 };
    // Default is PbrNeutral — it preserves authored hue/saturation up to the
    // knee, which is what a "does this material look like it did in the
    // authoring tool" comparison needs. See shaders/tonemap.glsl.
    void      setToneCurve(ToneCurve c);
    ToneCurve toneCurve() const { return toneCurve_; }
    void      cycleToneCurve();
    const char* toneCurveName() const;

    // ── Lighting mode (undocked-page parity) ─────────────────────────────────
    // Sky    the analytic procedural sky as an IBL environment plus one key
    //        light. The viewer's own look; unchanged.
    // Studio the three-point directional rig + hemisphere ambient the DisplayXR
    //        storefront's inline-3D tile lights the SAME asset with (three.js
    //        addStudioLights), with the sky IBL knocked down to a residual and
    //        no tone curve — so a model undocked from a page (displayxr-view:)
    //        keeps the materials it had in the tile. Metal is the case that
    //        makes this visible: crisp specular highlights off three lights
    //        read as metal, a smooth sky reflection reads as matte.
    // Room   the storefront page's CURRENT default: three.js RoomEnvironment
    //        baked to a PMREM and used as the whole light source - no punctual
    //        lights at all, NoToneMapping. Emulated analytically into this
    //        viewer's own IBL bake (shaders/room.glsl), so the same panel
    //        reflections travel across a metal body as the page shows.
    // None   no lights at all; the IBL ambient only.
    //
    // The GRADING is part of the mode, not an independent knob — see
    // setLightingMode() — so switching modes re-pins exposure + tone curve.
    // NoLights, not `None`: <X11/X.h> defines `None` as a macro (0L), and this
    // header is compiled on desktop Linux through the xlib window binding. The
    // CLI/protocol token stays "none" - only the enumerator is spelled around it.
    // Room is appended rather than inserted: the values are not persisted, but
    // a mode is quoted by NAME everywhere it is user-visible, and renumbering
    // Studio/NoLights would silently rewrite any hand-set integer in a capture
    // script. Cycle order is sky -> studio -> room -> none (see
    // cycleLightingMode), which is not the enumerator order.
    // Scene lights the model with the lights the FILE carries (ModelData::lights;
    // USD UsdLux, glTF KHR_lights_punctual) and dims the sky to a neutral fill.
    // A model that carries lights selects it on load; one that does not leaves
    // it for Sky. It is in the L cycle only while such a model is loaded.
    enum class LightingMode { Sky = 0, Studio = 1, NoLights = 2, Room = 3, Scene = 4 };

    // ── Backdrop (docs/backdrop.md) ──────────────────────────────────────────
    // What the opaque background is. Wall = a soft, display-fixed wall a little
    // behind the glass, tinted from the model's average colour: it gives the
    // model a room to stand in and a lit, low-contrast surround. Sky = the
    // blurred environment at infinity (the look before the wall existed).
    // There is deliberately no "off": the background is never black.
    // The wall is drawn only where it has a meaning: opaque mode, a scene
    // transform set (turntable legs), no loaded HDRI, not LightingMode::Scene.
    // Everywhere else the sky is drawn, as before.
    enum class BackdropMode { Wall = 0, Sky = 1 };
    void         setBackdropMode(BackdropMode m) { backdropMode_ = m; }
    BackdropMode backdropMode() const { return backdropMode_; }
    void         setLightingMode(LightingMode m);
    LightingMode lightingMode() const { return lightingMode_; }
    const char*  lightingModeName() const;
    void         cycleLightingMode();
    // "studio" / "sky" / "room" / "none" (the LaunchArgs::env vocabulary) -> a mode.
    // Returns false for anything else, leaving `out` untouched.
    static bool  parseLightingMode(const std::string& env, LightingMode& out);
    // The mode DXR_MODELVIEWER_LIGHTING pinned at init, if it named a valid one.
    // A pin survives the platform's startup default (the caller applies it in
    // place of that default; an explicit --env still wins) and stops a model
    // load from switching to Scene because the file carries lights.
    bool         lightingPinned(LightingMode& out) const {
        if (lightingPinned_) out = lightingPin_;
        return lightingPinned_;
    }

    // Rasterisation samples actually in use (1 when the device or the
    // DXR_MODELVIEWER_MSAA override asked for no multisampling). Surfaced so
    // the platform layer can put it in the log - an AA claim that cannot be
    // read back is not a measurement.
    uint32_t sampleCount() const { return (uint32_t)samples_; }

    // Extensions the loaded asset declares that this renderer doesn't implement
    // (issue #70). Non-empty means the model on screen differs from what its
    // author saw — the affected materials fall back to their base
    // metallic-roughness layer. Surfaced in the HUD so the difference is never
    // silently attributed to the renderer or the display.
    const std::vector<std::string>& unsupportedExtensions() const {
        return unsupportedExtensions_;
    }
    // Cameras the loaded file carries (USD GeomCamera); empty for most assets.
    const std::vector<ModelCamera>& sceneCameras() const { return sceneCameras_; }
    // "clearcoat, sheen, +3 more" — compact enough for a HUD line. Empty string
    // when the asset uses nothing we lack. Strips the "KHR_materials_" prefix.
    std::string unsupportedExtensionsSummary(size_t maxNamed = 2) const;

    // Advance the active animation clip by dtSeconds and refresh per-primitive
    // model matrices. No-op (static fast-path) when the model has no animation.
    // Call once per frame, before renderEye. Frozen while paused (the pose is
    // still recomputed, so a clip switch / pause shows the correct frame).
    void updateAnimation(float dtSeconds);

    // ── Playback control (Phase 4). All no-op without animations. ────────────
    void setActiveAnimation(int index);   // clamps/wraps; resets time + bind pose; a hard cut
    //! setActiveAnimation, but the pose eases from the one on screen to the new
    //! clip over `seconds` of playback, and the rig anchor eases with it instead
    //! of snapping. While paused nothing would play the blend: a hard cut.
    void crossfadeToAnimation(int index, float seconds);
    void togglePaused();
    bool isPaused() const { return paused_; }
    bool hasAnimations() const { return !animations_.empty(); }
    // Fills the active clip's status for the HUD; false when the model has no
    // clips. name = clip name, or "Clip <i>" when the glTF clip is unnamed.
    bool getPlaybackInfo(std::string& name, int& index, int& count,
                         float& time, float& duration, bool& playing) const;
    // ── Agent-facing read/seek accessors (XR_DXR_mcp_tools adoption). ───────
    int  animationCount() const { return (int)animations_.size(); }
    int  activeAnimation() const { return activeAnim_; }
    void setPaused(bool p) { paused_ = p; }
    // Clip name + duration by index; the name falls back to "Clip <i>" exactly
    // like getPlaybackInfo so list_animations and the HUD agree.
    bool getAnimationInfo(int index, std::string& name, float& duration) const {
        if (index < 0 || index >= (int)animations_.size()) return false;
        name = animations_[index].name.empty()
            ? ("Clip " + std::to_string(index)) : animations_[index].name;
        duration = animations_[index].duration;
        return true;
    }

    bool getSceneBBox(float outMin[3], float outMax[3]) const;
    bool getRobustSceneBounds(float loPct, float hiPct,
                              float outCenter[3], float outExtent[3]) const;
    //! Robust framing (the default; displayxr-demo-modelviewer#192, mirrors the
    //! web SDK's addModel, displayxr-web#327). From AREA-WEIGHTED surface
    //! samples (bind pose, world space), computed once at load by
    //! dxr::RobustFrameSampler (robust_frame.h): a thin outlier (a
    //! tail, an antenna) carries little area, so it stops dragging the centre,
    //! the screen plane and the scale the way the AABB does.
    //!   outPivot     = (area-weighted median x, AABB centre y, area-weighted
    //!                  median z): the point the turntable turns about
    //!   outScreenPlaneZ = area-weighted 75th-percentile z, +z toward the
    //!                  viewer: the depth on the glass when the screen plane is
    //!                  fixed at load (DXR_MODELVIEWER_SHIFT_ANGLE=off). By
    //!                  default the plane follows the turn, measured on
    //!                  getDepthPoints() (common/model_orbit.h)
    //!   outFitExtent = per-axis 1st-99th percentile, but never so small that
    //!                  the full AABB measured about the pivot exceeds 90% of
    //!                  the viewport once the fit scales to `fill`
    //! Returns false when the model has no usable surface (callers keep the box).
    bool getCenteringFrame(float fill, float outPivot[3], float outFitExtent[3],
                           float* outScreenPlaneZ) const;
    //! The model's turn radii about the getCenteringFrame pivot's vertical
    //! axis (common/model_fit.h, the portrait rule): `outR99` = 99th percentile
    //! of the surface's horizontal distance from the pivot (area-weighted,
    //! bind pose), `outRMax` = the farthest vertex (swept over the clip for an
    //! animated model). Twice either is the canvas width the model sweeps as it
    //! turns, which the box diagonal hypot(W, D) overstates for anything that
    //! is not a box. False when getCenteringFrame is.
    bool getTurnRadii(float* outR99, float* outRMax) const;
    //! The points the screen plane is measured on (common/model_orbit.h,
    //! ScreenPlane): the first dxr::kRobustDepthPoints area-weighted surface
    //! samples in draw order, packed xyz, bind pose, in the space of the
    //! getCenteringFrame pivot. Empty when getCenteringFrame is false.
    const std::vector<float>& getDepthPoints() const { return depthPts_; }
    // Smoothed world-space centroid of the active skeleton (mean joint
    // position), updated by updateAnimation. Lets the platform bind the
    // display rig to a moving/skinned subject so it stays centered + at the
    // ZDP. Returns false for static / non-skinned models (no binding).
    bool getAnimatedAnchor(float out[3]) const;
    bool pickSurface(const float rayOrigin[3], const float rayDir[3],
                     float hitPos[3], float maxDistance = 100.0f) const;
    //! Nearest surface along origin + t * dir (world space = the locate space
    //! under XR_DXR_view_rig), following the CURRENT animated pose: node
    //! animation exactly, skinning rigidly per dominant joint, morph targets
    //! not at all (model_raycast.h). The depth source of the depth-aware
    //! cursor (XR_DXR_cursor_depth). Cheap: per-cluster BVH, no allocation.
    bool raycast(const float origin[3], const float dir[3], float& tOut) const {
        if (modelHidden_) return false;  // the cursor must not rest on what is not drawn
        if (!sceneXfSet_) return raycaster_.raycast(origin, dir, tOut);
        // Locate space -> model space through S⁻¹. `dir` is not renormalised,
        // so t stays in the caller's (locate-space) units.
        float o[3], d[3];
        sceneToModelPoint(origin, o);
        sceneToModelVector(dir, d);
        return raycaster_.raycast(o, d, tOut);
    }

    // ── Scene transform (turntable orbit + zoom; common/model_orbit.h) ───────
    // Column-major 4x4 mapping MODEL space -> the locate space the views (and
    // the overlay hook) are in. Applied to every model draw, the skybox and
    // raycast(); never to the overlay. Identity until set.
    void setSceneTransform(const float m[16]);
    void clearSceneTransform() { sceneXfSet_ = false; }
    bool hasSceneTransform() const { return sceneXfSet_; }
    const float* sceneTransform() const { return sceneXf_; }
    //! Turntable with a world-fixed environment: S moves the geometry only
    //! (every lighting mode but Scene, whose lights are the asset's own).
    bool turntableGeometry() const { return sceneXfSet_ && lightingMode_ != LightingMode::Scene; }
    //! Locate-space point / vector -> model space (S⁻¹). Identity when unset.
    void sceneToModelPoint(const float in[3], float out[3]) const;
    void sceneToModelVector(const float in[3], float out[3]) const;
    float findBestYaw(const float displayCenter[3],
                      const float viewerOffsetLocal[3],
                      uint32_t numCandidates = 8) const;

    // ── Frame-batched submission (#168) ──────────────────────────────────────
    //
    // By default every renderEye() records into a command buffer, submits it
    // and waits for it — one CPU<->GPU round trip per view, with the CPU idle
    // while the GPU draws and the GPU idle while the CPU records. That is the
    // behaviour the desktop legs still get.
    //
    // A caller that brackets its views with beginFrame()/endFrame() instead
    // gets ONE command buffer for all of the frame's views, submitted once at
    // endFrame() and NOT waited on. The ring allows up to kFramesInFlight
    // frames on the GPU while the CPU builds the next one — once the runtime
    // stops ending xrEndFrame with vkQueueWaitIdle on the app queue; until
    // then at most one slot is ever pending. Command buffers, fences and the
    // per-view camera UBOs are a fixed ring reused frame after frame (no
    // per-view vkAllocateCommandBuffers/vkFreeCommandBuffers, which on Adreno
    // allocates and zeroes fresh GPU memory every time). Call endFrame() BEFORE
    // releasing the swapchain image: the runtime composes on the same queue,
    // and the barriers each view records on the swapchain image (chained with
    // the runtime's) are what make its writes visible to that read.
    //
    // Paths that read GPU results back on the CPU (the facing probe, the
    // coverage mask) or rewrite a model-wide host-visible buffer (skinning,
    // morph targets, scene-light shadow UBOs) still wait, exactly where they
    // need to — so they stay correct, they just do not pipeline.
    void beginFrame();
    void endFrame();

    void renderEye(VkImage swapchainImage,
                   VkFormat swapchainFormat,
                   uint32_t imageWidth,
                   uint32_t imageHeight,
                   uint32_t viewportX,
                   uint32_t viewportY,
                   uint32_t viewportWidth,
                   uint32_t viewportHeight,
                   const float viewMatrix[16],
                   const float projMatrix[16],
                   bool transparentBg = false,
                   float clipFarViewSpace = 0.0f,
                   //! This eye's projection built with an UNRESTRICTED far plane
                   //! (same fov, same near, far = ez + 1000·vH — what
                   //! dxr::ResolveClipPlanes returns for farOffsetVH = 1000).
                   //! The coverage pass projects with THIS, never with
                   //! projMatrix — see the coverage block below for why the
                   //! rasterizer's own far clip is the second clip #128 missed.
                   //! nullptr = "same as projMatrix", for callers whose real
                   //! far plane is already unrestricted (opaque-only paths)
                   //! and which never arm the mask.
                   const float projUnclipped[16] = nullptr);

    // ── Unclipped-silhouette coverage (#127 / displayxr-runtime#1470) ────────
    //
    // The `XR_DXR_depth_budget` content mask must describe the silhouette the
    // content WOULD have at an unrestricted rear budget. The rendered alpha
    // cannot: pbr.frag discards everything past `clipFarViewSpace`, so a mask
    // derived from it is a function of the budget the runtime published, and
    // the two feed each other into a ~0.6-1.1 s open/close oscillation
    // whenever the model straddles a text/blank border (runtime#1470).
    //
    // So the mask gets its own source. `beginContentMaskFrame(true)` arms a
    // coverage-only pass — same vertex shader, same skinning, same push
    // constants, same VIEW, into a small R8 target with
    // shaders/coverage.frag, which has no far-clip discard because it has no
    // code at all. Each following renderEye() unions its view's silhouette
    // into the accumulator, so after the frame's views are rendered
    // contentMaskCoverage() is the union-over-views UNCLIPPED silhouette,
    // ready for dxr::ContentMaskFromCoverage(). The click-through window
    // region keeps using the rendered (clipped) alpha — that one IS a visual
    // clip and must stay one.
    //
    // Costs one extra draw of the model's index buffer per view at
    // kContentMaskCovW x kContentMaskCovH with an empty fragment shader, and
    // one ~36 KB readback per view on the submit renderEye already waits on.
    // Disabled by default; only the transparent/borderless leg arms it.
    //
    // THERE WERE TWO CLIPS (#127 follow-up). Removing pbr.frag's discard fixed
    // only the fragment one. The GPU's fixed-function clip (NDC z > 1) removes
    // the rear half of the model before a fragment shader runs at all, and the
    // coverage pass inherited it by reusing the eye's REAL projection — whose
    // far plane IS the published rear budget (ez + farOffsetVH·vH, straight out
    // of dxr::ResolveClipPlanes). So the mask stayed a function of the budget
    // and kept oscillating against it. The pass therefore gets its OWN set-0
    // uniform buffer holding `projUnclipped * view`, written per view beside
    // the real one; nothing else about it differs (same view matrix, same
    // near plane, same viewport/scissor, no CPU-side frustum cull anywhere in
    // this renderer). depthClampEnable was rejected as the fix: it is an
    // optional device feature, and clamping to the far plane is not the same
    // artefact as "the silhouette it would have at an unrestricted budget".

    //! Coverage raster dimensions. Fixed, not aspect-matched to the viewport:
    //! the grid is mapped onto the window's client rect by normalised position
    //! (dxr::ContentMaskFromCoverage), so a different aspect is a pure linear
    //! stretch of the sampling lattice, not a displacement of the silhouette —
    //! and the runtime dilates the mask by its own disparity band before it
    //! measures anything, which is far coarser than the difference.
    static constexpr uint32_t kContentMaskCovW = 256;
    static constexpr uint32_t kContentMaskCovH = 144;

    //! Arm (or disarm) the coverage pass and clear the accumulator. Call once
    //! per frame BEFORE the frame's renderEye() calls.
    void beginContentMaskFrame(bool enable);

    //! glTF alphaMode BLEND: sort the frame's BLEND primitives back to front
    //! ONCE, from the centre of these views (mean eye, mean forward), so every
    //! view draws them in the same order; per-view orders that disagree flicker
    //! between the eyes of a 3D display. The same world->view matrices renderEye
    //! gets. Call once per frame BEFORE the frame's renderEye() calls, after the
    //! animation update; the order holds until the next call. A renderer that is
    //! never given one (an offscreen capture) sorts from each renderEye's view.
    void setBlendSortViews(const float* const* viewMatrices, uint32_t count);

    //! The union-over-views unclipped coverage for the last armed frame: one
    //! byte per texel, nonzero = covered, row-major, top-left origin, tightly
    //! packed at kContentMaskCovW x kContentMaskCovH. nullptr when the pass is
    //! disarmed, unavailable (creation failed), or no view has been rendered
    //! into it yet. Valid until the next beginContentMaskFrame().
    const uint8_t* contentMaskCoverage() const;

    // ── Overlay hook (hand mesh, …) ──────────────────────────────────────────
    // Called by renderEye() for every view, INSIDE the renderer's render pass
    // after the last model draw (so it sorts after the opaque model and can
    // depth-test against it), with the view's matrices and whether the colour
    // attachment holds sRGB-ENCODED bytes (a UNORM swapchain: the shader must
    // encode, as pbr.frag does) or linear (an sRGB swapchain: the blit
    // encodes). Dynamic viewport/scissor are already set for the view's tile.
    // A pipeline for it is built against renderPass() with sampleCountFlag()
    // samples and overlayColorAttachmentCount() colour attachments.
    using OverlayDrawFn = std::function<void(VkCommandBuffer cmd, const float viewMatrix[16],
                                             const float projMatrix[16], bool encodeSrgb)>;
    void setOverlayDraw(OverlayDrawFn fn) { overlayDraw_ = std::move(fn); }
    // ── Offscreen captures (browser/model_thumbnail.h) ───────────────────────
    // What a caller needs to render the loaded model into an image of its own
    // with renderEye() between frames, then put the viewer back as it was.
    VkDevice device() const { return device_; }
    VkPhysicalDevice physicalDevice() const { return physDevice_; }
    VkQueue queue() const { return queue_; }
    uint32_t queueFamily() const { return queueFamily_; }
    //! The internal targets' size: an image at least this big renders without
    //! recreating them (renderEye sizes them to the image it is given).
    void targetExtent(uint32_t& w, uint32_t& h) const { w = width_; h = height_; }
    //! Every pixel, whatever the render scale: a capture is kept, the scale is the screen's.
    void setCaptureFullScale(bool on) { captureFull_ = on; }
    //! Draw the overlay hook (hands) or not; a capture shows the model alone.
    void setOverlayEnabled(bool on) { overlayEnabled_ = on; }
    //! Leave the loaded model out of the picture: renderEye() still draws the
    //! backdrop, the lighting's sky and the overlay, but no primitive, no shadow and
    //! no coverage, and raycast() hits nothing. The model stays loaded, so showing it
    //! again costs nothing. ModelLoadQueue sets it while another model loads.
    void setModelHidden(bool hidden) { modelHidden_ = hidden; }
    bool modelHidden() const { return modelHidden_; }
    //! The playhead, and a pose at any clip and time: sets the clip, poses it
    //! at `time` and keeps the paused state. A capture poses clip 0 at 0 s
    //! (the opening pose), renders, and poses the saved state back.
    float animationTime() const { return animTime_; }
    void poseAnimation(int clip, float time);
    VkRenderPass renderPass() const { return renderPass_; }
    VkSampleCountFlagBits sampleCountFlag() const { return samples_; }
    static constexpr uint32_t overlayColorAttachmentCount() { return 2; }

    void cleanup();
    ~ModelRenderer();

private:
    OverlayDrawFn overlayDraw_;
    bool overlayEnabled_ = true;
    float sceneXf_[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float sceneInv_[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    bool  sceneXfSet_ = false;

    // Push-constant block (must match shaders/pbr.{vert,frag}). 112 bytes.
    struct PushBlock {
        float model[16];
        float baseColorFactor[4];
        float mrParams[4];   // x=metallic, y=roughness, z=isSkinned(0/1), w=jointBase
        float emissive[4];   // rgb, w = index into the material-extension SSBO
    };

    // Per-material KHR_materials_* factors (set 0, binding 1; std430).
    //
    // These live in an SSBO rather than push constants because they don't fit:
    // the push block is already 112 of the 128 bytes Vulkan guarantees, and the
    // tier-1 extensions alone need ~18 floats. Indexing by material (passed in
    // PushBlock::emissive[3]) keeps it to one buffer and one binding no matter
    // how many extensions land later.
    //
    // Packing is dictated by std430 vec4 alignment: MV_MAT_VEC4S named lanes
    // followed by two MV_TEX_SLOTS-long vec4 arrays. Both counts come from
    // shaders/material_slots.glsl, which pbr.frag includes too, and the
    // static_assert below pins sizeof() to them — the layout is the ABI between
    // this struct and the shader, and #81 is what happens when it drifts.
    struct MaterialExtGpu {
        float p0[4];   // ior, specularFactor, clearcoatFactor, clearcoatRoughness
        float p1[4];   // specularColorFactor.rgb, sheenRoughness
        float p2[4];   // sheenColorFactor.rgb, emissiveStrength
        float p3[4];   // anisotropyStrength, anisotropyRotation, iridescenceFactor, iridescenceIor
        float p4[4];   // iridescenceThicknessMin/Max, transmissionFactor, volumeThickness
        float p5[4];   // attenuationColor.rgb, attenuationDistance (0 = none)
        float p6[4];   // scatterStrength, scatterAnisotropy (KHR_materials_scatter),
                       // diffuseRoughness (KHR_materials_diffuse_roughness),
                       // fuzzFactor (KHR_materials_fuzz)
        float p7[4];   // multiscatterColor.rgb, hasFuzz (0/1)
        float p8[4];   // coatIor, coatDarkening, coatAnisoStrength, coatAnisoRotation
        float p9[4];   // coatColor.rgb, hasCoat (0/1)   (KHR_materials_coat)
        float p10[4];  // alphaMode (0/1/2), alphaCutoff, MSAA samples, -   (glTF alphaMode;
                       // also read by shaders/shadow_alpha.frag as p[10])
        // KHR_texture_transform, one entry per MaterialTexSlot:
        //   uvXf[i] = (offset.x, offset.y, scale.x, scale.y),  uvRot[i].x = radians
        //   uvRot[i].y = 1 when a real texture is bound in slot i (pbr.frag slotBound)
        // Identity (0,0,1,1 / 0) unless the asset supplied a transform.
        // MV_TEX_SLOTS, not MTS_COUNT/MTEX_COUNT: the shader spells the length
        // the same way, out of the same file. The enums are asserted equal to it
        // below, so all three move together or nothing compiles.
        float uvXf[MV_TEX_SLOTS][4];
        float uvRot[MV_TEX_SLOTS][4];
    };
    static_assert(sizeof(MaterialExtGpu) == 16 * (MV_MAT_VEC4S + 2 * MV_TEX_SLOTS),
                  "MaterialExtGpu no longer matches the std430 layout MatExt "
                  "declares in shaders/pbr.frag. uploadMaterialExtensions() "
                  "memcpys an array of these, so sizeof() IS the stride the "
                  "shader indexes by: if they disagree, material 0 still reads "
                  "correctly and every later material reads from the wrong "
                  "offset. That is issue #81's signature. Either a lane was "
                  "added without bumping MV_MAT_VEC4S, or the compiler inserted "
                  "padding this struct is not allowed to have.");
    // Set-0 uniform buffer (must match shaders/pbr.{vert,frag} + skybox.frag).
    struct UniformBlock {
        float viewProj[16];
        float view[16];        // Z-forward-adjusted view, for the foreground clip
        float cameraPos[4];
        float lightDir[4];     // .xyz = light direction, .w = clipFar (view-space; 0=off)
        float invViewProj[16]; // inverse(viewProj), for the skybox ray reconstruction
        // Turntable (common/model_orbit.h): model -> world for the scene GEOMETRY
        // only. The camera, the sky, the IBL and every light stay in the world
        // frame, so turning the model never turns the environment. Identity
        // when no scene transform is set.
        float scene[16];
        // Every lane below has an owner. There are no spare lanes in this
        // block: #98 lost a device round to a probe that rode viewport.z on
        // the belief that it was padding — updateUniforms() overwrote it a few
        // lines later and the "probe" readback decoded the ordinary shaded
        // image. Before borrowing a lane, grep updateUniforms() AND the
        // shaders for it. Owners of every .w / partial lane today:
        //   cameraPos.w  = shader sRGB-encode flag (1 = UNORM swapchain)
        //   lightDir.w   = foreground clip, view-space far (0 = off)
        //   tone.w       = probe SELECT (0 none, 1 transmission #75, 2 facing #98)
        //   viewport.zw  = DXR_MODELVIEWER_KULLA_CONTY / _COAT_SPEC_HEMI
        //   studio.xyzw, studioFill.w, studioRim.w = the Studio rig
        //   hemiSky.w    = 1 forces every material texture tap (DXR_MODELVIEWER_EXTTEX)
        //   hemiGround.w = 1: opaque output alpha (forceOpaqueAlpha_; pbr.frag)
        float tone[4];         // x=exposure (2^EV), y=curve id, z=directional-light scale,
                               // w=probe select (0 = normal shading; see above)
        // The internal colour target is the size of the whole SWAPCHAIN IMAGE,
        // but each eye renders into only the top-left viewport of it. Scene-
        // colour sampling (transmission) therefore has to scale clip-space UVs
        // by the viewport's fraction of the image, or it reads past the region
        // that was actually rendered. x,y = viewport/image ratio;
        // z = DXR_MODELVIEWER_KULLA_CONTY, w = DXR_MODELVIEWER_COAT_SPEC_HEMI.
        float viewport[4];
        // ── Studio rig; mirrors the tail of pbr.frag's UBO. Zero (and dead in
        // the shader) in every mode but Studio.
        float studio[4];      // x=on, y=key intensity, z=hemi intensity, w=IBL scale
        float studioFill[4];  // xyz = world dir TO the light, w = intensity
        float studioRim[4];
        float hemiSky[4];     // rgb linear
        float hemiGround[4];  // rgb linear, w = opaque output alpha flag
        // ── Scene lights (LightingMode::Scene); layout in shaders/scene_lights.glsl.
        float sceneInfo[4];   // x = light count, y = Scene on, z = ambient scale,
                              // w = calibration: renderer radiance per unit of J/d^2
        float sceneLights[MV_MAX_SCENE_LIGHTS * MV_SCENE_LIGHT_VEC4S * 4];
        // ── Backdrop wall (skybox.frag only; docs/backdrop.md). World = the
        // locate space, where the display plane is z = 0.
        float backdrop[4];       // x = 1 wall / 0 sky, y = wall depth behind the glass,
                                 // z = 1 / mottle feature period, w = mottle amplitude
        float backdropTint[4];   // OKLab L, a, b of the light pool's centre; w = 1 / (2 sigma^2)
        float backdropCentre[4]; // xy = centre of the canvas on the display plane; z = wall gain; w unused
        // ── Sky rig (LightingMode::Sky; kSky* in model_renderer.cpp) ────────
        float headlight[4];      // xyz = world dir TO the light, w = intensity (0 = off)
        float skyRig[4];         // x = IBL diffuse scale, y = IBL specular scale (1/1
                                 // outside Sky), z = hemisphere ambient intensity,
                                 // w = 1: Leia Viewer reference shading (debug)
        float skyRig2[4];        // x = headlight specular scale (1 = full lobe),
                                 // y = AO exponent (1 = as authored), z = fill
                                 // directionality (0 = uniform hemisphere), w =
                                 // pre-curve contrast about mid-grey (0 = none)
        float render[4];         // x = log2(render scale), <= 0: keeps the blur behind
                                 // glass the same size on screen; yzw unused
    };

    bool createRenderTargets();
    void releaseTargets(bool keepSceneCopy);
    bool ensureFittedTargets(uint32_t imageW, uint32_t imageH, uint32_t outW, uint32_t outH,
                             bool firstView);
    // fitW x fitH: the attachments' size when it is not the image's (fitTargets_).
    bool ensureTargets(uint32_t w, uint32_t h, uint32_t fitW = 0, uint32_t fitH = 0);   // (re)create color+depth+framebuffer at this size
    // Pick samples_ once, at init: defaultMsaa_ (4x unless the app lowered it)
    // if the device supports it for all three attachment formats, else a lower
    // level. DXR_MODELVIEWER_MSAA=<1|2|4|8> overrides.
    void chooseSampleCount();
    // One attachment image + view. Exists because the MSAA attachments need a
    // sample count and modelCreateImage2D has no parameter for one.
    bool createAttachment(ModelImage& img, uint32_t w, uint32_t h, VkFormat fmt,
                          VkImageUsageFlags usage, VkSampleCountFlagBits samples,
                          VkImageAspectFlags aspect);
    bool createPipeline();
    bool createSamplerAndDefaults();
    bool createIbl();   // BRDF LUT + the env descriptor + the first cube bake
    // Which analytic environment the generation passes should integrate. An
    // HDRI, when one is loaded, outranks both - it is an explicit choice by the
    // person running the viewer, and the lighting mode is not.
    bool envUsesRoom() const { return !envIsHdri_ && lightingMode_ == LightingMode::Room; }
    bool bakeIblCubes();  // (re)generate irradiance + prefiltered cubes from the active environment
    bool createEnvDescriptor();          // set-0 sampler the generation passes read the HDRI from
    void bindEnvEquirect(VkImageView v); // point that descriptor at an image (HDRI or the 1x1 dummy)
    // srgb = true uploads the texels as VK_FORMAT_R8G8B8A8_SRGB, so the sampler
    // decodes the sRGB transfer function BEFORE it filters (and the mip blits
    // average in linear) — glTF 2.0 §3.9.2's "the transfer function SHOULD be
    // decoded before performing linear interpolation". Only for the RGB colour
    // slots (base colour, emissive, and the KHR_materials_* colour textures);
    // alpha is never decoded, on either format.
    ModelImage uploadTexture(const struct ModelTexture& tex, bool srgb = false);
    // uploadTexture in three parts, so a large texture can go up over several frames:
    // the image (all mips, view), then rows [row0, row0 + rows) of mip 0 into one or
    // two images (the sRGB and the linear role share the bytes), then the mip chain.
    ModelImage createTextureImage(uint32_t w, uint32_t h, bool srgb);
    // `staging`: as modelUploadBufferRange's (null = one per call).
    bool uploadTextureRows(ModelImage* const* imgs, int count, const struct ModelTexture& tex,
                           uint32_t row0, uint32_t rows, const ModelBuffer* staging = nullptr);
    bool finishTexture(ModelImage& img);
// Set 1 is one combined-image-sampler per material texture slot: the five core
    // glTF maps plus the texture-driven variants of the KHR_materials_* factors.
    // Passed as an array rather than 13 positional parameters — the order is the
    // binding order, and MaterialTexSlot names it.
    enum MaterialTexSlot {
        MTEX_BASE_COLOR = 0, MTEX_MR, MTEX_NORMAL, MTEX_OCCLUSION, MTEX_EMISSIVE,
        MTEX_CLEARCOAT, MTEX_CLEARCOAT_ROUGH, MTEX_SHEEN_COLOR, MTEX_SHEEN_ROUGH,
        MTEX_SPECULAR, MTEX_SPECULAR_COLOR, MTEX_TRANSMISSION, MTEX_THICKNESS,
        MTEX_SCATTER_STRENGTH, MTEX_MULTISCATTER_COLOR,
        MTEX_COAT_COLOR, MTEX_COAT_ANISOTROPY,
        MTEX_DIFFUSE_ROUGHNESS, MTEX_FUZZ, MTEX_COAT_NORMAL,
        MTEX_COUNT
    };
    static_assert((int)MTEX_COUNT == (int)MTS_COUNT,
                  "MaterialTexSlot must mirror ModelTexSlot: the loader fills "
                  "ModelMaterial::uvXf[] by ModelTexSlot index and the shader reads "
                  "it by binding index, so a divergence silently transforms the "
                  "wrong texture.");
    static_assert((int)MTEX_COUNT == MV_TEX_SLOTS,
                  "MTEX_COUNT and MV_TEX_SLOTS disagree. MV_TEX_SLOTS "
                  "(shaders/material_slots.glsl) is what pbr.frag sizes its UV "
                  "arrays with, so it, not the enum, sets the SSBO stride the "
                  "shader reads. Adding an enumerator without bumping it is "
                  "exactly the drift that produced #81.");

    VkDescriptorSet makeMaterialSet(const VkImageView views[MTEX_COUNT]);
    bool finalizeModel(struct ModelData& md);   // upload geometry+textures, build material sets
    // The CPU half of finalize, on a staging renderer that is never init()ed: fills the
    // model members from `md` and derives everything that needs no GPU.
    void prepareCpu(struct ModelData& md);
    // The swap at the end of an adoption: the staged CPU members and the uploaded GPU
    // objects become the model on screen.
    bool commitAdopt();
    struct AdoptState;
    std::shared_ptr<AdoptState> adopt_;  // shared_ptr: AdoptState is complete only in the .cpp
    bool backdropEase_ = true;
    void beginBackdropEase(const float target[3]);
    // Override the load-time (bind-pose) AABB with one measured from the active
    // animation: sample the clip, skin the verts on the CPU, union the box. The
    // bind pose lives in mesh space, which a re-orienting skeleton (e.g. a Z-up
    // mesh stood up Y-up) renders very differently — so the bind box gives the
    // wrong height/center for the fit. No-op when there's no active clip.
    void recomputeAnimatedBounds(const std::vector<ModelVertex>& verts,
                                 const std::vector<uint32_t>& indices);
    // Re-blend morphed primitives (base + Σ weightᵢ·deltaᵢ) into the host-visible
    // vertex buffer using each owning node's current weights. No-op without morph.
    // trackAnchor → also accumulate the morphed verts' world centroid (rig bind).
    void blendMorphs(bool trackAnchor = false);
    //! Build the set-0 UniformBlock for this view/projection and upload it.
    //! `dst` = nullptr writes the main camera UBO (uniformBuffer_); pass a
    //! different host-visible buffer to write a second, independently-projected
    //! copy — that is how the coverage pass gets its unrestricted far plane
    //! without disturbing the real pass (both are read by the SAME command
    //! buffer, so they cannot share one buffer).
    void updateUniforms(const float viewMatrix[16], const float projMatrix[16], float clipFar,
                        ModelBuffer *dst = nullptr);
    void cleanupModel();

    // ── Core Vulkan handles (not owned, from OpenXR runtime) ─────────────
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool cmdPool_ = VK_NULL_HANDLE;
    uint32_t queueFamily_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    // width_ x height_ is the size of the image drawn into, and of the scene copy glass
    // reads. The attachments are targetW_ x targetH_: one view at render scale 1, so that
    // the render area is the whole of them. DXR_MODELVIEWER_FITTARGETS=0 /
    // debug.dxr.mv.fittargets 0 makes them the size of the image, as before.
    uint32_t targetW_ = 0;
    uint32_t targetH_ = 0;
    bool     fitTargets_ = true;
    bool     targetsFitted_ = false;
    // See ensureFittedTargets(): the largest view of this frame and of the last one, and
    // for how many steady frames the targets have been larger than that.
    static constexpr uint32_t kLooseFrames = 30;
    uint32_t frameViewW_ = 0, frameViewH_ = 0;
    uint32_t lastViewW_ = 0, lastViewH_ = 0;
    uint32_t looseFrames_ = 0;
    uint32_t fitFrames_ = kLooseFrames, fitGrownAt_ = 0;   // the first size is exact
    uint32_t vpWidth_ = 0;    // current eye's viewport within the target
    uint32_t vpHeight_ = 0;
    float renderScale_ = 1.0f;        // setRenderScale()
    float renderScaleForced_ = 0.0f;  // the knob; 0 = unset
    float frameScale_ = 1.0f;         // what the views being recorded use
    bool  captureFull_ = false;       // setCaptureFullScale()
    bool initialized_ = false;
    bool modelLoaded_ = false;
    bool modelHidden_ = false;   // setModelHidden()
    std::string loadedModelPath_;
    uint32_t numPrimitives_ = 0;

    // True when the swapchain is an sRGB *format* (set per-frame from the
    // swapchainFormat passed to renderEye). The shader gamma-encodes its output
    // ONLY when this is false: a UNORM swapchain (Windows) needs the shader to
    // linear→sRGB encode, while an sRGB swapchain (macOS) gets the encode for
    // free from the blit's hardware write — encoding in the shader too would
    // double-encode. See pbr.frag / skybox.frag (ubo.cameraPos.w flag).
    bool swapchainIsSrgb_ = false;

    // ── Render targets (internal; blitted to the swapchain viewport) ─────
    VkFormat colorFormat_ = VK_FORMAT_R8G8B8A8_UNORM;
    VkFormat depthFormat_ = VK_FORMAT_D32_SFLOAT;
    // Scene-linear radiance — a SECOND colour attachment written alongside
    // colorImage_ by every pass, holding what the shader had *before*
    // applyToneMapping and the conditional sRGB encode. Transmission samples
    // this, not colorImage_ (issue #75): colorImage_ is display-referred, so
    // compositing it into a pre-tone-map `color` sent the transmitted light
    // through the curve twice and — on a UNORM swapchain — through the sRGB
    // encode twice, which is what washed the glass out.
    //
    // 16F, not a packed small float: the acceptance test for #75 requires a
    // transmissive surface to reproduce the pixels behind it to within 1/255,
    // and B10G11R11_UFLOAT's ~6-bit mantissa (relative error ~1.5%) cannot
    // meet that. R16G16B16A16_SFLOAT is ~0.05% and is a Vulkan mandatory
    // format for every feature this needs (colour attachment, blit src/dst,
    // linear-filtered sampling), so no capability fallback is required.
    VkFormat sceneLinearFormat_ = VK_FORMAT_R16G16B16A16_SFLOAT;
    ModelImage colorImage_;
    ModelImage sceneLinearImage_;
    ModelImage depthImage_;

    // ── MSAA (issue #113) ────────────────────────────────────────────────────
    // The page this viewer undocks from renders with `antialias: true`; the
    // viewer rasterised at 1 sample, so its edges were visibly stepped beside
    // the page's. When samples_ > 1 the two colour attachments and the depth
    // buffer above are joined by multisampled twins that the subpass RESOLVES
    // into them, so colorImage_ / sceneLinearImage_ keep their single-sample
    // identity and every consumer downstream - the per-eye blit, the
    // transmission capture, the mip chain - is untouched.
    //
    // Note what this cannot fix: the display processor hard-masks the
    // SILHOUETTE alpha to 0/1, so a transparent window's outline against the
    // desktop stays hard however many samples are taken. Internal edges and
    // texture detail are what improve.
    VkSampleCountFlagBits samples_ = VK_SAMPLE_COUNT_1_BIT;
    uint32_t defaultMsaa_ = 4;   // setDefaultMsaa(); DXR_MODELVIEWER_MSAA overrides
    // ── Tile-memory store discipline (perf/android-gpu-cost) ─────────────────
    // renderPassFast_ is a COMPATIBLE twin of renderPass_ (same formats, same
    // sample counts, same framebuffer and pipelines) whose only difference is
    // the store ops: the multisampled colour pair, the depth buffer and the
    // scene-linear resolve are DONT_CARE, so only colorImage_ (the image the
    // per-view blit reads) is written out. renderPass_ must STORE them only
    // because the transmissive second pass (renderPassLoad_) LOADs them back;
    // a frame without that pass never reads them again. On a tiler (Adreno,
    // Mali, Apple) a STORE writes the whole attachment from tile memory to
    // DRAM — at 4x MSAA that is 4 x (RGBA8 + RGBA16F + D32) = 64 bytes per
    // pixel per view, every frame, for data nobody reads. Measured on the
    // Lume phone at a pinned 680 MHz: 15.5 -> 10.5 ms of GPU per frame, no
    // pixel changes. DXR_MODELVIEWER_TILESTORE=0 / debug.dxr.mv.tilestore 0
    // restores the always-STORE pass (A/B only).
    VkRenderPass renderPassFast_ = VK_NULL_HANDLE;
    // The same discipline for a frame WITH the transmissive second pass, two
    // more compatible twins. renderPassP1Fast_ (pass 1) still stores what pass
    // 2 loads (the multisampled colour and the depth) and the scene-linear
    // image the capture copies, but not the multisampled scene-linear twin
    // (only resolved, never loaded) nor the colour resolve (pass 2's resolve
    // rewrites every pixel of it). renderPassLoadFast_ (pass 2) stores only
    // colorImage_, like renderPassFast_, and loads nothing into the
    // multisampled scene-linear twin: after the capture nobody reads it.
    VkRenderPass renderPassP1Fast_ = VK_NULL_HANDLE;
    VkRenderPass renderPassLoadFast_ = VK_NULL_HANDLE;
    // Pass 1 of a two-pass frame whose pass 2 covers only part of the view
    // (transmission bounds, below): renderPassP1Fast_ plus the colour resolve,
    // because outside pass 2's render area nothing rewrites colorImage_. The
    // same as renderPassP1Fast_ without MSAA.
    VkRenderPass renderPassP1Bound_ = VK_NULL_HANDLE;
    VkExtent2D   pass2Granularity_ = {1, 1};
    bool  fastStore_ = true;
    // A frame without glass takes renderPassFast_ minus the scene-linear attachment and
    // its resolve, which only glass reads. That pass is NOT compatible with renderPass_, so
    // it has its own framebuffer and twins of the pipelines (pbrVariants_ with
    // kPbrNoLinear for the pbr ones). DXR_MODELVIEWER_NOLINEAR=0 /
    // debug.dxr.mv.nolinear 0 keeps the attachment, as before.
    bool  noLinear_ = true;
    int   noLinearLogged_ = -1;    // the path last logged
    VkRenderPass  renderPassNoLinear_ = VK_NULL_HANDLE;
    VkFramebuffer framebufferNoLinear_ = VK_NULL_HANDLE;
    VkPipeline    skyboxNoLinPipeline_ = VK_NULL_HANDLE;
    VkPipeline    prepassNoLinPipe_[2][2] = {};
    VkPipeline    prepassClipNoLinPipe_[2][2] = {};
    // Material slots without a texture are bound to white (the multiplicative
    // identity), so pbr.frag skips their taps (MatExt.uvRot[].y = bound flag).
    // DXR_MODELVIEWER_EXTTEX=1 / debug.dxr.mv.exttex 1 forces every tap (A/B
    // only; rides UniformBlock::hemiSky.w).
    bool  extTexAll_ = false;
    ModelImage colorMsaa_;         // only when samples_ > 1
    ModelImage sceneLinearMsaa_;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    // Second pass over the same attachments with LOAD instead of CLEAR, for the
    // transmissive draws that have to come after the scene-colour capture.
    VkRenderPass renderPassLoad_ = VK_NULL_HANDLE;
    VkFramebuffer framebuffer_ = VK_NULL_HANDLE;

    // ── Unclipped-silhouette coverage pass (#127) ───────────────────────────
    // Created lazily on the first armed frame — an opaque-mode session never
    // pays for it. No depth attachment and no depth test: the artefact wanted
    // is the UNION of where geometry lands, for which occlusion is irrelevant,
    // and leaving depth out removes the only reason this pass would have to
    // track the main pass's sample count or target size.
    VkRenderPass  maskRenderPass_ = VK_NULL_HANDLE;
    VkPipeline    maskPipeline_ = VK_NULL_HANDLE;
    ModelImage    maskImage_;
    VkFramebuffer maskFramebuffer_ = VK_NULL_HANDLE;
    ModelBuffer   maskReadback_;          // host-visible, kCovW*kCovH bytes
    std::vector<uint8_t> maskCoverage_;   // CPU accumulator, OR-ed per view
    // The pass's OWN set-0: same layout as descriptorSet_, but binding 0 points
    // at maskUniform_ instead of uniformBuffer_ — the copy carrying
    // `projUnclipped * view`. Binding 1 (the material-extension SSBO) is
    // mirrored from the main set so the bound set is complete even though
    // coverage.frag never reads it.
    VkDescriptorPool maskDescPool_ = VK_NULL_HANDLE;
    VkDescriptorSet  maskSet_ = VK_NULL_HANDLE;
    ModelBuffer      maskUniform_;
    bool maskArmed_ = false;              // this frame wants the pass
    bool maskFailed_ = false;             // creation failed once; never retry
    bool maskHasView_ = false;            // at least one view accumulated
    // DXR_MODELVIEWER_MASKPASS_TEST=1 — arm the coverage pass unconditionally
    // and log the covered-texel count every ~60 frames. The pass is otherwise
    // reachable only from the Windows transparent/borderless leg, which is the
    // one leg that cannot be exercised on a macOS or Linux box; this makes the
    // Vulkan objects, the draw and the readback testable everywhere the
    // renderer runs at all.
    //
    // It is also a MUTATION test, not just a smoke test. Every armed view is
    // rasterised TWICE: once through the unrestricted projection the pass is
    // supposed to use (count U), and once through an artificially restricted
    // one whose far plane bisects the model's view-space depth range (count R).
    // U must be identical across frames and R must be strictly smaller — if R
    // ever equals U the far plane is not reaching the rasterizer and the test
    // is proving nothing, which is exactly the hole v0.28.5's self-test fell
    // into (clipFar was 0 in every frame it exercised, so both clips were off).
    // Diagnostics only — it changes no output.
    bool maskTestForce_ = false;
    uint32_t maskTestFrames_ = 0;
    VkDescriptorSet maskTestSet_ = VK_NULL_HANDLE;   // set 0 -> maskTestUniform_
    ModelBuffer     maskTestUniform_;
    // U is tracked PER TILE (the eyes see different silhouettes, so a single
    // min/max over all views would read as "varies" for a perfectly invariant
    // pass). maskTestTile_ counts views within the frame; beginContentMaskFrame
    // resets it.
    static constexpr uint32_t kMaskTestTiles = 8;
    uint32_t maskTestTile_ = 0;
    size_t maskTestUMin_[kMaskTestTiles];
    size_t maskTestUMax_[kMaskTestTiles];
    size_t maskTestRMin_ = (size_t)-1, maskTestRMax_ = 0;
    uint32_t maskTestViews_ = 0, maskTestRLtU_ = 0;
    bool ensureMaskPass();
    //! Point the coverage set(s)' binding 1 at the current material-extension
    //! SSBO. Called at creation and again from uploadMaterialExtensions, which
    //! reallocates that buffer on every model load.
    void refreshMaskMaterialBinding();
    void recordMaskPass(VkCommandBuffer cmd, VkDescriptorSet set0);
    void consumeMaskReadback();
    //! Nonzero texels currently in maskReadback_ (the LAST recorded coverage
    //! render), without touching the union accumulator. Test-side only.
    size_t countMaskReadback() const;
    void destroyMaskPass();

    // ── KHR_materials_transmission / _volume (issue #70 phase 2 tier 2) ──────
    // A mipped copy of the opaque pass's colour, which transmissive surfaces
    // refract against. This is the one extension whose cost is architectural
    // rather than shader-local: the copy happens once per renderEye, i.e. once
    // per view tile in the atlas, so it scales with view count — the reason
    // transmission was scoped as its own milestone.
    ModelImage transmissionImage_;
    uint32_t   transmissionMips_ = 1;
    VkSampler  transmissionSampler_ = VK_NULL_HANDLE;
    bool       hasTransmissive_ = false;   // any loaded material transmits
    // glTF alphaMode (model_alpha.h). Per material: the pass it draws in. Per
    // primitive: its local-space bounds centre, the BLEND sort point (skinned
    // primitives: the bind pose). blendPrims_ lists BLEND primitives in file
    // order; blendOrder_ indexes it far to near.
    std::vector<uint8_t>  matDrawClass_;     // modelalpha::DrawClass
    std::vector<float>    primCentre_;       // 3 per primitive
    std::vector<uint32_t> blendPrims_;
    std::vector<uint32_t> blendOrder_;
    bool                  blendSortPinned_ = false;   // setBlendSortViews() was called
    void sortBlend(const float* const* viewMatrices, uint32_t count);
    uint8_t drawClassOf(const ModelPrimitive& p) const;
    // DXR_MODELVIEWER_TRANSMISSION_PROBE=1 — the issue #75 acceptance test.
    // Forces thickness 0 (sample straight behind the fragment) and mip 0, then
    // outputs the sampled scene radiance through the shader's own display
    // transform instead of shading. Every transmissive surface must then
    // reproduce the backdrop behind it and visually vanish; anything else means
    // the sample is in the wrong colour space or the UV mapping is wrong.
    // Reusing the shader's own tone/encode tail is deliberate — a probe with a
    // hand-copied display transform can drift away from the one it is testing.
    bool       transmissionProbe_ = false;
    // Front-face winding for the model pipeline (#98). COUNTER_CLOCKWISE (glTF)
    // on every platform; DXR_MODELVIEWER_FRONT_FACE=cw|ccw, or on Android the
    // property `debug.dxr.mv.frontface`, overrides it at init so a wrong call
    // is undone on a device without a rebuild. See createPipeline().
    VkFrontFace frontFace_ = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    // DXR_MODELVIEWER_FACING_PROBE=1 (desktop env) / `debug.dxr.mv.facingprobe`
    // = 1 (Android property) — the #98 facing measurement. Read ONCE at init;
    // off, the renderer behaves byte-for-byte as without it.
    //
    // When frontFace_ disagrees with the asset's winding, gl_FrontFacing is
    // false on every visible fragment, pbr.frag's two-sided flip inverts N,
    // and the whole scene shades at grazing incidence (materials render as
    // environment mirrors). Two different faults produce that look — a wrong
    // winding constant, or an asset wound against its own normals — and only
    // the probe separates them, because it reports the raw pre-flip normal
    // alongside the shading normal. See pbr.frag for the encoding.
    //
    // On: ubo.tone.w = 2, shading is replaced by that encoding, the sky is
    // skipped, the colour clear is alpha 0 ("no geometry here"), and the FIRST
    // tile is read back whole and its mean logged, 1 frame in
    // kFacingProbeEvery. Mutually exclusive with transmissionProbe_ (same lane).
    bool       facingProbe_ = false;
    // Opaque mode (renderEye's transparentBg false): pbr.frag writes alpha 1
    // instead of the material alpha, so a soft-edged or alpha-textured surface
    // cannot punch a see-through hole in an opaque window. Set per renderEye.
    bool       forceOpaqueAlpha_ = true;
    ModelBuffer facingProbeBuf_;           // host-visible readback staging
    uint32_t   facingProbeFrame_ = 0;      // tile-0 renders since the probe started
    uint32_t   facingProbePixels_ = 0;     // pixels in the pending readback
    static constexpr uint32_t kFacingProbeEvery = 120;
    void readFacingProbe();                // after renderEye's queue idle
    bool createTransmissionTarget(uint32_t w, uint32_t h);
    // plan = nullptr copies and filters the whole view; otherwise only the
    // regions of transbounds::PlanMips (identical values there).
    void captureSceneColor(VkCommandBuffer cmd, uint32_t w, uint32_t h,
                           const transbounds::MipPlan* plan = nullptr);

    // ── Transmission bounds (transmission_bounds.h) ───────────────────────
    // A frame with a transmissive primitive copies + mips the opaque colour
    // and runs a second render pass that reloads the colour and depth
    // attachments. Both used to cover the whole view, so a single small
    // transmissive part (an eye) cost as much as a full-screen glass. Per view,
    // renderEye now bounds the transmissive and BLEND primitives on screen and
    // gives pass 2 that render area + scissor, and copies + filters only the
    // texels transmission can read (refraction reach and roughness mip
    // included). Exact: inside the regions every value is the full path's.
    // Falls back to the whole view when a bound is unknown (a box reaching the
    // eye plane, a skinned primitive with negative weights or no CPU joint
    // matrices, the hand overlay, which draws in pass 2).
    // DXR_MODELVIEWER_TRANS_BOUNDS=0 / debug.dxr.mv.transbounds 0 = whole view.
    struct TbGroup {
        int joint = -1;                    // skin-local joint index; -1 = rigid
        transbounds::Box3 base;            // local box of the vertices it moves
        std::vector<float> dlo, dhi;       // per morph target: delta box (3 each)
    };
    struct TbPrim {
        uint32_t prim = 0;
        bool ok = false;                   // false: no bound (whole view)
        bool samples = false;              // reads the scene copy (transmits)
        float sMin = 1.0f, sMax = 1.0f;    // range of the skin weights' sum
        std::vector<TbGroup> groups;
    };
    bool transBounds_ = true;
    std::vector<TbPrim> tbPrims_;
    uint32_t tbStatFrames_ = 0;            // throttles the coverage log
    double   tbStatDraw_ = 0.0, tbStatCopy_ = 0.0;
    uint32_t tbStatFull_ = 0;
    void buildTransBounds(const std::vector<ModelVertex>& verts, const std::vector<uint32_t>& indices);
    bool transmissionBounds(const float viewModel[16], const float proj[16], uint32_t vpW, uint32_t vpH,
                            transbounds::Rect& draw, transbounds::MipPlan& plan);
    void writeIblSet();                    // (re)write set 2, incl. the transmission image

    // ── Pipeline ──────────────────────────────────────────────────────────
    VkDescriptorSetLayout dsLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    // Four raster variants of the SAME shaders (#99), chosen per primitive in
    // renderEye's drawPrimitive(). The selectors are deliberately NOT in the
    // UBO or the push block — that is the layout-drift hazard #81 was, and
    // cull mode / winding are pipeline state anyway.
    //   pipeline_            CULL_NONE, frontFace_   doubleSided, or cull off
    //   pipelineCull_        CULL_BACK, frontFace_   single-sided (glTF default)
    //   pipelineMirror_      CULL_NONE, flipped      node transform has det < 0
    //   pipelineMirrorCull_  CULL_BACK, flipped      both
    // glTF 3.7.4: a node whose world transform has a negative determinant
    // reverses its primitives' winding, so the front face flips with it.
    // Without the mirror pair, culling would delete a mirrored instance's
    // visible faces, and even unculled, gl_FrontFacing would invert its
    // normals. Skinned primitives are drawn with an identity model matrix and
    // are never classed as mirrored.
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkPipeline pipelineCull_ = VK_NULL_HANDLE;
    VkPipeline pipelineMirror_ = VK_NULL_HANDLE;
    VkPipeline pipelineMirrorCull_ = VK_NULL_HANDLE;
    // glTF alphaMode BLEND: the same shaders with premultiplied "over" on
    // attachment 0, attachment 1 (scene-linear, read only by the transmission
    // capture that already happened) write-masked off, depth test on, depth
    // write off. [cull: 0 NONE, 1 BACK, 2 FRONT][mirror]. A double-sided BLEND
    // primitive draws twice, FRONT-culled (its far side) then BACK-culled, so
    // its own back faces sit behind its front faces. MASK needs no pipeline of
    // its own: pbr.frag discards and writes gl_SampleMask.
    VkPipeline blendPipe_[3][2] = {};
    // Opaque depth pre-pass ([cull: 0 NONE, 1 BACK][mirror], like the four
    // variants above). prepassPipe_ = depth_prepass.vert, no fragment shader,
    // colour masked: depth only, for an opaque window. prepassClipPipe_ adds
    // depth_prepass.frag's foreground clip (transparent window, clipFar > 0).
    // eqPipe_ = the colour pass for OPAQUE primitives after the pre-pass:
    // pbr.vert/pbr.frag, depth test EQUAL, depth write off, so each sample is
    // shaded once, by the surface that wins it. MASK, transmissive and BLEND
    // primitives are not in the pre-pass and draw as before.
    VkPipeline prepassPipe_[2][2] = {};
    VkPipeline prepassClipPipe_[2][2] = {};
    VkPipeline eqPipe_[2][2] = {};
    // DXR_MODELVIEWER_PREPASS=0 / debug.dxr.mv.prepass 0 turns the pre-pass off.
    bool prepass_ = true;
    // ── pbr.frag specialisation (shaders/pbr_features.glsl) ──
    // The pipelines above are the WHOLE shader (kFeatures = MV_FEAT_ALL). Each
    // draw instead takes a variant specialised to its material's features plus
    // the frame's lighting mode, created on first use and kept until cleanup:
    // the driver then compiles out every part the material cannot reach, and
    // the shader's register budget is set by what the material does use.
    // Key = features | kind << 16 | cull << 18 | mirror << 20, where kind is
    // PbrKind and cull indexes {NONE, BACK, FRONT}. A failed creation is kept
    // as VK_NULL_HANDLE and the draw falls back to the whole shader.
    // DXR_MODELVIEWER_SHADER_VARIANTS=0 / debug.dxr.mv.shadervariants 0 draws
    // with the whole shader everywhere (A/B).
    enum PbrKind : int { kPbrOpaque = 0, kPbrBlend = 1, kPbrEqual = 2 };
    bool shaderVariants_ = true;
    VkShaderModule pbrVs_ = VK_NULL_HANDLE;
    VkShaderModule pbrFs_ = VK_NULL_HANDLE;
    // pbr.frag's opaque build (MV_PBR_OPAQUE: no discard, no sample-mask
    // write, early fragment tests). Drawn for a variant whose features hold
    // neither ALPHA_MASK nor ALPHA_BLEND while the foreground clip is off, the
    // two cases where that build is exactly the whole one. The depth test then
    // runs before the shader, so a fragment the pre-pass already hid is never
    // shaded. DXR_MODELVIEWER_EARLY_Z=0 / debug.dxr.mv.earlyz 0 turns it off.
    VkShaderModule pbrFsOpaque_ = VK_NULL_HANDLE;
    bool earlyZ_ = true;
    // pbrVariant()'s features argument may carry this bit (above MV_FEAT_ALL)
    // to ask for the opaque build.
    static constexpr uint32_t kPbrOpaqueBuild = 1u << 24;   // clear of the key fields above
    static constexpr uint32_t kPbrFlatEnv     = 1u << 25;   // SKIP=ibl: pbr.frag's kFlatEnv
    static constexpr uint32_t kPbrNoLinear    = 1u << 26;   // for renderPassNoLinear_
    std::unordered_map<uint32_t, VkPipeline> pbrVariants_;
    // Per material index (the ext-SSBO row): the MV_FEAT_* bits it can reach.
    std::vector<uint32_t> materialFeatures_;
    VkResult createPbrPipeline(int kind, int cull, bool mirror, uint32_t features, VkPipeline* out);
    VkPipeline pbrVariant(int kind, int cull, bool mirror, uint32_t features);
    uint32_t globalFeatures() const;
    void destroyPbrVariants();
    // DXR_MODELVIEWER_CULL=0 (Android: debug.dxr.mv.cull 0) → every
    // primitive CULL_NONE, the pre-#99 render. =all additionally culls
    // transmissive single-sided materials; that exists to MEASURE whether the
    // exemption below is load-bearing, not to ship.
    bool cullSingleSided_ = true;
    bool cullExemptTransmissive_ = true;
    // A transmissive material's far interface is not hidden surface: the glass
    // lobe shades what the viewer sees THROUGH the object, and transmission
    // assets are routinely authored single-sided while meant to show both.
    bool cullExempt(const ModelMaterial& m) const {
        return cullExemptTransmissive_ &&
               (m.transmissionFactor > 0.0f || m.volumeThickness > 0.0f);
    }
    VkPipeline skyboxPipeline_ = VK_NULL_HANDLE;   // analytic-sky background (opaque mode)
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet_ = VK_NULL_HANDLE;
    ModelBuffer uniformBuffer_;   // host-visible UniformBlock

    // ── Frame ring (#168, see beginFrame) ──────────────────────────────────
    // Each view of each in-flight frame owns its camera UBO + a set-0
    // descriptor set pointing at it (binding 1, the material SSBO, is copied
    // from descriptorSet_ at use, so it always tracks the current model).
    static constexpr uint32_t kFramesInFlight = 3;
    static constexpr uint32_t kMaxViewsPerSlot = 16;
    struct ViewUbo {
        ModelBuffer buf;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    struct FrameSlot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool pending = false;   // submitted, fence not yet observed
        ViewUbo views[kMaxViewsPerSlot];
    };
    FrameSlot slots_[kFramesInFlight];
    VkDescriptorPool ringPool_ = VK_NULL_HANDLE;
    uint32_t slotIdx_ = 0;
    uint32_t slotView_ = 0;       // next ViewUbo in the open slot
    bool slotOpen_ = false;       // slots_[slotIdx_].cmd is recording
    bool slotRecorded_ = false;   // anything recorded since the slot opened
    bool createFrameRing();
    void destroyFrameRing();
    bool openSlot();              // wait its fence, reset, begin recording
    void submitSlot(bool wait);   // end + submit (+ wait) the open slot
    void waitAllInFlight();       // before host writes to model-wide buffers
    ViewUbo* nextViewUbo();
    // Host-visible MaterialExtGpu[]; rebuilt per model load. Always holds at
    // least one (all-default) entry so the binding is valid even for a model
    // with no materials at all.
    ModelBuffer materialExtBuffer_;
    uint32_t    materialExtCount_ = 0;
    bool uploadMaterialExtensions(const std::vector<ModelMaterial>& mats);

    // ── Material textures (set = 1: 5 combined image samplers) ───────────
    VkSampler sampler_ = VK_NULL_HANDLE;
    ModelImage whiteTex_;        // 1x1 white  — default base-color/MR/AO/emissive
    ModelImage flatNormalTex_;   // 1x1 (128,128,255) — default tangent-space normal
    ModelImage coatAnisoDefaultTex_;  // 1x1 (255,128,255) — coat aniso: dir (+1,0), strength 1
    VkDescriptorSetLayout matSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool matPool_ = VK_NULL_HANDLE;          // recreated per model
    std::vector<VkDescriptorSet> materialSets_;          // one per material
    VkDescriptorSet defaultMatSet_ = VK_NULL_HANDLE;     // for material == -1

    // ── IBL (set = 2: irradiance cube, prefiltered cube, BRDF LUT) ───────
    struct CubeMap {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;   // cube view (all mips/layers)
        uint32_t size = 0;
        uint32_t mips = 1;
    };
    // Render the active environment into each cube face/mip with the given
    // fragment SPIR-V. The push block is {face, roughness, envIsHdri}; the
    // generation passes bind envSet_ (the equirect HDRI) at set 0.
    bool genCubeMap(CubeMap& cube, uint32_t size, uint32_t mips,
                    const uint32_t* fragSpv, size_t fragSpvBytes, bool perMipRoughness);
    void destroyCubeMap(CubeMap& cube);
    bool createCubeImage(CubeMap& cube, uint32_t size, uint32_t mips);
    // setShareSource(): copy a cube / a table from the source renderer (same size, format).
    bool iblSourceMatches() const;  // its cubes are the ones bakeIblCubes() would make now
    bool copyCubeFrom(CubeMap& dst, const CubeMap& src);
    bool copyLutFrom(ModelImage& dst, const ModelImage& src, uint32_t size);
    const ModelRenderer* shareSource_ = nullptr;
    VkPipelineCache pipelineCache_ = VK_NULL_HANDLE;  // own, or the share source's (borrowed)
    bool ownsPipelineCache_ = false;
    ModelImage brdfLut_;               // 2D R16G16_SFLOAT
    // Sheen directional albedo E(N·V, sheenRoughness) — the table that lets
    // sheen redistribute energy instead of adding it (KHR_materials_sheen).
    ModelImage sheenLut_;
    CubeMap irradianceCube_;
    CubeMap prefilterCube_;
    VkSampler iblCubeSampler_ = VK_NULL_HANDLE;
    VkSampler iblLutSampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout iblSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool iblPool_ = VK_NULL_HANDLE;
    VkDescriptorSet iblSet_ = VK_NULL_HANDLE;

    // ── Environment source for the IBL bake (set = 0 of the generation passes) ─
    // envEquirect_ holds the loaded HDRI; when none is loaded it stays empty and
    // the descriptor points at envDummyTex_ (descriptors must be valid even
    // though the analytic-sky branch never samples it).
    ModelImage envEquirect_;
    ModelImage envDummyTex_;             // 1x1, bound when no HDRI is active
    VkSampler  envSampler_ = VK_NULL_HANDLE;   // REPEAT in u (equirect wraps), CLAMP in v
    VkDescriptorSetLayout envSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool      envPool_ = VK_NULL_HANDLE;
    VkDescriptorSet       envSet_ = VK_NULL_HANDLE;
    bool        envIsHdri_ = false;
    // DXR_MODELVIEWER_UNITY_REFERENCE=1: shade with the Unity Leia Viewer
    // emulation the Sky rig was fitted to (pbr.frag unityGammaRig), for A/B.
    bool        unityReference_ = false;
    // Natural materials, the default Sky look (docs/natural-look.md):
    // DXR_MODELVIEWER_NATURAL / debug.dxr.mv.natural = 0 off, 1 materials only,
    // 2 materials + contact shading. Android stays at 1: contact shading costs a
    // phone GPU 5 to 13 ms per frame, the materials about 1 ms.
#if defined(__ANDROID__)
    int         natural_ = 1;
#else
    int         natural_ = 2;
#endif
    bool naturalOn() const { return natural_ > 0 && !unityReference_ && !envIsHdri_ && lightingMode_ == LightingMode::Sky; }
    // Still models only: on a moving one the shading trailed the animation (refreshing
    // every map each frame costs too much), and that reads as wrong.
    bool contactOn() const { return natural_ > 1 && animations_.empty() && naturalOn(); }
    bool contactLightMatrix(int i, float vp[16], float dir[3]) const;
    bool packShadowMap(int i, float* v) const;
    // The Sky rig's weights (kSkyLooks in model_renderer.cpp).
    MvSkyLook   skyLook_{};
    std::string envName_ = "analytic sky";
    std::string envPath_;  // environmentPath()

    // ── Grading (issue #70 phase 0) ──────────────────────────────────────────
    // Default look = the Khronos glTF Sample Viewer's: unit exposure (0 EV) and
    // Khronos PBR Neutral. The reference is the glTF-Sample-Viewer/Renderer
    // default (exposure 1.0, PBR Neutral); measured on DamagedHelmet our sky at
    // 0 EV reads mean luma 78.4 vs 79.9 under their Cannon_Exterior HDRI, so the
    // environment barely moves it and exposure is the whole difference. This
    // replaces the earlier +1 EV pairing (a brighter house look that read ~45 %
    // above the Khronos render). [ / ] and G still override at runtime.
    float     exposureEV_ = 0.0f;
    ToneCurve toneCurve_  = ToneCurve::PbrNeutral;
    LightingMode lightingMode_ = LightingMode::Sky;
    bool         lightingPinned_ = false;   // DXR_MODELVIEWER_LIGHTING (see lightingPinned)
    LightingMode lightingPin_    = LightingMode::Sky;

    // Carried over from the loaded ModelData; cleared on every model load so it
    // always describes the asset currently on screen.
    std::vector<std::string> unsupportedExtensions_;
    std::vector<ModelLight> sceneLights_;   // the loaded model's lights (Scene mode)
    std::vector<ModelCamera> sceneCameras_; // the loaded model's cameras

    // ── Scene-light shadows (LightingMode::Scene) ───────────────────────────
    // One cube shadow map per light, its six faces as layers of ONE D32 2D-array
    // image (layer = light*6 + face), sampled as a sampler2DArrayShadow (set 2,
    // binding 5) -- no cube arrays, no dynamic sampler indexing (MoltenVK). The
    // face matrices are built so pbr.frag recomputes face, UV and depth from the
    // light->surface vector alone; shadowFaceBasis() here and in pbr.frag must
    // agree. Rendered on load / lighting change, per frame only while animating.
    bool createShadowImage(uint32_t res, uint32_t layers);   // image + views (+ clear)
    bool ensureShadowResources();                            // size for sceneLights_
    void recordShadowPass(VkCommandBuffer cmd, uint32_t layerMask);
    void destroyShadowResources(bool keepPipeline);
    VkImage        shadowImage_ = VK_NULL_HANDLE;
    VkDeviceMemory shadowMem_ = VK_NULL_HANDLE;
    VkImageView    shadowArrayView_ = VK_NULL_HANDLE;
    std::vector<VkImageView>   shadowLayerViews_;
    std::vector<VkFramebuffer> shadowFbs_;
    std::vector<ModelBuffer>   shadowUbos_;
    std::vector<VkDescriptorSet> shadowSets_;
    VkRenderPass     shadowRenderPass_ = VK_NULL_HANDLE;
    VkPipeline       shadowPipeline_ = VK_NULL_HANDLE;
    VkPipeline       shadowAlphaPipeline_ = VK_NULL_HANDLE;   // MASK / BLEND: + shadow_alpha.frag
    VkDescriptorPool shadowDescPool_ = VK_NULL_HANDLE;
    VkSampler        shadowSampler_ = VK_NULL_HANDLE;
    uint32_t shadowRes_ = 0, shadowLayers_ = 0;   // current image (1x1x1 = the placeholder)
    bool  shadowsDirty_ = true;
    // Contact shading: layer 0 is the key light (world-fixed), layers 2-7 are open-sky
    // directions fixed to the MODEL, so turning the model redraws layer 0 only.
    bool  keyShadowDirty_ = false;
    // DXR_MODELVIEWER_GPUTIME / debug.dxr.mv.gputime = 1: average GPU time per submitted frame, logged every 120.
    VkQueryPool gpuTimePool_ = VK_NULL_HANDLE;
    float  gpuTimePeriod_ = 1.0f;
    double gpuTimeSumMs_ = 0.0;
    uint32_t gpuTimeCount_ = 0;
    bool   gpuTimeValid_[kFramesInFlight] = {};
    // = 2: A/B inside one run. Every 30 frames the look changes:
    // plain sky, natural materials, + contact shading with frozen shadow maps, + redraw.
    bool   gpuAb_ = false, gpuAbFreeze_ = false;
    uint32_t gpuAbFrame_ = 0;
    int    gpuAbSlot_[kFramesInFlight] = {};
    double gpuAbSum_[4] = {0, 0, 0, 0};
    uint32_t gpuAbN_[4] = {0, 0, 0, 0};
    // = 3: one timestamp at every boundary between render passes / copies, and the
    // mean time of each interval every 120 frames.
    //
    // A tile-based GPU defers the fragment work of a render pass to the end of the
    // pass and runs it tile by tile, all draws of a tile together. A timestamp INSIDE
    // a pass therefore does not separate the draws before it from those after it. So
    // the stamps are written only outside render passes, and an interval is named
    // after the pass or copy it covers, never after a draw. What the "main" pass costs
    // draw by draw has to be found by difference, with SKIP below.
    //
    // A "frame" is one submitted command buffer: all views between beginFrame() and
    // endFrame(), or a single view (always "view0") where the caller does not bracket.
    // Every stamp is BOTTOM_OF_PIPE except the first, which is TOP_OF_PIPE as in mode
    // 1, so the totals compare. The first interval ("wait") ends after view 0's opening
    // barrier: it is time spent on EARLIER submissions of the same queue, not on this
    // renderer. Extra stamps can cost a little themselves: compare the total with mode 1.
    enum GpuStage : uint8_t {
        kStageWait,      // earlier work on the queue (view 0 only)
        kStageShadow,    // shadow maps, all layers redrawn this frame
        kStageMain,      // render pass 1 (the only one without a transmissive material)
        kStageCopy,      // scene-linear copy + its mip chain
        kStagePass2,     // render pass 2: transmissive, blend, overlay
        kStageReadback,  // facing probe copy / content-mask coverage pass
        kStageOut,       // copy (render scale < 1: upscale) into the swapchain image
        kStageCount
    };
    static constexpr uint32_t kMaxStamps = 1 + kMaxViewsPerSlot * kStageCount;
    bool        gpuStages_ = false;                  // the knob is 3 (never on a share-source renderer)
    VkQueryPool stagePool_ = VK_NULL_HANDLE;         // kMaxStamps per frame slot
    uint64_t    stageMask_ = ~0ull;                  // the queue's valid timestamp bits
    bool        stageOpen_ = false;                  // the open slot is being stamped
    uint32_t    stageN_[kFramesInFlight] = {};       // stamps written in the slot
    uint8_t     stageId_[kFramesInFlight][kMaxStamps] = {};   // view * kStageCount + stage
    double      stageSumMs_[kMaxViewsPerSlot * kStageCount] = {};
    uint32_t    stageHits_[kMaxViewsPerSlot * kStageCount] = {};
    uint32_t    stageFrames_ = 0;
    void createStagePool();
    void openStages(uint32_t slot);                  // read the slot's last frame, start the next
    void stampStage(VkCommandBuffer cmd, GpuStage stage);   // no-op unless stageOpen_
    // The frame structure, logged with the first stamped frame (the render size is
    // not known at init) and again when it changes.
    struct PassOps { VkRenderPass rp; uint32_t n; VkAttachmentDescription a[5]; };
    std::vector<PassOps> passOps_;                   // filled only with gpuStages_
    std::vector<uint32_t> structureKey_;
    std::string describePassOps(VkRenderPass rp) const;
    void logFrameStructure(uint32_t outW, uint32_t outH, VkFormat swapchainFormat, bool backdrop,
                           bool twoPass, bool overlay, const VkRenderPassBeginInfo& pass1);

    // DXR_MODELVIEWER_SKIP / debug.dxr.mv.skip = comma list, debug only: leave one thing
    // out of the main pass so that its cost shows as a difference.
    //   backdrop  no sky / wall draw (the clear colour shows)
    //   model     no primitive at all, as with setModelHidden(): also no shadow map, scene
    //             copy or pass 2. What is left is the fixed cost of a view.
    //   ibl       pbr.frag takes constants instead of the environment and BRDF lookups
    // Never applies to thumbnails (a share-source renderer, or a full-scale capture):
    // those pictures are kept.
    enum : uint32_t { kSkipBackdrop = 1u, kSkipModel = 2u, kSkipIbl = 4u };
    uint32_t skip_ = 0;
    void readSkipKnob();
    bool skipping(uint32_t what) const {
        return (skip_ & what) != 0 && !captureFull_ && shareSource_ == nullptr;
    }
    bool drawsNoModel() const { return modelHidden_ || skipping(kSkipModel); }
    bool  shadowFailed_ = false;
    float shadowFar_ = 10.0f;                      // metres, set per model
    std::vector<char> matNoShadow_;                // per material: transmissive, casts none

    // ── Skinning (set = 3: joint-matrix SSBO, vertex stage) ──────────────
    VkDescriptorSetLayout jointSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool jointPool_ = VK_NULL_HANDLE;       // recreated per model
    VkDescriptorSet jointSet_ = VK_NULL_HANDLE;
    ModelBuffer jointBuffer_;                            // host-visible mat4[] SSBO
    std::vector<ModelSkin> skins_;
    uint32_t jointCount_ = 0;                            // matrices in jointBuffer_

    // ── Morph targets (Phase 3: CPU blend into a host-visible vertex buffer) ─
    bool hasMorph_ = false;                  // → vertexBuffer_ is host-visible
    std::vector<ModelMorph>  morphs_;
    std::vector<ModelVertex> morphBase_;     // CPU base verts, re-blended per frame
    float morphCentroid_[3] = {0, 0, 0};     // raw world centroid of morphed verts
    bool  morphCentroidValid_ = false;       // (rig-bind fallback when no skeleton)

    // ── Loaded model GPU data ────────────────────────────────────────────
    ModelBuffer vertexBuffer_;
    ModelBuffer indexBuffer_;
    // Parallel to ModelData::textures, one per ROLE the texture is referenced
    // in: modelTextures_ is the UNORM upload (linear data: metallic-roughness,
    // normal, occlusion, the KHR_* scalar maps), modelTexturesSrgb_ the _SRGB
    // upload (colour slots). A slot a texture is never used in stays null, so a
    // texture is uploaded twice only when one image really serves both roles.
    std::vector<ModelImage>     modelTextures_;
    std::vector<ModelImage>     modelTexturesSrgb_;
    std::vector<ModelMaterial>  materials_;
    std::vector<ModelPrimitive> primitives_;

    // ── Animation (Phase 1: node TRS). Empty graph → static fast-path ────────
    std::vector<ModelNode>  nodes_;
    std::vector<Animation>  animations_;
    std::vector<int>        rootNodes_;
    std::vector<float>      nodeWorld_;   // scratch: 16 floats/node, per-frame walk
    std::vector<int>        walkStack_;   // scratch: DFS stack for the hierarchy walk
    int   activeAnim_ = -1;              // -1 = none/static (fast-path guard)
    float animTime_   = 0.0f;            // playhead within the active clip (seconds)
    bool  paused_     = false;           // freeze the playhead (Phase 4 play/pause)
    std::vector<ModelNode> bindNodes_;   // bind-pose TRS snapshot; restored on clip switch
    // crossfadeToAnimation: the pose left behind, and how far the blend is.
    std::vector<ModelNode> blendFrom_;
    float blendTime_    = 0.0f;
    float blendSeconds_ = 0.0f;          // 0 = no blend running

    // Display-rig bind: smoothed mean joint position (world space). Valid only
    // while a skinned model is animating; snaps on the first frame then eases.
    float animAnchor_[3] = {0, 0, 0};
    bool  animAnchorValid_ = false;

    // Correction added to the raw skeleton-centroid anchor so it lands on the
    // model's visual centre instead of the joint mean. = (animated AABB centre −
    // mean joint centroid), computed once over the clip in recomputeAnimatedBounds.
    // ~0 when the skeleton already spans the geometry (most glTF rigs); non-zero
    // when joint-free geometry sits off-centre (e.g. an FBX hat with no bones),
    // which would otherwise let the subject ride high/low in frame.
    float anchorOffset_[3] = {0, 0, 0};
    bool  anchorOffsetValid_ = false;

    float bboxMin_[3] = {0, 0, 0};
    float bboxMax_[3] = {0, 0, 0};
    bool  hasBBox_ = false;

    // getCenteringFrame() input, from computeSurfaceStats at load.
    dxr::RobustFrame robustFrame_;
    std::vector<float> depthPts_;   // getDepthPoints(), from computeSurfaceStats
    // getTurnRadii() output, from computeSurfaceStats (+ the clip sweep).
    float turnR99_ = 0.0f;
    float turnRMax_ = 0.0f;
    bool  turnRValid_ = false;
    void computeSurfaceStats(const std::vector<ModelVertex>& verts,
                             const std::vector<uint32_t>& indices);

    // Backdrop wall state. The palette is computed at load from the model's
    // area-weighted average base colour (computeBackdropPalette) and eased in
    // over a model switch.
    BackdropMode backdropMode_ = BackdropMode::Wall;
    float backdropRestDepthVH_ = 1.08f;  // DXR_MODELVIEWER_BACKDROP_DEPTH (display heights)
    float backdropContrast_ = 0.05f;     // DXR_MODELVIEWER_BACKDROP_CONTRAST (peak-to-mean)
    bool  backdropModelTint_ = true;     // DXR_MODELVIEWER_BACKDROP_TINT=neutral: a dark grey wall
                                         // instead of the model-tinted one (reference only:
                                         // more silhouette contrast = more crosstalk on a panel)
    float backdropLabFrom_[3] = {0.5f, 0.5f, 0.5f};
    float backdropLabTo_[3] = {0.5f, 0.5f, 0.5f};
    double backdropEaseStartS_ = -1.0;   // steady-clock seconds; < 0 = settled
    void computeBackdropPalette(const std::vector<ModelVertex>& verts,
                                const std::vector<uint32_t>& indices,
                                const std::vector<ModelTexture>& textures);
    void fillBackdropUniforms(UniformBlock& ub, const float invViewProj[16]);

    // CPU ray cast (depth-aware cursor). Built in finalizeModel; its cluster
    // transforms follow primitives_[].modelMatrix and a CPU copy of the joint
    // matrices (jointMatsCpu_, empty = the identity bind pose).
    ModelRaycaster     raycaster_;
    std::vector<float> jointMatsCpu_;
    // Per primitive: the morph weights blendMorphs last wrote into the vertex
    // buffer (what the GPU draws; nodes_ weights can run ahead of it after a
    // clip switch). Empty = not blended yet. Read by the transmission bounds.
    std::vector<std::vector<float>> morphWUsed_;
};

// A model read and prepared off the render thread (ModelRenderer::prepareModel), waiting
// for adoptModel's upload. Plain CPU memory only: it may be freed on any thread.
struct ModelPrepared {
    std::string path;
    std::unique_ptr<ModelRenderer> cpu;  // a staging renderer: its model members, never init()ed
    ModelData md;                        // vertices, indices and textures still to upload
    // Bytes the upload will move (vertices + indices + decoded textures).
    uint64_t uploadBytes() const;
};

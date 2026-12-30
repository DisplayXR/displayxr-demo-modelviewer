# CLAUDE.md

Guidance for Claude Code (claude.ai/code) working on this repo.

## Project Overview

DisplayXR Demo — **3D Model Viewer**. Real-time PBR model viewer for
glasses-free 3D displays, on the DisplayXR OpenXR runtime via Vulkan (Windows)
and MoltenVK (macOS). Loads glTF 2.0 (`.glb`/`.gltf`), STL, OBJ, FBX, and USD
(`.usdz`/`.usd`/`.usda`/`.usdc`), renders with asymmetric per-eye Kooima
projection — **runtime-owned via `XR_DXR_view_rig`** on all platforms (app-side
Kooima survives only as the no-extension fallback). Standalone repo, independent
release cadence; `common/` +
`openxr_includes/` were seeded from the runtime and are maintained here.

**Status: shipped & working on Windows + macOS.** The renderer is fully
implemented (this is NOT a skeleton — ignore any old "porting baseline"
phrasing). Released: v0.1.0 (initial), v0.2.0 (macOS + ZDP clip). Bundled
`sample.glb` = Khronos DamagedHelmet (CC BY 4.0), auto-loaded at startup.

## Runtime dependency

Requires **DisplayXR runtime ≥ v1.9.1** (v1.9.1 has the per-app VK-native
compositor in-place DComp resize fix this demo relies on for clean window
resizing). Install `DisplayXRSetup-*.exe` from the
[runtime releases](https://github.com/DisplayXR/displayxr-runtime/releases).
Apps load the runtime via the registry-resolved manifest (no `XR_RUNTIME_JSON`).

## Architecture

```
windows/main.cpp, macos/main.mm,  — platform entry: window, OpenXR session,
linux/main.cpp                      input (+HUD on Win/macOS), per-frame
                                    view/projection, atlas capture ('I'), file
                                    load (Ctrl+O / drag-drop -- drag-drop is
                                    Windows + macOS, not Linux; the Linux leg
                                    also owns its window drag, see Build/Linux)
model_common/browser/             — the in-app model browser, shared by all four
                                    legs (Android touch, desktop mouse+keys;
                                    standalone only on desktop, the workspace
                                    file dialog under a controller). README there.
model_common/                     — the renderer (vendor-neutral, analog of
                                    3dgs_common in the gaussiansplat demo):
  model_loader.{h,cpp}            — format dispatcher (by extension) + path
                                    helpers; fills ModelData = interleaved verts
                                    + indices + materials + decoded RGBA textures
                                    + node-baked world transforms + AABB
  model_loader_gltf.cpp           — .glb/.gltf backend (tinygltf); the others
  model_loader_{stl,obj,fbx,usd}.cpp  feed the SAME ModelData (renderer is
  model_loader_material.{h,cpp}   — format-neutral). OBJ/FBX share this texture
                                    + Phong→roughness shim. third_party/ vendors
                                    tinyobjloader + ufbx; tinyusdz is FetchContent
  model_renderer.{h,cpp}          — metallic-roughness GGX raster pass into an
                                    internal colour image, blitted into the
                                    per-eye swapchain viewport; IBL generation
  model_load_queue.{h,cpp}        — background loads: parse on a worker, upload + swap
                                    in Pump(). While a user's model loads the old
                                    one is hidden (ModelRenderer::setModelHidden) and
                                    the HUD draws a wait animation (load_wait.h, pure);
                                    where no HUD is drawn (see-through) the old one stays
  model_raycast.{h,cpp}           — CPU ray cast (BVH per rigid cluster,
                                    follows node anim + rigid skinning): the
                                    depth source of the depth-aware cursor
                                    (common/model_cursor_depth.h,
                                    docs/depth-cursor.md)
  model_vulkan_utils.{h,cpp}      — VkBuffer/VkImage helpers
  hand_gestures.{h,cpp}           — pinch-gesture math (pure C++; tests/
                                    hand_gestures_tests.cpp, ctest, no runtime)
  hand_tracking.{h,cpp}           — XR_EXT_hand_tracking consumer + HandRigMap
                                    (display metres -> the model's world through
                                    the FIXED rig; never the model transform)
  hand_renderer.{h,cpp}           — translucent ghost hands through ModelRenderer's
                                    overlay hook (shaders/hand.*): the skinned
                                    Ultraleap GenericHand (default) or joint
                                    spheres + capsules (DXR_MODELVIEWER_HANDS_LOOK)
  hand_skin.{h,cpp}, hand_skin_gltf.cpp — CPU skinning of the embedded rigged
                                    hand from the 26 joints (pure; tests/
                                    hand_skin_tests.cpp); asset + licence in
                                    assets/hands/, regenerated by
                                    scripts/convert_ultraleap_hand.py (Blender)
  shaders/                        — pbr.{vert,frag}; skybox.frag; IBL gen:
                                    fullscreen.vert, brdf_lut/irradiance/
                                    prefilter.frag, sky.glsl + ibl_common.glsl
common/                           — fallback Kooima view math (display3d_view.*,
                                    used only when XR_DXR_view_rig is absent),
                                    camera3d_view (unused), input, HUD, stb;
                                    model_orbit.h = the turntable rule (below).
                                    dxr_view_config.h is NOT here: it comes from
                                    displayxr-common (displayxr::rules)
openxr_includes/                  — vendored OpenXR + DisplayXR ext headers
```

### Renderer conventions (important)
- **This is an N-view app, so it begins its session with
  `PRIMARY_MULTIVIEW_DXR`** (runtime #1486/#1500). Its per-frame view count comes
  from the ACTIVE DXR rendering mode (sim_display's Quad = 4 views), and
  `PRIMARY_STEREO` now means **exactly 2** — it reports 2 and rejects an
  `xrEndFrame` projection layer carrying more, so a Quad-mode frame under it
  fails validation every frame. Every leg calls
  `DxrSelectViewConfigType(instance, systemId)` (displayxr-common's `dxr_view_config.h`)
  once, right after `xrGetSystem` and **before** the first
  `xrEnumerateViewConfigurationViews`, then feeds that one variable to
  `xrEnumerateViewConfigurationViews`, `XrSessionBeginInfo::primaryViewConfigurationType`
  and `XrViewLocateInfo::viewConfigurationType` (on Windows the latter two live
  in displayxr-common's `XrSessionManager`, which reads `xr.viewConfigType`).
  It degrades to `PRIMARY_STEREO` on an older runtime, so it is safe
  unconditionally. The RENDERED view count is clamped to
  **min(active mode, located, view-config/atlas capacity)** with a one-shot
  `[INV-3.1]` log — never re-derived from the mode at the submit site — and a
  `hardwareDisplay3D=false` mode renders one view.
- **Every projection layer carries EVERY located view (ADR-041, runtime
  #1612).** Under `PRIMARY_MULTIVIEW_DXR` the located count is fixed for the
  session; `xrEndFrame` rejects a layer that carries only the active mode's
  views, and the panel then keeps the last woven 3D frame (a frozen double
  image in 2D). Each leg renders `[0, active)` and calls
  `DxrAliasInactiveViews(projViews, views, located, active)` (displayxr-common)
  to point the inactive tail at view 0's tile.
- **Internal targets sized to ONE VIEW at render scale 1** (all views of a frame
  share them), so the render area is the whole framebuffer; with targets the size
  of the swapchain, which is sized for the largest layout, a tiled GPU paid for far
  more than the view. `ensureFittedTargets()` remakes them when a view does not fit
  or the image size changes, with some headroom while a window is dragged larger,
  and trims them after 30 steady frames of smaller views (2D to 3D). It waits for
  the device, and first submits the views already recorded in an open frame. The
  scene copy glass reads (`transmissionImage_`) keeps the IMAGE's size: its mip
  count sets the blur of rough glass. `renderEye` blits `[0,0..vp]` into the
  swapchain at `(vpX,vpY)`. A/B: `debug.dxr.mv.fittargets 0`
  (`DXR_MODELVIEWER_FITTARGETS=0`) = the swapchain's size.
- **Runtime-owned Kooima via `XR_DXR_view_rig` (primary path, all platforms).**
  Since #396 W7 the app chains the display rig by passing `XrViewDisplayRawDXR`
  on the `xrLocateViews` call, and the **runtime owns the off-axis Kooima
  projection + window resolve**, returning render-ready `XrView{pose, fov}` that
  the app renders directly. This is the **recommended method on Windows, macOS,
  and Android** — gated on `useRig = g_hasViewRigExt && displayWidthM > 0`
  (`windows/main.cpp`). Under the rig, `rawViews[]` carries the render-ready
  per-eye pose/FOV and `XrViewDisplayRawDXR.rawEyes[]` feeds the HUD eye readout.
- **VR headset (Windows, `IsHeadsetSession`)**: when the active OpenXR runtime has no
  `XR_DXR_display_info` / `XR_DXR_view_rig`, the rig's display becomes a panel in the room
  (displayxr-common `headset_view.h`). `rawViews[]` is mapped into the rig's world right after
  the locate and `roomViews[]` keeps what the runtime returned: render with the first, submit
  the second. Size comes from the swapchain, clip planes from room distances, and no `XR_DXR`
  layer is submitted, so there is no in-headset UI yet.
- **Auto-rotate default per model — `common/model_auto_rotate.h` (David,
  2026-12-18).** A model with animation clips opens with auto-rotate (the idle
  turntable) OFF — the clip is the motion; a static model opens with it ON. Every
  leg applies `modelviewer::AutoRotateAtLoad()` once per load; M / the dock's
  Auto-rotate toggles it after, and a view reset keeps the user's choice (Windows
  restores `g_autoRotateChoice`, because the shared `UpdateCameraMovement` clears
  `animateEnabled` on Space). A playing clip no longer HOLDS the turntable, so
  turning it on for an animated model turns it. `DXR_MODELVIEWER_DETERMINISTIC`
  still pins it off.
- **Auto animation — `common/model_clip_sequencer.h` + `model_common/model_auto_animation.h`.**
  A model with two or more clips opens on Auto: idle, one random action played
  once, idle again (no idle clip: a shuffle). The sequencer is pure logic
  (`model_clip_sequencer_tests`); `AutoAnimation` is the picker state every leg
  shares. Per frame, `step(dt)` goes right before `updateAnimation(dt)` with the
  same dt. Picker, N and Auto switch through `crossfadeToAnimation`;
  `setActiveAnimation` / `poseAnimation` stay hard cuts (thumbnails, held poses).
  Off at load under `DXR_MODELVIEWER_DETERMINISTIC`, and `DXR_MODELVIEWER_ANIM_HOLD`
  turns it off.
- **Turntable, not camera orbit — `common/model_orbit.h`.** Every leg still keeps
  the familiar orbit state (`cameraPos` = the point under the display centre,
  yaw/pitch (+ the two-hand roll), `viewParams.scaleFactor`), but it is
  interpreted as a MODEL transform, `S = Scale(sf) · R(Q)⁻¹ · T(−C)`, handed to
  `ModelRenderer::setSceneTransform()` each frame. The rig declared through
  `XR_DXR_view_rig` is the **fixed identity pose at the locate origin with the
  fit's `virtualDisplayHeight`** (`OrbitRigPose()`, `rigVH = vH`, no `/ scaleFactor`).
  Reason: on a 3D display the camera is the physical viewer; orbiting it spins
  the display plane, the convergence distance, the depth budget and the hand
  space along with the model. S reproduces the old picture exactly, so mouse,
  keys, double-click focus, auto-orbit and hands all agree by construction. The
  renderer applies S to the model draws, the skybox and `raycast()`
  (locate-space rays in, `t` in locate units out); the overlay hook gets the
  caller's untouched view. `pickSurface()` hits come back in locate space —
  convert with `sceneToModelPoint()` before storing them in the orbit state
  (the teleport does). Windows keeps the app-side camera fallback untouched
  when the rig extension is absent (`turntable` gate); macOS/Linux apply S
  always.
- **Hands — `XR_EXT_hand_tracking`.** Each leg enables the extension when
  advertised, `HandTracking::init()` checks `supportsHandTracking` and creates
  two trackers (inert otherwise — the demo runs exactly as before), and every
  frame after `xrWaitFrame` locates 26 joints per hand in `localSpace` at
  `predictedDisplayTime`. The gesture math (`hand_gestures.h`: pinch with
  enter/exit hysteresis, one-hand drag = yaw/pitch, two-hand = zoom ratio +
  roll about the view axis + midpoint drag, 50 ms EMA, re-anchor on tracking
  loss) runs on the raw joints and adds to the SAME orbit state the mouse
  drives (`yaw -= dx`, `pitch += dy_up`, `scaleFactor *= ratio`, rig roll
  `-= dAngle`). Rendering: joints -> `HandRigMap` (`XrViewDisplayRawDXR`'s
  `displayPlanePose` + `canvasRectPx`/`canvasSizeMeters`, `m2v = rigVH /
  canvasHeight`, the fixed rig pose) -> `HandRenderer::update()` once per frame
  -> drawn by the overlay hook inside the renderer's render pass after the last
  model primitive. Default look = ONE skinned surface: the plug-in's own
  GenericHand (Apache-2.0, `model_common/assets/hands/`, compiled in by
  `cmake/embed_binary.cmake`), CPU-skinned per frame (`hand_skin.h`: bone head =
  XR joint, frames rest-vs-tracked, fingers rolled by the knuckle line, thumb by
  a swing of the wrist frame, wrist roll from the tracked wrist orientation,
  scale = wrist->middle-knuckle ratio; the right hand is the mirror). Passes as
  below minus the outline (the reference's outline colour is alpha 0);
  `DXR_MODELVIEWER_HANDS_LOOK=capsules` restores the joint/capsule mesh in
  THREE passes, the Ultraleap Ghost Hand order (reference:
  the reference viewer app's Ultraleap plugin, Apache-2.0, `Ultraleap/Tracking/
  Hands/Runtime/Models/GenericHand/GenericHandShader.shader` + `Ghost Hand.mat`):
  depth prime (front faces, depth write, colour masked — one blend
  per pixel instead of one per overlapping capsule), body (unlit dark glass,
  colour = tinted fresnel rim; the reference's 22x-HDR `_FresnelPower` 0.629 rim
  needs bloom, so the falloff is tightened here), outline (back faces extruded
  along the normals, 8 % of the smallest joint radius). Gestures mirror the
  reference viewer app's `UltraleapScaleRotate.cs` (model, not camera;
  `MaxDistance` guard -> `maxHandSeparationM`; baseline reset on release). The hand pipeline rasterises with its **own near plane
  (2 % of the model's)** and writes `gl_FragDepth` remapped into the model
  projection's [0,1] range: the model clips at `ez − vH`, one display height in
  front of the glass, which is where hands live, and a hand straddling that
  plane also hit a MoltenVK resolve artefact (magenta block, right tile) that
  the own-near-plane removes. Knobs: `DXR_MODELVIEWER_PINCH_M`,
  `DXR_MODELVIEWER_ORBIT_RAD_PER_M`, `DXR_MODELVIEWER_HANDS_OFFSET_M=x,y,z`,
  `DXR_MODELVIEWER_HANDS_LOOK=mesh|capsules`.
  Android is not wired (its leg inlines its own loop).
- **App-side Kooima (fallback only, when `XR_DXR_view_rig` is absent).**
  `display3d_compute_view/_views` (in `common/display3d_view.*`) take
  `(near_offset, far_offset)` — **absolute** offsets in virtual-display-height
  (`vH`) units, NOT fractions — and compute per-eye `near = ez − near_offset`,
  `far = ez + far_offset` from each eye's perpendicular distance to the
  convergence plane (`eye_scaled.z`). Callers pass `near_offset = vH`,
  `far_offset = 1000·vH`; **transparent mode passes `far_offset = 0`** (far at
  the ZDP → foreground only). Anchored to `vH` so the band no longer scales with
  `ez` (large scenes don't clip). This whole path is dormant whenever the
  runtime supplies the rig (the common case); it survives as the no-extension
  fallback. Under the rig every desktop leg (Windows, Linux, macOS) resolves
  near/far/clipFar through `dxr::ResolveClipPlanes` and feeds
  `XR_DXR_depth_budget` v1-v3 (budget, content bounds, content mask).
- **Load-time framing is the WEB rule, not just `dxr::AutoFitVHeight`.**
  `common/model_fit.h` (`modelviewer::FitVHeight`) is the single framing rule
  every leg uses — Windows/macOS/Linux call it, Android inlines the same maths.
  It composes displayxr-common's `dxr::AutoFitVHeight` (80% fill in BOTH axes)
  but passes the **swept horizontal extent `hypot(W, D)`** as the width and adds
  a **depth backstop** (`D / 4.0` display heights). That is exactly the inline3d
  SDK's `SceneViewer.fitTo` with `addModel`'s defaults (`fit:'contain'`,
  `margin:0.8`, `fitSweep:true`, `depthLimit:4.0`), and it has to stay exactly
  that: the storefront **undocks** a product into this viewer at the page tile's
  own pixel rect and sends no `--vh`, so the two rules disagreeing means the
  product visibly changes size as it leaves the page. Only a DEEP subject
  notices (`D > W / aspect`); `--vh` still overrides the whole thing.
- **...except on a PORTRAIT canvas (`modelviewer::FitVHeightContent`).** There
  the diagonal-at-80% width cap binds for nearly every model, so they opened
  small (the helmet at 24% of a phone's height). Below aspect 1 the fit instead
  fills the width with the OPENING pose (`restW` at `fill`) and only asks the
  turn to stay on the canvas: `turnW = max(2·r99/0.9, 2·rMax)`, from
  `ModelRenderer::getTurnRadii` (area-weighted 99th-percentile and farthest-vertex
  horizontal distance from the pivot, swept over the clip). Blended linearly
  from aspect 1 (pure web rule) to 0.75 (pure portrait rule), clamped to never
  frame smaller than the web rule, so landscape/square is bit-identical and a
  resize through square does not jump. Windows keeps the web rule for an undock
  (`--rect`) launch. `model_common/tests/model_fit_tests.cpp` pins all of it.
- **...fed by ROBUST CENTRING, not the bounding box (#192, default on every
  leg).** The centre and extents that go into `FitVHeight` come from an
  area-weighted surface sample (`ModelRenderer::getCenteringFrame`, built on
  displayxr-common's `dxr::RobustFrameSampler` / `robust_frame.h`, from v2.35.0). The
  turn **pivot** = (area-weighted median x, box centre y, area-weighted median
  z); the **screen plane** = area-weighted 75th-percentile z (~25% of the
  surface in front of the glass) is a SEPARATE display-space slide
  (`g_screenPlaneShift` = pivot.z − p75, scaled by fit × zoom, in
  `modelviewer::BuildSceneTransform`), so the model turns about its median while
  p75 stays on the glass — never fold them into one centre. Extents = per-axis
  1st–99th percentile, guarded so the full box measured about the pivot stays
  within 90% of the viewport (`dxr::RobustFitExtent(frame, box, ...)`). The
  samples are placed WHERE THE RENDERER DRAWS THEM: a skinned primitive by the
  rest-pose joint matrices (raw POSITION when nothing animates it), never by its
  mesh node's transform, which glTF ignores (a Blender FBX armature carries a
  90° X rotation there; placed through it, Tree Cascade's pivot landed 6.4 units
  behind its surface median). Skinned
  models add the pivot offset (`g_robustDelta`) to the per-frame skeleton anchor
  (Windows, Linux). This mirrors the web SDK's `addModel` (displayxr-web#327 /
  #330, `fitTo(center, extent, { screenPlaneZ })`) for the same undocking
  reason, and the sampling is specified bit-for-bit in the header so both frame
  identically — don't change it here alone. `DXR_MODELVIEWER_CENTER=box`
  (Android `debug.dxr.mv.center box`) is the A/B fallback; every leg logs
  `Centering: robust|box ...` once per load.
- **"The box" of an ANIMATED model is the pose it holds, not the swept clip.**
  `recomputeAnimatedBounds` samples the clip 24 times; per axis,
  `modelviewer::AnimatedFramingAxis` (common/model_fit.h) centres on the median
  per-sample box centre and caps the box at 1.1x the median pose's half-extent,
  keeping the swept union unchanged when the motion stays inside the cap (walks,
  idles). Without it, Jetpack Cat's 3 s flight lifted the centre 0.59 above its
  resting pose and the cat opened at the bottom of the window. Shared by all four
  legs (Android compiles model_renderer.cpp). `DXR_MODELVIEWER_ANIM_BOX=swept`
  restores the swept union.
- **The screen plane follows the turn (default on every leg): exactly a third of the depth in
  front of the glass, at every orientation.** A slide fixed at load is right only at the rest
  pose, and a per-axis box cannot describe a tail at an oblique angle, so the depth range is
  measured on points: `modelviewer::ScreenPlane` (common/model_orbit.h) projects
  `ModelRenderer::getDepthPoints()` (the first 2048 `dxr::RobustFrameSampler` samples in draw
  order, bind pose, relative to the load-time pivot) onto the view axis whenever that axis
  changes, and slides the model so a third of the 5th..95th percentile range is in front. The
  maths is `dxr::RobustScreenPlaneShiftForView` in displayxr-common's `robust_frame.h`, shared
  with the web SDK: don't change it here alone. All legs, Android and the thumbnail included,
  use the one class. `DXR_MODELVIEWER_SHIFT_ANGLE=<share>` (Android
  `debug.dxr.mv.shift_angle`) sets the share in front and `=off` restores the rest-pose p75
  slide; box framing (`DXR_MODELVIEWER_CENTER=box`) keeps its plain box-centre plane. The knob
  used to be k, with (1 - k) / 2 of the depth in front; 1/3 is the same in both, and the
  thumbnails' old 0.05 is now 0.475. One experimental alternative stays opt-in on the Windows leg:
  `DXR_MODELVIEWER_SHIFT_RADIAL=<k>` (a fixed k x the horizontal radius about the pivot).

- **glTF `alphaMode` (`model_alpha.h`, `assets/alpha_test.glb`).** Pass order in
  `renderEye`: OPAQUE + MASK (file order), transmissive, then BLEND. MASK discards
  below `alphaCutoff`; under MSAA pbr.frag writes a sharpened one-pixel coverage
  ramp to `gl_SampleMask` (alpha-to-coverage by hand: hardware A2C reads output
  alpha, which the opaque window keeps at 1). **TRAP:** `gl_SampleMask` must be
  written once at the shader's exit; written inside the MASK branch the
  MoltenVK/Metal compiler crashes (`XPC_ERROR_CONNECTION_INTERRUPTED`, pipeline
  -3). BLEND = `blendPipe_` (depth write off, premultiplied ONE /
  ONE_MINUS_SRC_ALPHA, scene-linear attachment masked), sorted back to front per
  PRIMITIVE by its bounds centre, ONCE per frame from the centre of the views
  (`setBlendSortViews`, every leg + the thumbnailer) so the eyes never disagree;
  the sort is stable, so coincident shell-fur layers keep file order.
  Double-sided BLEND draws FRONT-culled then BACK-culled. MASK/BLEND cast cut-out
  scene-light shadows (`shadow_alpha.frag`). OPAQUE writes alpha 1 in transparent
  mode too. Not covered: COLOR_0 (not read), alpha in ray-cast picking and the
  depth-budget coverage mask (both treat cut-outs as solid), intra-primitive order.
- **Opaque depth pre-pass (default on, every leg).** `renderEye` draws every
  OPAQUE primitive twice: `depth_prepass.vert` (position only, no fragment
  shader; `depth_prepass.frag` adds the foreground clip when clipFar > 0) lays
  down depth, then `pbr.frag` draws with depth EQUAL and no depth write
  (`eqPipe_`). MASK then draws as before (LESS + write) over the finished opaque
  depth, then transmissive and BLEND. Both vertex shaders place the vertex
  through ONE function, `shaders/model_xform.glsl`, and both declare
  `invariant gl_Position`: change the skinning/turntable maths there only, or
  EQUAL fails and opaque surfaces vanish or speckle. Why: on a dense furry
  character (260k triangles, thin opaque strands over a body, drawn in file
  order) most of the phone's GPU frame was pbr.frag, and much of that shaded
  layers a nearer strand then covered; the vertex work is small next to it, so
  the second vertex pass costs far less than it saves. A light static model is
  unchanged. `DXR_MODELVIEWER_PREPASS=0` / `debug.dxr.mv.prepass 0` turns it
  off (A/B). Not fixed by it: a sub-pixel triangle still shades a whole 2x2
  quad.
- **pbr.frag variants (default on, every leg).** Each pbr draw binds a pipeline
  specialised to its material (specialization constant 0, the `MV_FEAT_*` bits
  in `shaders/pbr_features.glsl`, plus the frame's lighting mode and debug
  probes), created on first use (`pbrVariant`). A bit may be cleared only
  where the dynamic branch it removes is never taken or is an exact identity,
  so the picture does not change; adding a material feature to pbr.frag means
  adding its bit and setting it in `uploadMaterialExtensions`. A material with
  neither MASK nor BLEND also takes pbr.frag's opaque build
  (`pbr_opaque.frag.h`, the same source with `-DMV_PBR_OPAQUE`, listed in
  `MV_SHADER_VARIANTS`): no discard, no sample-mask write and
  `early_fragment_tests`, so the depth test runs before the shader. Put every
  new discard / sample-mask write behind `MV_DISCARD` / `MV_WRITE_SAMPLE_MASK`,
  or that build stops being exact. Why: the whole uber-shader's register
  budget is set by its heaviest path, and a shader that can discard is
  depth-tested after it on a tiled GPU even when the code is dead. A/B:
  `debug.dxr.mv.shadervariants 0`, `debug.dxr.mv.earlyz 0`
  (desktop: `DXR_MODELVIEWER_SHADER_VARIANTS` / `_EARLY_Z`).
- **Transmission bounds (default on, every leg).** A frame with a
  transmissive primitive copies + mips the opaque scene colour and runs a
  second render pass that reloads colour and depth. Per view, `renderEye`
  bounds the transmissive and BLEND primitives on screen
  (`model_common/transmission_bounds.h`, pure, `tests/transmission_bounds_tests.cpp`)
  and gives pass 2 that render area + scissor (pass 1 then also stores the
  colour resolve, `renderPassP1Bound_`), and `captureSceneColor` copies and
  filters only the texels transmission can read: the bound grown by the
  refraction reach (thickness factor x model scale), up to the mip level the
  largest roughness factor reaches. Exact, not approximate: a 2:1 blit of an
  even-sized level reads texels 2x and 2x+1 only, so a sub-rect blit equals the
  full one there (odd-sized levels are blitted whole); the test models the
  copy, the blits and `sampleSceneColor` on the CPU and compares bit for bit.
  Geometry bounds: rigid = local box (+ signed morph delta boxes at the weights
  `blendMorphs` last wrote) through the model matrix; skinned = one box per
  influencing joint through that joint's matrix (a linear-blend vertex is a
  convex combination of them; weight sums off 1 are covered). Whole view when a
  bound is unknown (a box reaching the eye plane, negative skin weights, the
  hand overlay, which draws in pass 2). If you change the refraction, the mip
  choice or the uv clamp in `pbr.frag`, change `transmissionBounds()` and
  `PlanMips` with it. `DXR_MODELVIEWER_TRANS_BOUNDS=0` /
  `debug.dxr.mv.transbounds 0` turns it off (A/B); the log reports the
  covered share every 600 views.
- **Render scale + Render quality (Android; Full by default, Auto optional).**
  `ModelRenderer::setRenderScale()`: `renderEye` draws each view into a smaller
  corner of the same internal targets and the final `vkCmdBlitImage` (linear =
  bilinear) scales it up. Inside `renderEye`, `viewportWidth/Height` is the size
  DRAWN, `outWidth/outHeight` the swapchain rect. The upscale's last column and
  row are written again from the corner's own edge, because the filter would mix
  in stale texels past it; blur behind glass is kept its size by
  `UniformBlock::render.x`. Set it between frames only (a frame keeps the scale
  it began with). `model_common/render_quality.h` is the More > Render quality
  setting over displayxr-common's `dxr::AutoRenderScale`; only Android uses it. Its
  default is Full (scale exactly 1, nothing measured); do not make Auto the default
  before it is shown to help on a slower device. `model_common/render_info.h` makes
  its lines in the Info panel (frame rate, scale, Auto's last reason), twice a second
  and only while the panel is on.
  Whenever something other than drawing the model decides the frame rate, call
  `g_quality.hold()`; once a model is on screen after a load or the Library, call
  `g_quality.loaded()`. Only a scale that held is remembered. The controller runs in
  its default mode; leave `Config::judgeLowering` (does lowering pay?) off, it is
  experimental. `frame()` also returns true for the scale Auto starts from, with an
  empty log line: apply it, do not log it. Knobs: `debug.dxr.mv.quality`, `debug.dxr.mv.scale`
  (`DXR_MODELVIEWER_RENDER_SCALE`). Captures (thumbnails) always draw every pixel.
- **Tile-memory stores (perf/android-gpu-cost).** Every non-transmissive frame
  renders through `renderPassFast_`, a compatible twin of `renderPass_` that
  stores only `colorImage_`; MSAA colour, depth and scene-linear are
  `DONT_CARE`. A frame with the transmissive second pass uses two more twins:
  `renderPassP1Fast_` stores only what pass 2 loads plus the scene-linear image
  the capture copies, `renderPassLoadFast_` stores only `colorImage_`.
  A frame without the second pass does not even have the scene-linear attachment:
  it takes `renderPassNoLinear_`, which is NOT compatible with `renderPass_` and so
  has its own framebuffer and pipeline twins (`kPbrNoLinear`, `*NoLin*`). A new
  pipeline drawn in the main pass needs such a twin too. While an overlay (the
  hands) is set, every frame keeps `renderPassFast_`, because the overlay's
  pipelines are built against `renderPass()`. A/B: `debug.dxr.mv.nolinear 0`
  (`DXR_MODELVIEWER_NOLINEAR=0`).
  `renderPass_` / `renderPassLoad_` (all STORE) remain for
  `debug.dxr.mv.tilestore 0`. Pbr.frag skips `KHR_materials_*` taps for slots
  bound to white (`MatExt.uvRot[].y` = bound flag). A/B switches:
  `debug.dxr.mv.tilestore 0`, `debug.dxr.mv.exttex 1`, `debug.dxr.mv.msaa <n>`
  (desktop: `DXR_MODELVIEWER_TILESTORE/_EXTTEX/_MSAA`). **Android fps is NOT
  app-GPU-bound on runtime v2.35.0**: the app spends <1 ms of CPU per frame and
  blocks 31-48 ms in `xrEndFrame`; even at 9% GPU busy (680 MHz pinned) the
  phone stays at 30.0 fps and the tablet at ~21. Cutting app GPU work just lets
  the msm-adreno-tz governor drop the clock (it targets ~80% busy), which slows
  the runtime's own GPU work and can cost 2-4% fps. Measure GPU cost at a
  pinned clock (busy% x frame time at min_freq=max), never by fps.
- **Natural look (docs/natural-look.md).** The default Sky look: natural materials,
  contact shading from model-fixed shadow maps, anisotropic textures. Buffers the CPU
  rewrites per frame go through `modelCreateDynamicBuffer` (GPU memory), never plain
  host-visible memory: every view and shadow map reads them again.
- **Backdrop wall (docs/backdrop.md).** In opaque mode the sky pass draws a
  soft display-fixed wall about 1 display height behind the glass
  (`skybox.frag` `backdropWall`, a ray/plane intersection per view, never depth
  tested), tinted from the model's average albedo (`computeBackdropPalette` at
  load). `DXR_MODELVIEWER_BACKDROP=wall|sky` (Android `debug.dxr.mv.backdrop`);
  there is deliberately no off: the background is never black. A loaded HDRI,
  `LightingMode::Scene` and a missing scene transform keep the sky. Capture
  checks that assume the sky behind the model must pin `BACKDROP=sky`.
- **IBL** is generated once at init from a procedural analytic sky (`sky.glsl`):
  BRDF LUT + irradiance cube + roughness-mipped prefiltered cube; split-sum in
  `pbr.frag`. The **skybox** samples the prefiltered cube at a high mip
  (blurred) — sharp far features cause lightfield cross-talk.
- **sRGB** colour textures (base colour, emissive, sheen/specular/multiscatter/
  coat colour) are uploaded `VK_FORMAT_R8G8B8A8_SRGB` so the sampler decodes
  BEFORE filtering; every other slot is UNORM (`uploadTexture(tex, srgb)`, role
  chosen per referencing slot). Never decode in the shader after a UNORM fetch —
  that filters encoded values and fails glTF `TextureLinearInterpolationTest`
  (128 vs 188). **Normal mapping is tangent-free** (screen-space derivative frame).
- **stb / tinygltf:** `model_loader_gltf.cpp` uses `TINYGLTF_NO_STB_IMAGE` + a
  custom image-loader callback calling `stbi_load_from_memory`; the OBJ/FBX/USD
  backends decode textures via `model_loader_material.cpp` the same way. The stb
  *implementation* comes from `common/d3d11_renderer.cpp` on Windows and
  `common/stb_image_impl_macos.cpp` on macOS — do NOT define
  `STB_IMAGE_IMPLEMENTATION` in any model_common TU (duplicate-symbol clash).
  `model_loader_gltf.cpp` is the one TU that defines `TINYGLTF_IMPLEMENTATION`;
  `model_loader_obj.cpp` likewise owns `TINYOBJLOADER_IMPLEMENTATION`.

### Loader limits (today) → these are the next phases
- **Multi-format:** glTF/STL/OBJ/FBX/USD all load (see PORTING.md → *Multi-format
  import* for the per-backend table). **FBX now skins + animates** (ufbx skins +
  baked anim-stack clips wired into the same ModelData fields the glTF path uses;
  no blend shapes yet, and non-skinned meshes don't follow node animation);
  **USD with MaterialX OpenPBR looks loads natively** (`model_loader_mtlx.cpp`:
  a MaterialX-subset reader + per-texel graph evaluator + the same OpenPBR →
  ModelMaterial bake as `scripts/openpbr_mtlx_to_gltf.py` — keep the two in
  step; a difference is a bug in one). tinyusdz composes the scene but resolves
  `.mtlx` references to EMPTY materials, so the loader records each `.mtlx`
  reference before composition and reads USD overrides off the composed stage.
  tinyusdz is pinned to v0.9.9-rc7 (v0.9.4's sublayer resolver bug; newer tags
  are the LightUSD rename). macOS `DXR_MODELVIEWER_MODEL=<path>` picks the
  startup model; `DXR_MODELVIEWER_MTLX_MAXTEX` caps baked textures (1024).
  **Scene lights** (`LightingMode::Scene`, auto-selected when a file carries
  UsdLux / KHR_lights_punctual lights): cube shadow maps (one D32 2D array,
  layer = light*6+face; face math duplicated in pbr.frag -- change both),
  transmissive materials cast none, one calibration constant
  (`kSceneLightScale`, see docs/openpbr-to-gltf.md#scene-lights-and-cameras).
  TRAP: atlas captures are LINEAR -- never sRGB-decode them when measuring.
  macOS `DXR_MODELVIEWER_CAMERA=<name|index>` starts at a USD GeomCamera.
  **UsdPreviewSurface honours base-color/emissive textures + PBR factors** but not
  normal/metallic-roughness maps yet. Non-glTF material fidelity is best-effort
  (Phong→MR shim for OBJ/FBX).
- **No Draco** mesh compression, **no KTX2/Basis** textures (stb = PNG/JPEG only).
See **PORTING.md** for the phased roadmap.

## Build

**Sample models not in git.** Four browser samples (`assets/remote_samples.json`, up to
99 MB each) are assets of the `sample-models-v1` pre-release. Every build path runs
`scripts/fetch_samples.cmake` (desktop CMake configure, Gradle `fetchSampleModels`,
`build_macos.sh --installer`, `package_deb_linux.sh`, CI behind `actions/cache`), which
downloads them into the gitignored `.sample-cache/` (`DXR_MV_SAMPLE_CACHE` overrides) and
fails on a sha256 mismatch; a warm cache builds offline. Never commit them, never Git LFS
(the org's LFS budget is a $0 hard stop). Details: `model_common/browser/README.md`.

### Windows (local dev)
Use **`scripts\build-with-deps.bat`** — it sets vcvars64 + the Vulkan SDK
`PATH` then runs cmake. The bare `scripts\build_windows.bat` configures directly
when it is already inside a VS dev environment (`cl` on `PATH`) and hands off to
`build-with-deps.bat` otherwise. Neither script stages the OpenXR loader: CMake
does (`windows/CMakeLists.txt`, below). Output:
`build\windows\model_viewer_handle_vk_win.exe` (+ bundled openxr_loader.dll +
sample.glb copied next to it). `model_common` FetchContents tinygltf + glm.

**Dev-build dependency rule (don't regress).** The Windows + macOS dev builds
**auto-provision the OpenXR loader**, pinned to the same spec rev as the vendored
`openxr_includes/` headers (`XR_CURRENT_API_VERSION`, currently 1.1.51) — never
hardcode an SDK path (`C:/dev/openxr_sdk`, `C:/VulkanSDK/<ver>`); Vulkan comes
from the `VULKAN_SDK` env. A fresh clone must build with only VS 2022 + Ninja +
the Vulkan SDK. Keep all three pins equal: CI (`build-windows.yml`) == dev script
== header rev. This is a **dev clone-and-build** concern only — the released
installer always provisioned the loader via CI and bundles `openxr_loader.dll`
next to the exe, so it was never affected. (This repo is the bootstrap template
new demos are cloned from, so this script is the one to keep clean.)

How each leg does it. **Windows:** `windows/CMakeLists.txt` takes
`find_package(OpenXR CONFIG)` (`-DOpenXR_ROOT` / `-DOpenXR_DIR`, which is what CI
uses), else `FetchContent`s the prebuilt Khronos `openxr_loader_windows-<ver>.zip`
(`MODELVIEWER_OPENXR_LOADER_VERSION` + SHA256) into `build/_deps` — so ANY entry
point (either script, a bare `cmake`, VS Open-Folder) builds from a fresh clone.
Configure FAILS if that pin differs from the header rev, and `lint.yml` fails a PR
whose `build-windows.yml` pin differs from it, so the three pins cannot drift
silently. (The 2026-10-18 Windows box needed `-DOpenXR_DIR=C:/dev/openxr_sdk`
because the bare `build_windows.bat` had no provisioning at all.) **macOS:**
`build_macos.sh` builds the loader from source at the pin into
`/tmp/openxr-install-<ver>` (version-keyed, like the runtime's, so another
checkout's loader in `/tmp` is never picked up) and warns if the pin differs from
the headers. Linux deliberately stays on 1.1.43 (below).

**Offline / flaky-network builds.** A fresh configure downloads the OpenXR
loader zip plus four git deps (`displayxr_common`, `tinygltf`, `glm`, `tinyusdz`
— the big one — and, on macOS, the OpenXR-SDK source). Each `FetchContent` name
takes a local copy instead, so a VPN that drops clones need not block a build:
`-DFETCHCONTENT_SOURCE_DIR_OPENXR_LOADER=<extracted openxr_loader_windows-1.1.51.zip>`
(the dir holding the top-level `OpenXRConfig.cmake`; `-DOpenXR_ROOT=<same dir>`
also works), `-DFETCHCONTENT_SOURCE_DIR_TINYUSDZ=<tinyusdz checkout at v0.9.9-rc7>`,
likewise `_TINYGLTF` (v2.9.3), `_GLM` (1.0.1), `_DISPLAYXR_COMMON` (the tag in
`common/CMakeLists.txt`). The local copy must be at the pinned tag — CMake does
not check. Both Windows scripts forward extra arguments to the configure step
(`scripts\build_windows.bat -DFETCHCONTENT_SOURCE_DIR_TINYUSDZ=C:/deps/tinyusdz`).
Once a `build/` tree has populated everything, `-DFETCHCONTENT_FULLY_DISCONNECTED=ON`
reconfigures with no network at all. macOS: `OPENXR_SDK_SRC=<OpenXR-SDK-Source
checkout> ./scripts/build_macos.sh` skips the loader clone, and `build_macos.sh`
forwards any `-D…` argument to its configure step too. (displayxr-common may
also fetch the Khronos headers as `OPENXR_SDK_HEADERS`; same override.)

### macOS (local dev)
`./scripts/build_macos.sh` (builds the OpenXR loader from source, pulls
Vulkan/MoltenVK via brew). Run via **`./scripts/run_macos_dev.sh`**, not the
bare binary (the dev launcher aligns the app + runtime on one Vulkan loader).
`./scripts/build_macos.sh --installer` builds the `.pkg`.

### Linux (local dev — runs on real hardware)
`./scripts/build_linux.sh` builds `build/linux/model_viewer_handle_vk_linux`
(system Vulkan via `libvulkan-dev`, OpenXR loader built from source pinned to
release **1.1.43** — do NOT bump). The Linux entry point (`linux/main.cpp`) is a
**HANDLE app** and **one binary for X11 and native Wayland**. Its window is
displayxr-common's `displayxr::linux_window` (`dxr_linux_window.h`), the one
Linux window implementation, shared with the runtime's test apps and the other
demos. **Never copy window code back into this repo.** The window passes
`XR_DXR_xlib_window_binding` or `XR_DXR_wayland_surface_binding`, so the
runtime weaves window-relative.

The platform is picked by capability at startup, never from session
environment variables. `--platform=x11|wayland|auto` selects it, and the
default is `auto`, which picks native Wayland when the compositor is ready and
X11 otherwise (XWayland counts). "Ready" means the compositor offers
fractional-scale and viewporter, and the window-geometry extension is live on
D-Bus. Ubuntu 22.04 therefore gets X11. The verdict is logged on every auto
run. On native Wayland the drag is phase-snapped through the compositor's drag
lattice, which needs the extension version that serves it.

Hosted-NULL survives only as the fallback when no window system answers. That
fallback is what keeps the target compiling and startable on a headless CI
runner. The app was first validated on real hardware 2026-09-20, on a
3840x2160 panel under Ubuntu 26.04 / GNOME Wayland, running as an X11/XWayland
client: it renders and weaves.
`linux/stb_image_impl_linux.cpp` supplies the single `STB_IMAGE_IMPLEMENTATION`
TU (displayxr::common only ships it for Win/macOS). Dev run (needs a Linux
runtime + GPU + X server): `build/linux/run_modelviewer_linux.sh`. CI:
`.github/workflows/build-linux.yml` (dispatch + `linux*` branches only —
non-required until reliably green).

**Input parity with Windows, and the two places it deliberately diverges.**
The Linux leg transliterates `windows/main.cpp` plus displayxr-common's
`input_handler.cpp` (which is `<windows.h>`-gated and cannot be linked here),
sensitivities and clamps included — LMB-drag orbit at 0.005 rad/px with the
±1.4 rad pitch clamp, double-click focus, wheel zoom with the Shift/Ctrl/Alt
variants, WASDEQ, SPACE, C, V, 0-8, I, M, N, K, L, G, `[`/`]`, `-`/`=`,
Ctrl+O, F11, P-then-X/Y/Z, ESC. Keys come from the window helper as X11
keysyms on both backends, so the one key switch serves X11 and Wayland. Two
divergences, both forced by the Linux window systems:

1. **The app owns the window drag, so the decorations are client-side.**
   A windowed 3D app has to keep the woven interlace phase invariant while it
   moves. Windows gets that with an ordinary title bar because the OS modal move
   loop sends `WM_WINDOWPOSCHANGING`, proposing each step for the DP to rewrite.
   X11 has no equivalent — a WM-drawn title bar is mutter's, the drag runs in
   mutter's grab loop, and the client only learns the result via
   `ConfigureNotify` — and Wayland has no client positioning at all. So the
   window draws its own GNOME-style header bar: `displayxr::csd`, drawn by the
   window helper on both backends (`desc.x11_header_bar` on X11; the Wayland
   chrome is always on). On the ARGB visual the bar is translucent with rounded
   top corners; on an opaque visual it is opaque and square. Never re-vendor the
   painter or its glue here:
   LMB on it drags through `xrWeaveSnapWindowRectDXR` (INV-1.3, runtime #1588),
   with minimize + close buttons; RMB-drag anywhere also moves the window (the
   `dxr::RmbWindowDrag` convention). **The bar is OUTSIDE the window the runtime
   sees**, via a parent/child pair (the Windows client-area split): the
   top-level is bar + content, owns the bar (plain 2D, `XPutImage`, never in the
   atlas), gets all input, and carries the Ctrl+T XShape (bar ∪ silhouette
   offset by the bar height); a CHILD window covering exactly the content is
   what `XR_DXR_xlib_window_binding` binds, so the runtime's `get_window_metrics`
   (child geometry + root-translated origin) gives Kooima, the canvas and the
   weave present origin the visible 3D area only. Drag snapping is done in the
   content child's coordinates; only the final `XMoveWindow` shifts to the
   top-level. `MODEL_WINDOW="WxH+X+Y"` names the CONTENT rect; the top-level
   sits the bar's height above it. Fullscreen hides the bar and the child fills
   the panel exactly.
   `DXR_X11_WM_DECORATIONS=1` restores a WM-decorated, unsnapped window;
   `DXR_X11_TEST_DRAG="dx,dy,steps"` walks the window through the identical
   snap path with nobody at the mouse; `DXR_CSD_SCALE` / `DXR_CSD_FONT` override
   the bar's scale (default `Xft.dpi`/96) and title font (default fontconfig bold
   sans).
   On native Wayland there is no client positioning, so the bar and the RMB
   drag start the compositor's own move (`xdg_toplevel.move`) and the runtime
   tracks the phase through the window-geometry service.
   **`XR_DXR_weave` is strictly optional here:** the entry point is resolved at
   runtime (`DxrWeaveSnap`); when a runtime does not serve it the drag runs
   unsnapped.
2. **The viewer chrome is the on-window UI** (`displayxr::ui`, shared with
   every leg — `model_common/browser/README.md`): top bar, dock, More, the
   shortcuts sheet, toasts and the TAB info panel. `HudRenderer` (Direct2D)
   stays Windows-only and is not used for it.
   The dock is a bottom bar in portrait and a right-edge rail in landscape;
   every leg fits and centres the model on the FULL window, chrome or not, so
   it never moves or resizes when the chrome auto-hides; the chrome is a
   translucent overlay (`kChromeGlassAlpha`, `browser_hud.cpp`).
   `DXR_MODELVIEWER_FIT_SAFE_AREA=1` (Android `debug.dxr.mv.fit_safe_area 1`)
   restores framing in the rect the chrome leaves, for comparison; the one
   switch is `SafeAreaFrom()` in `common/model_safe_area.h`. A setting change shows
   the kit's setting chip, derived from `ViewerState` in `browser_hud.cpp`;
   keyboard shortcuts no longer poke the chrome back in 3D. macOS dev lever:
   `kill -USR2 <pid>` cycles the lighting (as `kill -USR1` toggles Ctrl+T).

**Transparent background (Ctrl+T) + click-through — Windows parity.** The window
is always created on a 32-bit ARGB visual and the session with
`XR_DXR_xlib_window_binding`'s `transparentBackgroundEnabled = XR_TRUE`, exactly
as `windows/xr_session.cpp` does unconditionally: the runtime fixes the
swapchain's compositeAlpha at `xrCreateSession`, so Ctrl+T can only change what
the app draws (alpha-0 clear + no skybox), never the session. On Wayland the
same flag rides `XR_DXR_wayland_surface_binding`. Transparent mode sets an
input region (applied by the window helper: an XShape **ShapeInput** region on
X11, the surface's input region on Wayland) from the frame's own rendered alpha
(`linux/clickthrough.{h,cpp}`: downscale-blit of the first+last view tiles out of
the atlas, fence-pipelined HOST_CACHED readback, alpha > 8, 1-texel dilation,
run/band-folded rects — the Windows `dxr::ClickThroughRegion` recipe with the
avatar's X11 application code), so clicks land on the model and pass through
elsewhere; it also sets keep-above (`_NET_WM_STATE_ABOVE` on X11, Windows'
HWND_TOPMOST; Wayland has no protocol for it). Opaque
mode drops the shape and the ABOVE state. It does NOT re-render the model into a
scratch raster the way `displayxr-demo-avatar/linux/clickthrough.cpp` does: this
repo's `renderEye` remakes its targets when `imageWidth/imageHeight` change, so a
second, smaller image would recreate them every frame. `MODEL_TRANSPARENT=1`
(or `--transparent`) starts transparent; `MODEL_TRANSPARENT=0` turns the
capability off (root visual, `XR_FALSE`) — the exact pre-transparency behaviour —
and Ctrl+T then refuses with a log line rather than drawing black. Levers shared
with Windows: `DXR_CLICKTHROUGH_TEXEL_PX` / `_DILATE` / `_ALPHA`. The silhouette
is the RMB drag target in transparent mode; if it shrinks below 64×64 px of
window area the shape is dropped so the window stays reachable.

Still absent on Linux: the capture-flash overlay, drag-and-drop (XDND), the
`displayxr-view:` protocol handler, and the `--src` URL download. The positional
model path, `--vh` and `--transparent` DO work (`dxr::ParseLaunchArgs`); the
other launch flags are parsed and reported as unsupported rather than ignored
silently. Note `launch_args.h` must be included **before** the X11 headers —
`<X11/X.h>` `#define`s `None`, which mangles `dxr::LaunchSrcKind::None`.

**macOS: transparent background (Ctrl+T / Cmd+T) + click-through (#181).**
Same contract as Windows/Linux: the session ALWAYS chains
`XrCocoaWindowBindingCreateInfoDXR.transparentBackgroundEnabled = XR_TRUE`
(the runtime fixes `CAMetalLayer.opaque` at `xrCreateSession`), the app's own
NSWindow is created non-opaque with a clear background and its CAMetalLayer
`opaque = NO`, and the toggle only changes what the app draws (alpha-0 clear,
no skybox; `RenderPlaceholder` clears to alpha 0 too). Opaque frames are alpha
255 everywhere, so a runtime that probes the atlas alpha per frame sees nothing
to composite. Plain `T` is unbound (eye-tracking MANAGED/MANUAL switching is a
cube-test-app key; the demos stay on MANAGED). `MODEL_TRANSPARENT=1` /
`--transparent` start transparent (`main(argc, argv)` now runs
`dxr::ParseLaunchArgs`: positional model path, `--vh`, `--transparent`; the
rest of the undock flags log "not supported on macOS"); `MODEL_TRANSPARENT=0`
= `XR_FALSE`, opaque window, Ctrl+T refuses with a log line + toast.
Transparent mode: `NSFloatingWindowLevel` (keep-above; fullscreen keeps its
own level), no window shadow, no chrome, auto-orbit held while
standalone, `dxr::ResolveClipPlanes` far at the ZDP when the runtime gives no
budget. **Click-through** (`macos/clickthrough.{h,cpp}`): the Linux coverage
readback verbatim (first+last view tile, fence-pipelined HOST_CACHED,
alpha > 8, 1-texel dilation, `DXR_CLICKTHROUGH_TEXEL_PX` / `_DILATE` /
`_ALPHA`), but Cocoa has no input region, so `UpdateClickThrough()` polls
`[NSEvent mouseLocation]` every frame and sets `NSWindow.ignoresMouseEvents`
for the point under the cursor — a window that ignores the mouse gets no
mouse-moved events, so it could never turn itself back on from window events.
Never flips while a button is held; in see-through there is no on-window chrome
(`displayxr::ui` draws nothing then), so only the silhouette takes clicks; below 64×64 px of silhouette the window stays
clickable. Test levers: `kill -USR1 <pid>` = Ctrl+T (no TCC needed), and
`DXR_MODELVIEWER_ALPHA_PROBE=1` logs the raw alpha the app submits
(min/max/zero/full, from the same readback, also in opaque mode) plus the
click-through decision every ~2 s. On a weaving panel the see-through needs the
runtime's live desktop capture (runtime#2264, leia-plugin#418); sim_display
is alpha-native and works today.

### CI (`.github/workflows/`)
`build-windows.yml` + `build-macos.yml` run on **`pull_request` + push to main**
(build-validation — they compile the app + installer/.pkg, nothing publishes)
and on **`v*` tags** (release: build + attach both installers to the GH Release +
dispatch `versions-bump` to displayxr-runtime). So every PR is build-checked on
both platforms — keep it that way.

## Self-verifying a render (no 3D display needed)
**Transmission colour-space probe (#75).** `DXR_MODELVIEWER_TRANSMISSION_PROBE=1`
makes every transmissive surface output its raw scene sample through the
shader's own display transform instead of shading it (thickness forced to 0, mip
0). On `assets/transmission_test.glb` all six transmissive spheres must then
reproduce the backdrop and vanish, leaving only the opaque control (sphere 0).
`scripts/check_transmission_probe.py <atlas.png>` asserts it (exit 0/1);
`--report` runs the same measurement on a normally-shaded capture and prints the
signed per-channel sphere-minus-backdrop table. Both it and
`scripts/probe_refraction.py` locate geometry via `scripts/transmission_test_scene.py`,
which derives sphere positions from the **backdrop plate** — never by segmenting
the sphere row (the spheres this asset exists to measure are the invisible ones)
and never against a full-row median (on the sphere row the spheres span >50% of
the plate, so that reference is contaminated — the trap that produced every
wrong number in #75). Always capture with `DXR_MODELVIEWER_DETERMINISTIC=1`.

**Hands without hardware (`sim_input`).** The runtime's `sim_input` provider
serves scripted 26-joint hands (circle + curl wave; the curl pinches, tips reach
~1 cm). macOS dev recipe against the runtime's dev package:

```bash
DXR_SIM_INPUT=1 DXR_INPUT_SIM_INPUT_ENABLE=1 \
DXR_MODELVIEWER_HANDS_OFFSET_M=0,1.45,-0.6 ./scripts/run_macos_dev.sh
# then, for the vk_native compositor:
touch "$TMPDIR/displayxr_atlas_trigger"; sleep 3; open "$TMPDIR/displayxr_atlas.png"
```

Expect `hands: XR_EXT_hand_tracking live`, `HandRenderer: ready`, `Hands
detected`, and a `hands: L … tips=NNmm PINCH|open …` trace every ~5 s in the
log. TRAP: `sim_input` scripts its circles in ROOT space, ~1.45 m below the
display plane (runtime LOCAL = root + 1.6 m, ADR-024), so without the offset
the hands are 1.45 m under the panel and never in any view; the offset is a
test aid, not a product setting. `DXR_MODELVIEWER_PINCH_M=0.001` disables
pinches so auto-orbit can show the model turning under stationary hands.
`displayPlanePose` in LOCAL varies between sessions (seen at z = 0 and
z = −0.19); `HandRigMap` reads it every frame, so nothing depends on it.

Pass a model path as the first CLI arg to skip auto-load
(`model_viewer_handle_vk_win.exe <path.glb>`), then press **`I`** to dump the
multi-view atlas to `%USERPROFILE%\Pictures\DisplayXR\<model>-<cols>_<rows>x<n>.png`
(skipped for 1×1 mono layouts) — readable to eyeball geometry/shading/framing
without a glasses-free display. To drive it headlessly, launch the exe then
`AppActivate` its window (title `DXR Model Viewer`) + SendKeys `i` via
`WScript.Shell`, and read the newest PNG in that dir. Caveat: the capture is a
single arbitrary frame — for animated models the timing is uncontrolled, so a
"wrong" pose/face-on grab means bad luck, not a bug; recapture.

## Shell tile
`windows/displayxr/` + `macos/displayxr/` carry the `.displayxr.json` sidecar +
**per-app-named** icons `model_viewer_icon.png` (2D) + `model_viewer_icon_sbs.png`
(3D, sbs-lr). The names MUST be unique: the shell's `%ProgramData%\DisplayXR\apps\`
dir is shared by all demos and icon paths resolve relative to it — generic
`icon.png` collides (it clobbered the gaussiansplat demo once). The icons are a
square-cropped render of the bundled model. `scripts\dev_register.bat` points
the shell launcher at your dev build.

## Releasing
Tag `vX.Y.Z` → CI builds both installers, attaches them to the GH Release, and
dispatches `versions-bump` (`modelviewer_demo` field) to displayxr-runtime,
which mirrors `versions.json` to `displayxr-installer`. The Windows meta-installer
bundle ships this demo (`/installer-release` on the bundle, when ready).
Independent cadence from the runtime.

## Coding conventions
- C++17/20, Vulkan 1.0+, Objective-C++ on macOS.
- `lower_snake_case` files/functions, `PascalCase` C++ types.
- **Multiview-first language**: `tile` / `view` / `atlas`. NEVER `stereo`,
  `left+right eye`, or `SBS` in code/comments/docs/chat (the SBS *logo layout*
  string `sbs-lr` is the one allowed exception — it's the manifest schema value).
- CMake breaks on spaces in dev paths; quote paths, use relative manifest paths.

## Sibling repos
| Repo | Purpose |
|---|---|
| [`displayxr-runtime`](https://github.com/DisplayXR/displayxr-runtime) | The runtime (+ versions.json hub, release skills). |
| [`displayxr-demo-gaussiansplat`](https://github.com/DisplayXR/displayxr-demo-gaussiansplat) | Sibling splat-viewer demo; shares the `common/` view math. |
| [`displayxr-installer`](https://github.com/DisplayXR/displayxr-installer) | Windows meta-installer bundle (chains this demo). |
| [`displayxr-shell-releases`](https://github.com/DisplayXR/displayxr-shell-releases) | Shell installer (optional add-on). |

## MCP atlas capture (agent-side debugging)

`.mcp.json` registers the `displayxr` MCP server — the DisplayXR MCP adapter
installed by `DisplayXRMCPSetup` (`HKLM\Software\DisplayXR\Capabilities\MCP`).
When that capability is installed, **every OpenXR app process hosts an
in-process MCP server**, so a running `model_viewer_handle_vk_win` exposes:

- `capture_frame` — writes the composed atlas as
  `%TEMP%\displayxr-mcp-capture-<pid>-<frame>.png` and returns the path
  (modes: `post-compose` default, `projection-only`). Read the PNG to see
  exactly what the display processor receives, per tile.
- `diff_projection`, `get_kooima_params`, `get_submitted_projection`,
  `get_display_info`, `get_runtime_metrics`, `tail_log`.

Workflow:

1. **Launch the app first**, then start the Claude session — or run `/mcp` →
   reconnect `displayxr` after launching (the adapter binds at spawn time).
2. `--target auto` attaches shell → service → unique app PID. If more than
   one OpenXR app is running, pin it: change args to `--target pid:<pid>`.
3. Call `capture_frame`, then Read the returned PNG path.

Non-Windows: set `DISPLAYXR_MCP_ADAPTER` to the adapter's install path before
launching Claude (the `.mcp.json` default is the Windows path).

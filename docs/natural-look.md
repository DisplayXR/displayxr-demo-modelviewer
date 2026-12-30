# Natural look

The default look under Sky lighting (not with an HDRI, nor in the Room, Studio and
Scene modes). It keeps the `bright` light weights and changes how materials answer to
them, so cloth, leather, stone and fur do not read as plastic.

## Materials (`pbr.frag`, `natural`)

- **White is not 1.0.** Textures often store white as 1.0; white stone, fur or cloth
  reflects about 0.6. Base colour above 0.30 is compressed (non-metals only), so the
  lit side keeps its shape.
- **No plastic coat.** The environment's reflection is made grey (the sky is blue),
  and rough non-metals lose most of the pale rim at grazing angles.
- **Calmer colour.** Saturation x 0.68 on display values. Strong paint colours
  (saturation above about 0.7) keep theirs.
- **Comfort ceiling.** The brightest channel rolls off above display 0.62 towards 0.88.
  Large near-white areas are hard to look at in 3D and show crosstalk first.

## Contact shading (`contactVis`, `recordShadowPass`)

Creases, straps and undersides get darker where the model blocks the light.

- Orthographic 1024 shadow maps: layer 0 is the key light, layers 2-7 are six evenly
  spread open-sky directions. Their mean visibility scales the ambient occlusion.
- The six directions are fixed to the model, so turning it redraws only layer 0.
- Still models only. A model with animation clips goes without: redrawing all seven maps
  every frame costs too much, and spreading them over frames made the shading trail the
  motion visibly.
- Transmissive surfaces are left out: they take their own diffuse light back out, and
  dimming one side of that difference made it negative (white patches on Dexi's eyes).

Off by default on Android. Measured on a phone (1080x2400, two views, ms of GPU time per
frame, one run with `GPUTIME=2`):

| Model | Plain | Materials | + contact, maps frozen | + contact, maps redrawn |
|---|---|---|---|---|
| Dexi | 21.0 | 22.0 | 29.6 | 34.1 |
| Jetpack Cat | 11.0 | 11.4 | 16.8 | 18.4 |
| Monster Hunter | 10.8 | 11.6 | 16.4 | 17.0 |

## Textures

Anisotropic filtering (up to 8x) and a -0.5 mip bias, where the GPU supports it.

## Moving vertices

Meshes with morph targets, and the joint matrices, are written by the CPU every frame
and read by the GPU once per view and per shadow map. They live in GPU memory that the
CPU can write (`modelCreateDynamicBuffer`), with system memory as the fallback. From
system memory each read crossed PCIe: Dexi took about 17 ms per frame, now about 1.2 ms
(RTX 3080 Laptop, plain look).

## Switches

| Desktop variable | Android property | Values |
|---|---|---|
| `DXR_MODELVIEWER_NATURAL` | `debug.dxr.mv.natural` | 0 old look, 1 materials only, 2 materials and contact shading. Default: 2 on desktop, 1 on Android |
| `DXR_MODELVIEWER_TEXSHARP` | `debug.dxr.mv.texsharp` | 0 turns the sharper filtering off |
| `DXR_MODELVIEWER_GPUTIME` | `debug.dxr.mv.gputime` | 1 logs the mean GPU time per frame; 2 switches between the variants every 30 frames in one run and logs each one's time (`GPUAB`); 3 logs the mean GPU time of each render pass and copy (`GPU stages`), and the frame structure once |
| `DXR_MODELVIEWER_SKIP` | `debug.dxr.mv.skip` | Debug only, a comma list: `backdrop`, `model`, `ibl`. Leaves that out, so that its cost shows as a difference |
| `DXR_MODELVIEWER_NOLINEAR` | `debug.dxr.mv.nolinear` | Default on: a frame without glass is drawn in a pass that has no scene-linear attachment. 0 keeps that attachment in every frame, as before |
| `DXR_MODELVIEWER_FITTARGETS` | `debug.dxr.mv.fittargets` | Default on: the render targets are the size of one view. 0 makes them the size of the whole image, as before |

Compare variants with `GPUTIME=2`, not across runs: GPU clocks and random animation
clips change the time more than the look does.

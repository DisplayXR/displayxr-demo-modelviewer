# Backdrop wall

What the viewer draws behind the model in opaque mode: a soft wall a little
behind the glass, tinted from the model. It gives the model a room to stand in
and a lit, low-contrast surround. The background is never black.

## What it is

- **A plane behind the display, fixed to the display.** The wall is the plane
  `z = -d` of the locate space (the display plane is `z = 0` under the fixed
  rig, `common/model_orbit.h`). The sky pass's fullscreen triangle intersects
  each pixel's view ray with it (`shaders/skybox.frag`, `backdropWall`), so
  every view sees the wall from its own position: it has real depth and it
  slides behind the model when the viewer's head moves. It does not turn or
  zoom with the model.
- **Never depth tested.** It is drawn first, with depth test and write off, so
  it cannot cut into the model or z-fight it at any trackball angle or zoom.
- **A light pool plus visible structure.** Lightness falls from the pool's centre to
  60% at the corners (Gaussian, sigma 0.6 display heights), like the radial glow
  of the Leia viewer's background. On top, three octaves of smooth value noise
  fixed to the wall (broad clouds, mottle, fine grain), at most 14% around the
  local lightness. The mottle is
  aperiodic on purpose: a regular grid or dot pattern gives false matches
  between views.
- **Feature size grows with depth.** The mottle's period is `0.6 x d`, about
  six times the disparity at the wall, so a crosstalk ghost falls inside a
  feature and reads as slight softening.

## Depth

All in display heights (vH), measured from the canvas the view frustum cuts out
of the display plane.

- Rest depth: 1.0 vH behind the glass.
- `rear` is how far behind the glass the model's bounding sphere can reach at
  the current zoom, whatever way it is turned.
- `d = clamp(rear / 0.85, rest, 2.0)`: the wall stays at rest until a
  zoomed-in model would reach it, then moves back, and stops at 2.0 vH.
- The mottle fades out between `rear` = 1.2 and 2.0 vH. Before the model could
  reach the wall's depth, the wall is a plain gradient with no disparity signal
  left to conflict with.

## Colour

Computed once per model at load (`ModelRenderer::computeBackdropPalette`):

- The model's average colour is the area-weighted base colour (factor x texel
  at the triangle centroid) over about 4,000 triangles. Transmissive and
  near-transparent surfaces are skipped. It is unlit albedo, so it does not
  change with the lighting mode.
- In OKLab: the hue is kept; chroma is cut to 70% and capped at 0.07 (below
  0.02 the wall is grey); the pool's centre lightness follows the model's
  (92% of it), held between 0.50 and 0.82. The wall is close to the model in
  brightness on purpose: crosstalk shows as a ghost where the model and its
  surround differ a lot, so a white model gets a light wall and no model gets
  a dark one. (v0.42.0 did the opposite and put a white helmet on dark grey.)
- A model switch eases the colour over 0.4 s.

The wall is an authored display colour: it does not go through the scene's
tone curve. Its scene-linear twin is written too, so transmissive materials
refract the wall. The IBL is unchanged: the model is still lit and reflected by
the sky, studio or room environment.

## When the sky is drawn instead

- `DXR_MODELVIEWER_BACKDROP=sky` (Android: `debug.dxr.mv.backdrop sky`).
- A loaded HDRI: the person chose that environment, so it stays the background.
- `LightingMode::Scene`: the asset's own lights and the view ride with the
  model there.
- No scene transform (the Windows camera fallback without `XR_DXR_view_rig`).

Transparent mode draws nothing, as before.

## Knobs

| Desktop env | Android prop | Default | Meaning |
|---|---|---|---|
| `DXR_MODELVIEWER_BACKDROP` | `debug.dxr.mv.backdrop` | `wall` | `wall` or `sky`. There is no off. |
| `DXR_MODELVIEWER_BACKDROP_DEPTH` | `debug.dxr.mv.backdrop_depth` | 1.0 | rest depth behind the glass, vH (0.3 to 2.0) |
| `DXR_MODELVIEWER_BACKDROP_CONTRAST` | `debug.dxr.mv.backdrop_contrast` | 0.14 | structure amplitude (0 to 0.3) |

Each load logs one `Backdrop: wall|sky - model average ... -> wall ...` line.

## Known limits

- The internal colour target is 8-bit and holds linear values under an sRGB
  swapchain, where a dark gradient has few codes. The wall is dithered by one
  code; it reads as fine grain.
- Shiny metals reflect the sky while standing in front of the wall.
- The albedo average misrepresents chrome and emissive-only models.
- The numbers above were chosen on a 2D simulation. Contrast, rest depth and
  the colour rule still need tuning by eye on a panel.

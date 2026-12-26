# Backdrop wall

What the viewer draws behind the model in opaque mode: a soft wall a little
behind the glass, tinted from the model. It gives the model a room to stand in
and a lit, low-contrast surround. The background is never black.

**Portrait.** "Display height" in this document means the canvas's short side. In
landscape that is the height. In portrait it is the width, so the wall keeps the same
physical depth and the glow the same physical size when the device is turned.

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
- **A smooth halo.** One Gaussian spot behind the model, a little above the
  centre, 0.78 display heights wide, fading from centre to edge with no rim
  (measured on the installed Leia viewer). The centre is held at display 0.55 on
  the tint's brightest channel, so a light model never gets a white wall behind
  it; the edge is at most 35% of the centre (linear) or 0.24. A fine two-octave
  grain fixed to the wall (5%) carries the wall's disparity.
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
- The tint is the Leia viewer's rule (`ApplyTintBackground.cs`): the average
  colour in sRGB, scaled up with its hue kept until the smallest channel is at
  least 0.23 (that app uses 0.26; at 0.26 a dark model such as the red
  sentinel robot stood in front of a wall brighter than its own edges). The
  wall is glow x 2 x tint, computed in sRGB as that app does.
  The brightest channel is capped at 0.75.
  (The Leia viewer averages a lit render; this averages albedo.)
- A model switch eases the colour over 0.4 s.

The wall is an authored display colour: it does not go through the scene's
tone curve. Under the Sky lighting it is scaled by the look's wall gain (0.8,
linear, for the default `bright` look and for `rich`; 1 for `fit` and in every other mode), so
that when the rig is re-weighted the wall keeps its luminance relation to the
lit model.

**Why the wall is tinted from the model, and not a dark neutral grey.** On a
lenticular panel a backdrop much darker than the model, or of another hue,
makes the silhouette edge a high-contrast step, and that step is what shows as
crosstalk (ghost edges around the model). A dark neutral wall makes the model
look richer on a flat screen and worse on the panel. Measured as the mean
step across the silhouette (model edge band against the adjacent wall band,
24 px windows, 2560x1440 capture, the default `bright` look), the neutral wall
raised it on seven of eight sample models and left the eighth (the sentinel
robot) level at 13, e.g. the helmet 31 -> 50, the sneaker 51 -> 80 and the
marble bust 70 -> 143 (sRGB luma, 0-255). `DXR_MODELVIEWER_BACKDROP_TINT=neutral` draws it, for
reference only. Its scene-linear twin is written too, so transmissive materials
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
| `DXR_MODELVIEWER_BACKDROP_DEPTH` | `debug.dxr.mv.backdrop_depth` | 1.08 | rest depth behind the glass, vH (0.3 to 2.0) |
| `DXR_MODELVIEWER_BACKDROP_CONTRAST` | `debug.dxr.mv.backdrop_contrast` | 0.05 | grain amplitude (0 to 0.3) |
| `DXR_MODELVIEWER_BACKDROP_TINT` | `debug.dxr.mv.backdrop_tint` | `model` | `model`, `neutral` (a dark grey wall: reference only, more crosstalk) or, desktop only, `key` (a plain green wall for cutting the model out of a capture) |

Each load logs one `Backdrop: wall|sky - model average ... -> wall ...` line.

## Known limits

- The internal colour target is 8-bit and holds linear values under an sRGB
  swapchain, where a dark gradient has few codes. The wall is dithered by one
  code; it reads as fine grain.
- Shiny metals reflect the sky while standing in front of the wall.
- The albedo average misrepresents chrome and emissive-only models.
- The numbers above were chosen on a 2D simulation. Contrast, rest depth and
  the colour rule still need tuning by eye on a panel.

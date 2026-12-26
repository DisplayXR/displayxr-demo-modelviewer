// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// pbr.frag's feature bits: specialization constant 0 (kFeatures), one bit per
// optional part of the shader. Nothing but #defines, so it is included by BOTH
// pbr.frag and model_renderer.h, like material_slots.glsl.
//
// Why: pbr.frag is one shader for every glTF material extension. Each part is
// already behind a uniform branch, so a material without sheen never RUNS the
// sheen code, but the compiler still allocates registers for the heaviest
// path in the whole shader, and on a mobile GPU the register count decides how
// many fragments are in flight. ModelRenderer specialises the shader per
// material (ModelRenderer::materialFeatures) and per lighting mode
// (ModelRenderer::globalFeatures), so the driver compiles each part out where
// it cannot run.
//
// The rule that keeps the picture unchanged: a bit may be cleared only where
// the dynamic branch it removes would not have been taken (or would have been
// an exact identity) for that material. The default value of kFeatures is
// every bit set: the unspecialised shader is exactly the old one, and it is
// what DXR_MODELVIEWER_SHADER_VARIANTS=0 (debug.dxr.mv.shadervariants 0) draws
// with, for A/B.

// Per material.
#define MV_FEAT_ALPHA_MASK     0x0001u  // alphaMode MASK: alpha test + sample coverage
#define MV_FEAT_ALPHA_BLEND    0x0002u  // alphaMode BLEND: premultiplied output
#define MV_FEAT_EXT_TEX        0x0004u  // some KHR_materials_* texture slot is bound
#define MV_FEAT_SHEEN          0x0008u  // KHR_materials_sheen (sheen colour > 0, no fuzz)
#define MV_FEAT_COAT           0x0010u  // KHR_materials_clearcoat / _coat (factor > 0)
#define MV_FEAT_TRANSMISSION   0x0020u  // KHR_materials_transmission (+ volume, scatter)
#define MV_FEAT_IRIDESCENCE    0x0040u  // KHR_materials_iridescence
#define MV_FEAT_ANISOTROPY     0x0080u  // KHR_materials_anisotropy
#define MV_FEAT_FUZZ           0x0100u  // KHR_materials_fuzz
#define MV_FEAT_DIFFUSE_ROUGH  0x0200u  // KHR_materials_diffuse_roughness
#define MV_FEAT_EMISSIVE       0x0400u  // emissive factor > 0 (else emissive is 0)
#define MV_FEAT_OCCLUSION      0x0800u  // occlusion texture bound (else ao is 1)
// Per frame (lighting mode and debug switches).
#define MV_FEAT_SCENE_LIGHTS   0x1000u  // LightingMode::Scene with lights
#define MV_FEAT_STUDIO         0x2000u  // LightingMode::Studio rig
#define MV_FEAT_DEBUG          0x4000u  // facing / transmission probe, Leia Viewer reference
#define MV_FEAT_NATURAL        0x8000u  // Sky mode: natural materials + contact shading
#define MV_FEAT_ALL            0xFFFFu

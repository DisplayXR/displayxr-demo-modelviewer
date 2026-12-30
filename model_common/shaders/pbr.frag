// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Metallic-roughness PBR fragment shader (Cook-Torrance GGX) with the full
// glTF material texture set (base-color, metallic-roughness, normal, occlusion,
// emissive), sRGB-correct sampling (hardware-decoded _SRGB colour textures,
// see ModelRenderer::uploadTexture), tangent-free normal mapping (Schüler's
// cotangent frame from screen-space derivatives), one directional light,
// image-based lighting (irradiance + prefiltered specular + BRDF LUT, baked
// from the active environment), the tier-1 KHR_materials_* layers, and an
// explicit exposure + named tone curve (tonemap.glsl). See ../../PORTING.md.
#version 450
#extension GL_GOOGLE_include_directive : require
#include "tonemap.glsl"
#define SHEEN_PI 3.14159265359
#include "sheen.glsl"
// MV_TEX_SLOTS / MV_MAT_VEC4S. Shared verbatim with model_renderer.h — the
// material SSBO's stride depends on both, and #81 is what a divergence looks
// like. Do not re-spell either number here.
#include "material_slots.glsl"
#include "scene_lights.glsl"
#include "pbr_features.glsl"

// Specialization constant 0: which optional parts this pipeline keeps. Every
// bit set (the default) is the whole shader; see pbr_features.glsl for the
// rule that lets ModelRenderer clear one.
layout(constant_id = 0) const uint kFeatures = MV_FEAT_ALL;
// Debug only (DXR_MODELVIEWER_SKIP=ibl): constants instead of the environment and
// BRDF-table lookups, to find what the lookups cost. Never set otherwise.
layout(constant_id = 1) const bool kFlatEnv = false;
const bool F_ALPHA_MASK    = (kFeatures & MV_FEAT_ALPHA_MASK) != 0u;
const bool F_ALPHA_BLEND   = (kFeatures & MV_FEAT_ALPHA_BLEND) != 0u;
const bool F_EXT_TEX       = (kFeatures & MV_FEAT_EXT_TEX) != 0u;
const bool F_SHEEN         = (kFeatures & MV_FEAT_SHEEN) != 0u;
const bool F_COAT          = (kFeatures & MV_FEAT_COAT) != 0u;
const bool F_TRANSMISSION  = (kFeatures & MV_FEAT_TRANSMISSION) != 0u;
const bool F_IRIDESCENCE   = (kFeatures & MV_FEAT_IRIDESCENCE) != 0u;
const bool F_ANISOTROPY    = (kFeatures & MV_FEAT_ANISOTROPY) != 0u;
const bool F_FUZZ          = (kFeatures & MV_FEAT_FUZZ) != 0u;
const bool F_DIFFUSE_ROUGH = (kFeatures & MV_FEAT_DIFFUSE_ROUGH) != 0u;
const bool F_EMISSIVE      = (kFeatures & MV_FEAT_EMISSIVE) != 0u;
const bool F_OCCLUSION     = (kFeatures & MV_FEAT_OCCLUSION) != 0u;
const bool F_SCENE_LIGHTS  = (kFeatures & MV_FEAT_SCENE_LIGHTS) != 0u;
const bool F_STUDIO        = (kFeatures & MV_FEAT_STUDIO) != 0u;
const bool F_DEBUG         = (kFeatures & MV_FEAT_DEBUG) != 0u;
const bool F_NATURAL       = (kFeatures & MV_FEAT_NATURAL) != 0u;

// The opaque build (pbr_opaque.frag.h: this file compiled with -DMV_PBR_OPAQUE,
// see MV_SHADER_VARIANTS in ../shaders.cmake). ModelRenderer uses it only for a
// pipeline whose features hold neither ALPHA_MASK nor ALPHA_BLEND, and only
// while the foreground clip is off: then no discard can be reached and the
// sample mask is always all ones, so removing both is exact. What it buys is
// the depth test BEFORE the shader. A shader that can discard or that writes
// gl_SampleMask is depth-tested after it on some tiled GPUs even when the code
// is dead at run time, so every fragment the pre-pass already hid would still
// be shaded. Keep every discard and sample-mask write behind MV_DISCARD /
// MV_WRITE_SAMPLE_MASK, or the opaque build quietly loses its point.
#ifdef MV_PBR_OPAQUE
layout(early_fragment_tests) in;
#define MV_DISCARD
#define MV_WRITE_SAMPLE_MASK()
#else
#define MV_DISCARD discard
#define MV_WRITE_SAMPLE_MASK() gl_SampleMask[0] = sampleMask
#endif

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in float inViewZ;
layout(location = 4) in vec4  inTangent;   // world-space TANGENT + handedness (0 = absent)

layout(set = 0, binding = 0) uniform UBO {
    mat4 viewProj;
    mat4 view;
    vec4 cameraPos;
    vec4 lightDir;     // .xyz = light dir, .w = clipFar (view-space; 0=off)
    mat4 invViewProj;  // (skybox only)
    mat4 scene;        // turntable: model -> world for geometry only (see UniformBlock)
    vec4 tone;         // x=exposure (2^EV), y=curve id, z=directional-light scale,
                       // w=probe SELECT: 0 = normal shading, 1 = transmission
                       //   probe (#75), 2 = facing probe (#98)
    vec4 viewport;     // xy = this eye's viewport as a fraction of the colour target,
                       // z = DXR_MODELVIEWER_KULLA_CONTY, w = DXR_MODELVIEWER_COAT_SPEC_HEMI.
                       // NEITHER is spare — every lane's owner is listed at
                       // ModelRenderer::UniformBlock; read that before borrowing one.
    // ── Studio rig (undocked-page parity) ────────────────────────────────────
    // The DisplayXR storefront's inline-3D tile lights every model with a
    // three.js three-point rig plus a hemisphere ambient, no environment map
    // and no tone curve. A model UNDOCKED from such a page (displayxr-view:)
    // has to keep looking like the tile it came out of, so the renderer can
    // reproduce that rig instead of its own analytic sky. Sky mode leaves
    // studio.x at 0 and every term below is dead code.
    vec4 studio;       // x = studio on (0/1), y = key intensity,
                       // z = hemisphere intensity, w = residual IBL scale
    vec4 studioFill;   // xyz = world dir TO the light, w = intensity
    vec4 studioRim;    // xyz = world dir TO the light, w = intensity
    vec4 hemiSky;      // rgb = linear sky colour
    vec4 hemiGround;   // rgb = linear ground colour, w = 1: opaque mode, output alpha 1
    // ── Scene lights (LightingMode::Scene); layout in scene_lights.glsl ─────────
    vec4 sceneInfo;    // x = count, y = on, z = ambient scale, w = calibration
    vec4 sceneLights[MV_MAX_SCENE_LIGHTS * MV_SCENE_LIGHT_VEC4S];
    vec4 backdrop;       // (skybox.frag only; declared to reach the lanes below)
    vec4 backdropTint;   // (skybox.frag only)
    vec4 backdropCentre; // (skybox.frag only)
    // ── Sky rig (LightingMode::Sky, the default look; ModelRenderer::kSky*) ──
    vec4 headlight;      // xyz = world dir TO the light, w = intensity (0 = off)
    vec4 skyRig;         // x = IBL diffuse scale, y = IBL specular scale,
                         // z = hemisphere ambient intensity (hemiSky/hemiGround),
                         // w = 1: render the Leia Viewer reference instead (debug)
    vec4 skyRig2;        // x = headlight specular scale, y = AO exponent,
                         // z = fill directionality, w = pre-curve contrast
    vec4 render;         // x = log2(render scale), <= 0; yzw unused
} ubo;

// Scale on EVERY environment read. Scene mode dims the sky to a fill; doing it
// at the source rather than on the summed ambient keeps the terms that are
// built from the same irradiance consistent with it -- transmission SUBTRACTS
// the diffuse ambient it replaces, so a post-sum dim made that difference
// negative and every transmissive surface (the Playground's ice-material
// baseboards, the jelly toy) came out white.
float envScale() { return (ubo.sceneInfo.y > 0.5 && ubo.sceneInfo.y < 1.5) ? ubo.sceneInfo.z : 1.0; }
// The Sky rig weights the environment's diffuse and specular halves apart
// (skyRig.xy; 1/1 in every other mode). Every irradiance read goes through the
// first and every prefiltered read through the second, so the layers built on
// the same cubes (transmission, sheen, coat, scatter, fuzz) stay consistent
// with the base lobe, the same way envScale() keeps them consistent.
float envDiffScale() { return envScale() * ubo.skyRig.x; }
float envSpecScale() { return envScale() * ubo.skyRig.y; }


layout(push_constant) uniform Push {
    mat4 model;
    vec4 baseColorFactor;  // linear (glTF factor)
    vec4 mrParams;         // x=metallic factor, y=roughness factor
    vec4 emissive;         // rgb emissive factor (linear), w = material index
} pc;

// Per-material KHR_materials_* factors (issue #70 phase 2). An SSBO rather than
// push constants because the push block is already 112 of the guaranteed 128
// bytes. Indexed by pc.emissive.w. See ModelRenderer::MaterialExtGpu.
struct MatExt {
    vec4 p0;   // ior, specularFactor, clearcoatFactor, clearcoatRoughness
    vec4 p1;   // specularColorFactor.rgb, sheenRoughness
    vec4 p2;   // sheenColorFactor.rgb, emissiveStrength
    vec4 p3;   // anisotropyStrength, anisotropyRotation, iridescenceFactor, iridescenceIor
    vec4 p4;   // iridescenceThicknessMin, iridescenceThicknessMax, transmissionFactor, thicknessFactor
    vec4 p5;   // attenuationColor.rgb, attenuationDistance
    vec4 p6;   // scatterStrength, scatterAnisotropy, -, -   (KHR_materials_scatter)
    vec4 p7;   // multiscatterColor.rgb, -
    vec4 p8;   // coatIor, coatDarkening, coatAnisoStrength, coatAnisoRotation
    vec4 p9;   // coatColor.rgb, hasCoat   (KHR_materials_coat)
    vec4 p10;  // alphaMode (0 OPAQUE, 1 MASK, 2 BLEND), alphaCutoff,
               // MSAA sample count of the pass, -   (glTF alphaMode)
    // KHR_texture_transform, one entry per texture slot (binding order).
    // MV_TEX_SLOTS, never a literal: this length IS the struct's stride, and
    // C++ derives its own from the same define (#81).
    vec4 uvXf[MV_TEX_SLOTS];   // offset.xy, scale.xy
    vec4 uvRot[MV_TEX_SLOTS];  // .x = rotation (radians), .y = texture bound (0/1)
};
layout(set = 0, binding = 1, std430) readonly buffer MatExtBuf {
    MatExt materials[];
} matExt;

// Set 1: per-material textures. Absent maps default to white / flat normal.
layout(set = 1, binding = 0) uniform sampler2D baseColorTex;
layout(set = 1, binding = 1) uniform sampler2D mrTex;
layout(set = 1, binding = 2) uniform sampler2D normalTex;
layout(set = 1, binding = 3) uniform sampler2D occlusionTex;
layout(set = 1, binding = 4) uniform sampler2D emissiveTex;
// Texture-driven variants of the KHR_materials_* factors. Each samples the
// channel its extension specifies and MULTIPLIES the factor, per glTF. Absent
// maps are bound to 1×1 white, which is the multiplicative identity — so the
// factor-only path costs one extra tap and behaves identically.
layout(set = 1, binding = 5)  uniform sampler2D clearcoatTex;        // R
layout(set = 1, binding = 6)  uniform sampler2D clearcoatRoughTex;   // G
layout(set = 1, binding = 7)  uniform sampler2D sheenColorTex;       // RGB, sRGB (_SRGB view)
layout(set = 1, binding = 8)  uniform sampler2D sheenRoughTex;       // A
layout(set = 1, binding = 9)  uniform sampler2D specularTex;         // A
layout(set = 1, binding = 10) uniform sampler2D specularColorTex;    // RGB, sRGB (_SRGB view)
layout(set = 1, binding = 11) uniform sampler2D transmissionTex;     // R
layout(set = 1, binding = 12) uniform sampler2D thicknessTex;        // G
layout(set = 1, binding = 13) uniform sampler2D scatterStrengthTex;  // A
layout(set = 1, binding = 14) uniform sampler2D multiscatterColorTex;// RGB, sRGB (_SRGB view)
layout(set = 1, binding = 15) uniform sampler2D coatColorTex;        // RGB, sRGB (_SRGB view)
layout(set = 1, binding = 16) uniform sampler2D coatAnisotropyTex;   // B = strength, RG = rotation
layout(set = 1, binding = 17) uniform sampler2D diffuseRoughTex;     // R
layout(set = 1, binding = 18) uniform sampler2D fuzzTex;             // R
layout(set = 1, binding = 19) uniform sampler2D coatNormalTex;       // tangent-space normal

// KHR_texture_transform. Slot indices match the set-1 binding order above, which
// ModelTexSlot / MaterialTexSlot also mirror (there is a static_assert on that).
const int XF_BASE_COLOR = 0, XF_MR = 1, XF_NORMAL = 2, XF_OCCLUSION = 3, XF_EMISSIVE = 4,
          XF_CLEARCOAT = 5, XF_CLEARCOAT_ROUGH = 6, XF_SHEEN_COLOR = 7, XF_SHEEN_ROUGH = 8,
          XF_SPECULAR = 9, XF_SPECULAR_COLOR = 10, XF_TRANSMISSION = 11, XF_THICKNESS = 12,
          XF_SCATTER_STRENGTH = 13, XF_MULTISCATTER_COLOR = 14,
          XF_COAT_COLOR = 15, XF_COAT_ANISOTROPY = 16,
          XF_DIFFUSE_ROUGHNESS = 17, XF_FUZZ = 18, XF_COAT_NORMAL = 19;

// Set 2: image-based lighting (generated from the analytic sky).
layout(set = 2, binding = 0) uniform samplerCube irradianceMap;   // diffuse
layout(set = 2, binding = 1) uniform samplerCube prefilteredMap;  // specular (roughness mips)
layout(set = 2, binding = 2) uniform sampler2D   brdfLUT;         // split-sum scale/bias
// The only readers of the three maps above. An if, not a ?:, so that the lookup is
// really gone under kFlatEnv.
vec3 envIrradiance(vec3 n) {
    if (kFlatEnv) return vec3(0.5);
    return texture(irradianceMap, n).rgb;
}
vec3 envPrefiltered(vec3 dir, float lod) {
    if (kFlatEnv) return vec3(0.5);
    return textureLod(prefilteredMap, dir, lod).rgb;
}
vec2 envBrdf(vec2 uv) {
    if (kFlatEnv) return vec2(0.9, 0.05);
    return texture(brdfLUT, uv).rg;
}
// Mipped copy of the opaque pass's SCENE-LINEAR colour — what transmissive
// surfaces refract against. Mip level is chosen from roughness, so a rough
// transmissive surface scatters what's behind it (KHR_materials_transmission,
// issue #70 tier 2).
//
// This holds pre-tone-map, pre-encode radiance (issue #75). It is a copy of the
// second colour attachment this shader writes below, NOT of the displayed
// image: sampling the displayed image put an already-tone-mapped (and, on a
// UNORM swapchain, already-sRGB-encoded) value into a linear `color` that then
// ran the whole tail again, which is what made glass render washed out.
layout(set = 2, binding = 3) uniform sampler2D   sceneColor;

// Sample sceneColor at `lod` without ever reading a texel the capture did not
// write. captureSceneColor() copies and mips only this eye's viewport sub-rect;
// the rest of every level is UNDEFINED memory. Scaling the UV into the sub-rect
// (ubo.viewport) is not enough on its own, for two reasons:
//   * bilinear filtering at a UV clamped to the sub-rect edge still reads the
//     neighbouring texel, which lies outside it — at a coarse level that is a
//     large block of garbage;
//   * the written extent halves by integer division (1280 -> ... -> 5 -> 2)
//     while the image's own mips halve separately (2560 -> ... -> 10 -> 5), so
//     at deep levels the written fraction drifts below ubo.viewport (2/5 != 1/2).
// A refracted ray that leaves the screen is clamped to exactly that edge, so a
// thick transmissive volume painted undefined memory — on MoltenVK as pure
// (0,G,0) patches at silhouettes. Clamping to the centre of the last WRITTEN
// texel of both levels trilinear blends makes every tap defined.
vec3 sampleSceneColor(vec2 uv, float lod) {
    lod = max(lod + ubo.render.x, 0.0);  // a smaller render: the same blur is a lower mip
    int   maxLevel = textureQueryLevels(sceneColor) - 1;
    ivec2 full0    = textureSize(sceneColor, 0);
    ivec2 written0 = ivec2(ubo.viewport.xy * vec2(full0) + 0.5);
    int   l0 = clamp(int(floor(lod)), 0, maxLevel);
    int   l1 = min(l0 + 1, maxLevel);
    vec2 hi0 = (vec2(max(written0 >> l0, ivec2(1))) - 0.5) / vec2(textureSize(sceneColor, l0));
    vec2 hi1 = (vec2(max(written0 >> l1, ivec2(1))) - 0.5) / vec2(textureSize(sceneColor, l1));
    // The low edge needs no clamp: texel 0 is always written, and the sampler
    // is CLAMP_TO_EDGE.
    return textureLod(sceneColor, min(uv, min(hi0, hi1)), lod).rgb;
}
// Sheen directional albedo E(N·V, sheenRoughness) — see sheen_lut.frag. Lets
// sheen redistribute energy rather than add it.
layout(set = 2, binding = 4) uniform sampler2D   sheenLUT;
// Scene-light shadow cubes: light i's six faces are layers i*6 .. i*6+5 of one
// depth array (see ModelRenderer::recordShadowPass -- the face table and the
// projection below must match it exactly).
layout(set = 2, binding = 5) uniform sampler2DArrayShadow sceneShadowMap;

// Visibility of scene light `li` (at lightPos) from surface point P, normal Ng.
// l3 = (shadowed, near, far, radius). Face = major axis of the light->P vector,
// order +X -X +Y -Y +Z -Z; per face, s = normalize(cross(fwd, up)), u =
// cross(s, fwd), uv = (d.s, d.u)/(d.fwd)*0.5+0.5, depth = perspectiveRH_ZO's
// far*(z - near)/(z*(far - near)). Normal offset scales with the texel's world
// size at that distance; 4 taps of the hardware 2x2 compare.
float sceneShadow(int li, vec3 lightPos, vec3 P, vec3 Ng, vec4 l3) {
    if (l3.x < 0.5) return 1.0;
    float texel = 2.0 / float(textureSize(sceneShadowMap, 0).x);   // NDC units per texel
    vec3 d0 = P - lightPos;
    float dist0 = length(d0);
    vec3 Pb = P + Ng * (1.5 * texel * dist0);
    vec3 d = Pb - lightPos;
    vec3 ad = abs(d);
    int face;
    if (ad.x >= ad.y && ad.x >= ad.z) face = d.x > 0.0 ? 0 : 1;
    else if (ad.y >= ad.z)            face = d.y > 0.0 ? 2 : 3;
    else                              face = d.z > 0.0 ? 4 : 5;
    const vec3 FWD[6] = vec3[6](vec3(1,0,0), vec3(-1,0,0), vec3(0,1,0), vec3(0,-1,0), vec3(0,0,1), vec3(0,0,-1));
    const vec3 UP[6]  = vec3[6](vec3(0,1,0), vec3(0,1,0),  vec3(0,0,1), vec3(0,0,-1), vec3(0,1,0), vec3(0,1,0));
    vec3 fw = FWD[face];
    vec3 sx = normalize(cross(fw, UP[face]));
    vec3 ux = cross(sx, fw);
    float z = max(dot(d, fw), 1e-5);
    vec2 uv = vec2(dot(d, sx), dot(d, ux)) / z * 0.5 + 0.5;
    float n = l3.y, f = l3.z;
    float depth = f * (z - n) / (z * (f - n));
    float layer = float(li * 6 + face);
    vec2 o = vec2(0.75 * texel * 0.5);
    float v = texture(sceneShadowMap, vec4(uv + vec2(-o.x, -o.y), layer, depth))
            + texture(sceneShadowMap, vec4(uv + vec2( o.x, -o.y), layer, depth))
            + texture(sceneShadowMap, vec4(uv + vec2(-o.x,  o.y), layer, depth))
            + texture(sceneShadowMap, vec4(uv + vec2( o.x,  o.y), layer, depth));
    return v * 0.25;
}

// Contact shading (sceneInfo.y = 3): sceneLights[i*4 .. i*4+2] = rows of world ->
// (u, v, depth) for the orthographic shadow map in layer i, [i*4+3] = direction
// TO the light. 0 = the key, 2..7 = six open-sky directions fixed to the model
// (1 is unused). sceneLights[3].w = shadow softness (uv).
float contactVis(int i, vec3 P, vec3 Ng, float softUv, int taps) {
    float texelW = 1.0 / length(ubo.sceneLights[i * 4].xyz) / float(textureSize(sceneShadowMap, 0).x);
    vec3 L = ubo.sceneLights[i * 4 + 3].xyz;
    float slope = 1.0 - max(dot(Ng, L), 0.0);
    vec4 p = vec4(P + Ng * texelW * (1.5 + 3.0 * slope), 1.0);
    vec3 q = vec3(dot(ubo.sceneLights[i * 4], p), dot(ubo.sceneLights[i * 4 + 1], p), dot(ubo.sceneLights[i * 4 + 2], p));
    const vec2 K[5] = vec2[5](vec2(-0.326,-0.406), vec2(-0.840,-0.074), vec2(-0.696,0.457), vec2(-0.203,0.621),
                              vec2(0.962,-0.195));
    float bias = softUv * (0.35 + 1.2 * slope) * 0.5;   // wide kernels self-shadow without it
    float v = 0.0;
    for (int k = 0; k < taps; ++k)
        v += texture(sceneShadowMap, vec4(q.xy + K[k] * softUv, float(i), q.z - bias));
    return v / float(taps);
}

layout(location = 0) out vec4 outColor;
// Scene-linear twin of outColor: the same shaded radiance BEFORE exposure, the
// tone curve and the sRGB encode. Transmission samples a mipped copy of this
// attachment (issue #75) so the transmitted light is composited in the space it
// was captured in and reaches the display transform exactly once.
layout(location = 1) out vec4 outSceneLinear;

const float PI = 3.14159265359;

float D_GGX(float ndoth, float a) {
    float a2 = a * a;
    float d = (ndoth * ndoth) * (a2 - 1.0) + 1.0;
    return a2 / max(PI * d * d, 1e-7);
}
float G_SchlickSmith(float ndotv, float ndotl, float a) {
    float k = (a * a) * 0.5;
    float gv = ndotv / (ndotv * (1.0 - k) + k);
    float gl = ndotl / (ndotl * (1.0 - k) + k);
    return gv * gl;
}
// KHR_materials_diffuse_roughness (draft) — a microfacet diffuse term to replace
// the Lambertian 1/PI when the diffuse substrate is rough. V-shaped cavities add
// masking, shadowing and interreflection, so the surface brightens where view
// and light align and darkens where they are perpendicular: the back-scattering
// that makes sandstone and unglazed clay read as rough rather than as matte
// plastic.
//
// This is Fujii's energy-preserving qualitative Oren-Nayar, NOT the EON model
// (arXiv 2410.18026) the spec points at as OpenPBR's choice. The spec explicitly
// allows the substitution — "Implementations of the BRDF itself can vary based
// on device performance and resource constraints. There is no single
// micro-facet model that we can use as a ground truth reference" — and this one
// is a handful of ALU against EON's closed form. Returns the multiplier on the
// Lambertian term, so roughness 0 returns exactly 1 and the existing path is
// bit-unchanged.
float diffuseOrenNayar(float ndotl, float ndotv, float ldotv, float sigma) {
    if (sigma <= 0.0) return 1.0;
    float s = ldotv - ndotl * ndotv;
    // The standard rewrite of max(0,cos(phi))·sin(alpha)·tan(beta): when the
    // half-plane term is negative there is no interreflection to add, and t
    // becomes 1 so the B term vanishes rather than going the wrong way.
    float t = (s > 0.0) ? max(max(ndotl, ndotv), 1e-4) : 1.0;
    float A = 1.0 / (1.0 + (0.5 - 2.0 / (3.0 * PI)) * sigma);
    float B = sigma * A;
    return A + B * s / t;
}

vec3 F_Schlick(float cosT, vec3 f0) {
    return f0 + (1.0 - f0) * pow(clamp(1.0 - cosT, 0.0, 1.0), 5.0);
}
// The sRGB DECODE of the colour textures is not done here. They are bound
// through VK_FORMAT_R8G8B8A8_SRGB views (ModelRenderer::uploadTexture), so the
// sampler decodes each texel BEFORE filtering, as glTF 2.0 3.9.2 asks ("To
// achieve correct filtering, the transfer function SHOULD be decoded before
// performing linear interpolation"). A shader-side decode after a UNORM fetch
// filtered the ENCODED values: TextureLinearInterpolationTest's 0|255 texel
// pair read back as encoded 128 (linear 0.216) instead of linear 0.5, and every
// minified mip darkened the same way. (The decode that lived here was the
// exact piecewise EOTF, not pow 2.2 - that part was right; only its position
// relative to the filter was not.)
// Inverse sRGB EOTF (accurate piecewise), for encoding the final linear color
// into a UNORM swapchain. Gated by ubo.cameraPos.w (1 = encode, 0 = skip).
vec3 linearToSrgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return mix(hi, lo, vec3(lessThan(c, vec3(0.0031308))));
}
// Fresnel with a roughness-aware ceiling (for ambient specular).
vec3 F_SchlickRoughness(float cosT, vec3 f0, float rough) {
    return f0 + (max(vec3(1.0 - rough), f0) - f0) * pow(clamp(1.0 - cosT, 0.0, 1.0), 5.0);
}

// Tangent-free normal mapping (Christian Schüler). Builds a cotangent frame
// from screen-space derivatives of position + uv, so no TANGENT attribute is
// needed. N is the (viewer-facing) geometric normal.
// Builds the frame; `valid` is false when there's no usable UV gradient (a mesh
// without TEXCOORD_0, e.g. AnimatedMorphCube) — T/B collapse to 0 there and
// inversesqrt(0) would poison everything downstream with NaNs.
void cotangentFrame(vec3 N, vec2 uv, out vec3 T, out vec3 B, out bool valid) {
    vec3 dp1 = dFdx(inWorldPos), dp2 = dFdy(inWorldPos);
    vec2 duv1 = dFdx(uv), duv2 = dFdy(uv);
    vec3 dp2perp = cross(dp2, N), dp1perp = cross(N, dp1);
    T = dp2perp * duv1.x + dp1perp * duv2.x;
    B = dp2perp * duv1.y + dp1perp * duv2.y;
    float maxlen = max(dot(T, T), dot(B, B));
    valid = maxlen >= 1e-12;
    if (!valid) { T = vec3(1.0, 0.0, 0.0); B = vec3(0.0, 1.0, 0.0); return; }
    float invmax = inversesqrt(maxlen);
    T *= invmax;
    B *= invmax;
}

// Apply an already-sampled tangent-space normal. Split out from perturbNormal so
// the coat layer can use its own map (KHR_materials_coat's coatNormalTexture)
// through exactly the same frame and decode.
vec3 applyNormalMap(vec3 N, vec3 mapN, vec3 T, vec3 B, bool valid) {
    if (!valid) return N;   // a flat normal map is identity here anyway
    return normalize(mat3(T, B, N) * mapN);
}
vec3 perturbNormal(vec3 N, vec2 uv, vec3 T, vec3 B, bool valid) {
    return applyNormalMap(N, texture(normalTex, uv).xyz * 2.0 - 1.0, T, B, valid);
}

// ── KHR_materials_anisotropy ────────────────────────────────────────────────
// Reference formulation from the extension spec (D and V verbatim).
float D_GGX_anisotropic(float ndoth, float tdoth, float bdoth, float at, float ab) {
    float a2 = at * ab;
    vec3 f = vec3(ab * tdoth, at * bdoth, a2 * ndoth);
    float w2 = a2 / dot(f, f);
    return a2 * w2 * w2 / PI;
}
float V_GGX_anisotropic(float ndotl, float ndotv, float bdotv, float tdotv,
                        float tdotl, float bdotl, float at, float ab) {
    float ggxV = ndotl * length(vec3(at * tdotv, ab * bdotv, ndotv));
    float ggxL = ndotv * length(vec3(at * tdotl, ab * bdotl, ndotl));
    return clamp(0.5 / (ggxV + ggxL), 0.0, 1.0);
}

// ── KHR_materials_iridescence ───────────────────────────────────────────────
// Thin-film interference, following the extension's reference implementation.
// The colour does not come from a pigment: it's the wavelength-dependent
// interference between light reflected off the top of a film and off the
// substrate under it, so it swings with both view angle and film thickness.
float sq(float x) { return x * x; }
vec3  sq(vec3 x)  { return x * x; }

float iorToFresnel0(float transmittedIor, float incidentIor) {
    return sq((transmittedIor - incidentIor) / (transmittedIor + incidentIor));
}
vec3 iorToFresnel0(vec3 transmittedIor, float incidentIor) {
    return sq((transmittedIor - vec3(incidentIor)) / (transmittedIor + vec3(incidentIor)));
}
vec3 fresnel0ToIor(vec3 f0) {
    vec3 s = sqrt(clamp(f0, vec3(0.0), vec3(0.9999)));
    return (vec3(1.0) + s) / (vec3(1.0) - s);
}

// Maps an optical path difference to an RGB response by integrating against
// Gaussian fits of the CIE colour matching functions, then converting XYZ→sRGB.
const mat3 XYZ_TO_REC709 = mat3(
     3.2404542, -0.9692660,  0.0556434,
    -1.5371385,  1.8760108, -0.2040259,
    -0.4985314,  0.0415560,  1.0572252);

vec3 evalSensitivity(float opd, vec3 shift) {
    float phase = 2.0 * PI * opd * 1.0e-9;
    vec3 val = vec3(5.4856e-13, 4.4201e-13, 5.2481e-13);
    vec3 pos = vec3(1.6810e+06, 1.7953e+06, 2.2084e+06);
    vec3 var = vec3(4.3278e+09, 9.3046e+09, 6.6121e+09);
    vec3 xyz = val * sqrt(2.0 * PI * var) * cos(pos * phase + shift)
             * exp(-sq(phase) * var);
    xyz.x += 9.7470e-14 * sqrt(2.0 * PI * 4.5282e+09)
           * cos(2.2399e+06 * phase + shift[0]) * exp(-4.5282e+09 * sq(phase));
    xyz /= 1.0685e-7;
    return XYZ_TO_REC709 * xyz;
}

vec3 evalIridescence(float outsideIor, float filmIor, float cosTheta1,
                     float thickness, vec3 baseF0) {
    // Thin film thinner than a wavelength behaves as if absent.
    if (thickness < 1.0) return F_Schlick(cosTheta1, baseF0);

    // Snell into the film. Total internal reflection → pure mirror.
    float iridIor = mix(outsideIor, filmIor, smoothstep(0.0, 0.03, thickness));
    float sinTheta2Sq = sq(outsideIor / iridIor) * (1.0 - sq(cosTheta1));
    float cosTheta2Sq = 1.0 - sinTheta2Sq;
    if (cosTheta2Sq < 0.0) return vec3(1.0);
    float cosTheta2 = sqrt(cosTheta2Sq);

    float r0 = iorToFresnel0(iridIor, outsideIor);
    float r12 = F_Schlick(cosTheta1, vec3(r0)).x;
    float t121 = 1.0 - r12;

    vec3 baseIor = fresnel0ToIor(clamp(baseF0, vec3(0.0), vec3(0.9999)) + vec3(0.0001));
    vec3 r1 = iorToFresnel0(baseIor, iridIor);
    vec3 r23 = F_Schlick(cosTheta2, r1);

    float opd = 2.0 * iridIor * thickness * cosTheta2;

    // Half-wave phase shifts wherever light reflects off a denser medium.
    float phi12 = iridIor < outsideIor ? PI : 0.0;
    float phi21 = PI - phi12;
    vec3 phi23 = vec3(baseIor.x < iridIor ? PI : 0.0,
                      baseIor.y < iridIor ? PI : 0.0,
                      baseIor.z < iridIor ? PI : 0.0);
    vec3 phi = vec3(phi21) + phi23;

    vec3 r123 = clamp(vec3(r12) * r23, vec3(1e-5), vec3(0.9999));
    vec3 sqrtR123 = sqrt(r123);
    vec3 rs = sq(t121) * r23 / (vec3(1.0) - r123);

    vec3 I = vec3(r12) + rs;      // m = 0 term
    vec3 cm = rs - vec3(t121);
    for (int m = 1; m <= 2; ++m) {
        cm *= sqrtR123;
        vec3 sm = 2.0 * evalSensitivity(float(m) * opd, float(m) * phi);
        I += cm * sm;
    }
    return max(I, vec3(0.0));
}

// This fragment's material row, indexed in place rather than copied.
//
// `MatExt me = matExt.materials[i]` loads the WHOLE row into a local — all
// MV_MAT_VEC4S + 2*MV_TEX_SLOTS vec4s of it, 608 bytes today — and then
// xfUV(MatExt m, ...) copied that local again, by value, at every one of its
// call sites. Indexing the buffer in place lets the compiler load only the
// lanes a fragment actually reads, and keeps a 600-byte-and-growing struct off
// the stack on MoltenVK.
int gMat;
// glTF MASK under MSAA: the coverage pbr.frag keeps (see main()). -1 = all.
int sampleMask = -1;
#define MAT matExt.materials[gMat]

// KHR_texture_transform, per the spec's matrix = translation * rotation * scale.
// Scale first, then rotate, then offset.
vec2 xfUV(int slot, vec2 uv) {
    vec4 os = MAT.uvXf[slot];
    float r = MAT.uvRot[slot].x;
    vec2 p = uv * os.zw;
    if (r != 0.0) {
        float c = cos(r), s = sin(r);
        p = vec2(c * p.x - s * p.y, s * p.x + c * p.y);
    }
    return p + os.xy;
}

// One direct light's BASE metallic-roughness contribution: Lambert (under the
// diffuse-roughness multiplier) plus an isotropic GGX lobe, weighted by N.L and
// NOT yet scaled by the light's intensity. Same D / G / Schlick-F the key light
// and the split-sum IBL already use, so the studio rig's extra lights are the
// same BRDF evaluated at another direction rather than a second shading model.
//
// Deliberately BASE-only: the KHR_materials_* lobes (sheen, coat, fuzz,
// scatter) still see the key light alone. Those extensions all describe layers
// whose look is dominated by one dominant light, the assets this rig exists to
// match (a page's MeshStandardMaterial) declare none of them, and threading
// three lights through five layered blocks would restructure the whole shader
// for an effect nothing on that path can show. Documented in the README.
vec3 studioDirectLobe(vec3 N, vec3 V, vec3 L, vec3 albedo, vec3 f0, vec3 f90,
                      float a, float metallic, float diffuseRoughness, float ndotv) {
    float ndotl = max(dot(N, L), 0.0);
    if (ndotl <= 0.0) return vec3(0.0);
    vec3  H     = normalize(V + L);
    float ndoth = max(dot(N, H), 0.0);
    float vdoth = max(dot(V, H), 0.0);
    vec3  F     = f0 + (f90 - f0) * pow(clamp(1.0 - vdoth, 0.0, 1.0), 5.0);
    float D     = D_GGX(ndoth, a);
    float G     = G_SchlickSmith(ndotv, ndotl, a);
    vec3  spec  = (D * G) * F / max(4.0 * ndotv * ndotl, 1e-4);
    vec3  kd    = (1.0 - F) * (1.0 - metallic);
    float dr    = diffuseOrenNayar(ndotl, ndotv, dot(L, V), diffuseRoughness);
    return (kd * albedo / PI * dr + spec) * ndotl;
}

// The diffuse half of studioDirectLobe alone. Transmission REPLACES the diffuse
// lobe by subtracting what was added, so every light that adds a diffuse term
// has to be able to say how much -- else a transmissive surface keeps an opaque
// diffuse coat under that light (the Playground's bottle went neon green).
vec3 studioDiffuseLobe(vec3 N, vec3 V, vec3 L, vec3 albedo, vec3 f0, vec3 f90,
                       float metallic, float diffuseRoughness, float ndotv) {
    float ndotl = max(dot(N, L), 0.0);
    if (ndotl <= 0.0) return vec3(0.0);
    vec3  H     = normalize(V + L);
    float vdoth = max(dot(V, H), 0.0);
    vec3  F     = f0 + (f90 - f0) * pow(clamp(1.0 - vdoth, 0.0, 1.0), 5.0);
    vec3  kd    = (1.0 - F) * (1.0 - metallic);
    float dr    = diffuseOrenNayar(ndotl, ndotv, dot(L, V), diffuseRoughness);
    return kd * albedo / PI * dr * ndotl;
}

// A KHR_materials_* texture slot holds a real texture. Absent slots are bound
// to white, the multiplicative identity, so skipping the tap is exact. The
// condition is dynamically uniform (push-constant material index + UBO), so
// the implicit-LOD taps inside it keep their derivatives. hemiSky.w = 1
// (DXR_MODELVIEWER_EXTTEX=1) forces every tap, for A/B only.
bool slotBoundAny(int s) { return ubo.hemiSky.w > 0.5 || MAT.uvRot[s].y > 0.5; }
// The KHR_materials_* slots (5..19). F_EXT_TEX is clear when none is bound.
bool slotBound(int s) { return F_EXT_TEX && slotBoundAny(s); }

// ── Leia Viewer reference (DXR_MODELVIEWER_UNITY_REFERENCE=1, debug) ────
// What the Unity "Leia Viewer" app drew on its Android tablets, measured, not
// assumed. The app (Unity 2022.3, built-in pipeline, Main3DViewerPreloads.unity)
// ran in GAMMA colour space, so every term below is summed on display-encoded
// values. Android used Unity's mobile Standard-shader tier: BRDF3 (the shipped
// GLSL samples unity_NHxRoughness and carries the gamma dielectric constant
// 0.2209 = encode(0.04)). Lights, as the app sets them at load (its Controller
// paints every light white and zeroes the light-rig rotation):
//   - Directional Light (1), 1.2, white, TO-light (-0.512, 0.859, -0.004);
//   - the camera's Spot Light (2), white (not its authored 0.708), on the view
//     axis behind the camera. PER-PIXEL, with a highlight: the key is
//     "Important" and does not use up the one pixel-light slot.
//   - ambient: the baked skybox probe (SkyboxPlus/Hemisphere at intensity 2),
//     and reflections from the same sky's baked 64 px cube.
// The numbers were read off Unity 6 renders of that scene (same assets, same
// gamma + BRDF3 settings) on spheres: per-diffColor ambient, the spot's 0.95
// attenuation, the cube's profile against R.y per mip, and the LUT's lobe
// (Blinn-Phong in R.L, normalised (n+2)/(2 pi), x0.5). Emission is left out:
// the converted assets' EMISSION_MAP_ON keyword is not one Unity's Standard
// shader knows, so the app never drew it. Returns DISPLAY-ENCODED colour.
float uPow4(float x) { float x2 = x * x; return x2 * x2; }
float unityBrdf3Spec(float rl, float pr) {
    // unity_NHxRoughness x 16 (its LUT range). Unity indexes it with
    // Pow4(dot(R, L)) of a mirrored R, hence |rl|.
    float m = max(pr * pr, 1e-4);
    // The 8-bit LUT cannot hold a lobe narrower than ~n = 300: smooth surfaces
    // keep a visible dot in Unity, so the exponent stops there too.
    float n = clamp(2.0 / (m * m) - 2.0, 1e-4, 300.0);
    return min(16.0, 0.5 * (n + 2.0) / (2.0 * PI) * pow(min(abs(rl), 1.0), n));
}
vec3 unityGammaRig(vec3 N, vec3 V, vec3 albedoLin, float metallic, float pr, float ao) {
    vec3 alb = linearToSrgb(albedoLin);           // the raw texel Unity sampled
    float omr = 0.7790837 * (1.0 - metallic);
    vec3 specColor = mix(vec3(0.2209163), alb, metallic);
    vec3 diffColor = alb * omr;
    float nv = clamp(dot(N, V), 0.0, 1.0);
    vec3 R = reflect(-V, N);
    float graz = clamp((1.0 - pr) + (1.0 - omr), 0.0, 1.0);
    const vec3 Lk = vec3(-0.5118, 0.8589, -0.0040);
    const vec3 Ls = vec3(0.0, 0.0, 1.0);
    vec3 c = (diffColor + unityBrdf3Spec(dot(R, Lk), pr) * specColor) * (1.2 * max(dot(N, Lk), 0.0))
           + (diffColor + unityBrdf3Spec(dot(R, Ls), pr) * specColor) * (0.95 * max(dot(N, Ls), 0.0));
    vec3 sh = vec3(0.616, 0.627, 0.664) + vec3(0.206, 0.219, 0.251) * N.y;
    float t = pr * (1.7 - 0.7 * pr);              // Unity's cube mip / 6
    vec3 env = vec3(0.310, 0.313, 0.325) + vec3(0.170, 0.180, 0.215) * (1.0 - 0.6 * t * t) * R.y;
    return c + sh * ao * diffColor + env * ao * mix(specColor, vec3(graz), uPow4(1.0 - nv));
}
vec3 srgbToLinear(vec3 c) {
    vec3 lo = c / 12.92;
    vec3 hi = pow((c + 0.055) / 1.055, vec3(2.4));
    return mix(hi, lo, vec3(lessThan(c, vec3(0.04045))));
}

void main() {
    // Foreground-only clip (transparent mode): drop geometry behind the
    // display plane. 0 = disabled (opaque path unaffected).
    if (ubo.lightDir.w > 0.0 && inViewZ > ubo.lightDir.w) { MV_DISCARD; }

    // Set FIRST because KHR_texture_transform lives in the material row and the
    // five core maps below are sampled before any extension factor is touched.
    gMat = int(pc.emissive.w + 0.5);

    vec2 baseUV = xfUV(XF_BASE_COLOR, inUV);
    vec4 baseSample = texture(baseColorTex, baseUV);
    vec3 albedo = baseSample.rgb * pc.baseColorFactor.rgb;   // _SRGB view: already linear

    // ── glTF alphaMode (model_alpha.h) ──────────────────────────────────────
    // OPAQUE ignores alpha. MASK keeps a fragment where alpha >= alphaCutoff
    // and is then fully opaque. BLEND keeps alpha for the "over" below.
    // COLOR_0 is not read by the loader, so no vertex alpha multiplies in.
    float matAlpha = baseSample.a * pc.baseColorFactor.a;
    // A pipeline specialised without MASK and BLEND only ever draws OPAQUE.
    int alphaMode = (F_ALPHA_MASK || F_ALPHA_BLEND) ? int(MAT.p10.x + 0.5) : 0;
    // Derivatives here, in uniform control flow, before the branches below.
    float alphaWidth = F_ALPHA_MASK ? fwidth(matAlpha) : 0.0;
    if (F_ALPHA_MASK && alphaMode == 1) {
        float cutoff = MAT.p10.y;
        // Coverage preservation across mips: a minified cut-out's alpha is an
        // average that falls under the cutoff, so far-away foliage / fur thins
        // out. Scale alpha up with the mip level (Castano; Golus, "Anti-aliased
        // alpha test"), only past level 0, so a magnified edge is untouched.
        if (slotBoundAny(XF_BASE_COLOR) && textureQueryLevels(baseColorTex) > 1) {
            float lod = textureQueryLod(baseColorTex, baseUV).x;
            matAlpha *= 1.0 + max(lod, 0.0) * 0.25;
        }
        int samples = int(MAT.p10.z + 0.5);
        if (samples > 1) {
            // Alpha to coverage, by hand: a sharpened ramp one pixel wide
            // around the cutoff, turned into that many of the pixel's samples.
            // Hardware alpha-to-coverage reads output alpha, which the opaque
            // window must keep at 1, so the mask is written directly instead.
            float cov = clamp((matAlpha - cutoff) / max(alphaWidth, 1e-4) + 0.5, 0.0, 1.0);
            int k = int(cov * float(samples) + 0.5);
            if (k <= 0) { MV_DISCARD; }
            sampleMask = (k >= 32) ? -1 : int((1u << uint(k)) - 1u);
        } else if (matAlpha < cutoff) {
            MV_DISCARD;
        }
        matAlpha = 1.0;
    } else if (F_ALPHA_BLEND && alphaMode == 2) {
        // Invisible fragments cost a blend and nothing else: drop them. Shell
        // fur is mostly this.
        if (matAlpha < 1.0 / 510.0) { MV_DISCARD; }
    } else {
        matAlpha = 1.0;
    }

    vec3 mr = texture(mrTex, xfUV(XF_MR, inUV)).rgb;        // g=roughness, b=metallic (linear)
    float metallic  = clamp(mr.b * pc.mrParams.x, 0.0, 1.0);
    if (F_NATURAL && ubo.skyRig.w > 1.5) {
        // Natural materials: textures often store white as ~1.0, but white stone, fur or
        // cloth reflects about 0.6. At 1.0 the lit side sits on the tone curve's shoulder
        // and the shape goes flat. Compress the brightest channel above 0.30, hue kept.
        float w = max(albedo.r, max(albedo.g, albedo.b));
        if (w > 0.30) albedo *= mix((0.30 + 0.35 * (1.0 - exp(-(w - 0.30) / 0.35))) / w, 1.0, metallic);
    }
    float roughness = clamp(mr.g * pc.mrParams.y, 0.04, 1.0);
    float a = roughness * roughness;
    // Without an occlusion texture the slot holds white: pow(1, y) is exactly 1.
    float ao = F_OCCLUSION ? pow(texture(occlusionTex, xfUV(XF_OCCLUSION, inUV)).r, ubo.skyRig2.y) : 1.0;
    // A zero emissive factor makes the term exactly 0 whatever the texture holds.
    vec3 emissive = F_EMISSIVE ? texture(emissiveTex, xfUV(XF_EMISSIVE, inUV)).rgb * pc.emissive.rgb   // _SRGB view
                               : vec3(0.0);

    vec3 V = normalize(ubo.cameraPos.xyz - inWorldPos);
    vec3 Ng = normalize(inNormal);
    vec3 NgRaw = Ng;   // pre-flip geometric normal, for the facing probe below
    // Two-sided: flip the normal for genuinely back-facing triangles (cull is
    // NONE) using the rasterizer's winding, NOT dot(N,V). The view test wrongly
    // flips large flat *front* faces seen near edge-on, sending their normal to
    // the dark lower hemisphere of the IBL irradiance cube (the dark-torso
    // artifact on low-poly skinned meshes like Fox), so do NOT "simplify" this
    // to a view test — that regression has already been paid for once.
    //
    // gl_FrontFacing is geometric ONLY when the pipeline's front-face constant
    // matches the asset's winding. That constant is COUNTER_CLOCKWISE (glTF's)
    // on every platform: the negative-height viewport in renderEye does NOT
    // reverse the facing test on any stack measured (MoltenVK, native Vulkan,
    // Adreno — #98). Getting it wrong inverts the normal on every visible
    // fragment and turns all materials into environment mirrors; so does an
    // asset wound against its own normals. Read the winding block in
    // ModelRenderer::createPipeline(), and run the facing probe, before
    // touching either.
    if (!gl_FrontFacing) Ng = -Ng;
    vec3 frameT, frameB; bool frameValid;
    // An authored TANGENT is continuous across UV seams and well-defined at
    // poles, so prefer it. The screen-space-derivative frame stays as the
    // fallback for assets that ship none. `authoredTangent` also gates
    // anisotropic IBL, which is only trustworthy on a real frame.
    //
    // A TANGENT parallel to the normal is no tangent at all, and it must fall
    // back too. Gram-Schmidt then leaves only rounding residue: normalize()
    // turns it into a random direction, or into NaN when the residue is exactly
    // zero, and the NaN reaches every lobe through the normal map (a flat map
    // too: 0 * NaN is NaN). Khronos AnimatedMorphCube authors (1,0,0) on all 24
    // vertices, so its two x faces have T == +-N: a float32 model of this code
    // gives NaN on ~10% of their fragments, a different ~10% every frame as the
    // model turns and morphs, which is the flicker on its sides. The test is
    // relative because inTangent is not normalized (it carries the model and
    // scene scale): fall back unless the in-plane part is >= 1% of the tangent.
    vec3  tPlane = inTangent.xyz - Ng * dot(Ng, inTangent.xyz);   // Gram-Schmidt
    float tLen2  = dot(inTangent.xyz, inTangent.xyz);
    bool authoredTangent = tLen2 > 1e-8 && dot(tPlane, tPlane) > 1e-4 * tLen2;
    if (authoredTangent) {
        frameT = normalize(tPlane);
        frameB = cross(Ng, frameT) * (inTangent.w < 0.0 ? -1.0 : 1.0);
        frameValid = true;
    } else {
        cotangentFrame(Ng, inUV, frameT, frameB, frameValid);
    }
    vec3 N = perturbNormal(Ng, xfUV(XF_NORMAL, inUV), frameT, frameB, frameValid);

    vec3 L = normalize(ubo.lightDir.xyz);
    // Every direct lobe in this shader is scaled by keyScale. Sky mode keeps
    // the literal it always used (3.0, gated to 0 under an HDRI, which carries
    // its own sun); Studio swaps in the page's key irradiance. Reading it from
    // ONE place is what keeps the two modes from drifting apart lobe by lobe.
    bool  studioOn = F_STUDIO && ubo.studio.x > 0.5;
    float keyScale = studioOn ? ubo.studio.y : (3.0 * ubo.tone.z);
    vec3 H = normalize(V + L);
    float ndotl = max(dot(N, L), 0.0);
    float ndotv = max(dot(N, V), 1e-4);
    float ndoth = max(dot(N, H), 0.0);

    // ── Facing probe (#98) ──────────────────────────────────────────────────
    // ubo.tone.w == 2 turns every fragment into a raw measurement of facing
    // and skips shading. Read back by ModelRenderer::readFacingProbe():
    //   R = 0.5 + 0.5*dot(N, V)      shading normal, AFTER the two-sided flip
    //                                (and after normal mapping, so compare
    //                                means, not pixels, against B)
    //   G = gl_FrontFacing
    //   B = 0.5 + 0.5*dot(NgRaw, V)  raw vertex normal, BEFORE the flip
    //   A = 1                        "geometry was here" (the probe clear is A=0)
    // R vs B separates the stories: B positive head-on (the mesh faces us)
    // with R negative means the flip is firing on front faces — the winding
    // constant disagrees with the asset. B negative too means we really are
    // looking at back faces. No display transform — these are numbers.
    if (F_DEBUG && ubo.tone.w > 1.5) {
        outColor = vec4(0.5 + 0.5 * dot(N, V),
                        gl_FrontFacing ? 1.0 : 0.0,
                        0.5 + 0.5 * dot(NgRaw, V),
                        1.0);
        outSceneLinear = outColor;
        MV_WRITE_SAMPLE_MASK();   // every exit writes it (pbr.frag's MASK path)
        return;
    }

    float ior                = MAT.p0.x;
    float specularFactor     = MAT.p0.y;
    float clearcoatFactor    = MAT.p0.z;
    float clearcoatRoughness = MAT.p0.w;
    vec3  specularColor      = MAT.p1.rgb;
    float sheenRoughness     = MAT.p1.w;
    vec3  sheenColor         = MAT.p2.rgb;
    float emissiveStrength   = MAT.p2.w;
    float anisoStrength      = clamp(MAT.p3.x, 0.0, 1.0);
    float anisoRotation      = MAT.p3.y;
    float iridescenceFactor  = clamp(MAT.p3.z, 0.0, 1.0);
    float iridescenceIor     = MAT.p3.w;
    float iridThickness      = MAT.p4.y;   // no thickness texture → the maximum
    float transmissionFactor = clamp(MAT.p4.z, 0.0, 1.0);
    float volumeThickness    = MAT.p4.w;
    vec3  attenuationColor   = MAT.p5.rgb;
    float attenuationDist    = MAT.p5.w;

    // Fold the texture variants into the factors. sheenColor/specularColor are
    // sRGB-encoded per spec and arrive decoded (_SRGB views); the rest are
    // linear single channels.
    clearcoatFactor    *= (slotBound(XF_CLEARCOAT) ? texture(clearcoatTex, xfUV(XF_CLEARCOAT, inUV)).r : 1.0);
    clearcoatRoughness  = clamp(clearcoatRoughness * (slotBound(XF_CLEARCOAT_ROUGH) ? texture(clearcoatRoughTex, xfUV(XF_CLEARCOAT_ROUGH, inUV)).g : 1.0), 0.03, 1.0);
    sheenColor         *= (slotBound(XF_SHEEN_COLOR) ? texture(sheenColorTex, xfUV(XF_SHEEN_COLOR, inUV)).rgb : vec3(1.0));
    sheenRoughness      = clamp(sheenRoughness * (slotBound(XF_SHEEN_ROUGH) ? texture(sheenRoughTex, xfUV(XF_SHEEN_ROUGH, inUV)).a : 1.0), 0.05, 1.0);
    specularFactor     *= (slotBound(XF_SPECULAR) ? texture(specularTex, xfUV(XF_SPECULAR, inUV)).a : 1.0);
    specularColor      *= (slotBound(XF_SPECULAR_COLOR) ? texture(specularColorTex, xfUV(XF_SPECULAR_COLOR, inUV)).rgb : vec3(1.0));
    transmissionFactor  = clamp(transmissionFactor * (slotBound(XF_TRANSMISSION) ? texture(transmissionTex, xfUV(XF_TRANSMISSION, inUV)).r : 1.0), 0.0, 1.0);
    volumeThickness    *= (slotBound(XF_THICKNESS) ? texture(thicknessTex, xfUV(XF_THICKNESS, inUV)).g : 1.0);
    // KHR_materials_scatter (draft; issue #79). Strength rides the texture's
    // ALPHA channel, the multi-scatter colour its RGB (sRGB-encoded), per spec.
    float scatterStrength = clamp(MAT.p6.x * (slotBound(XF_SCATTER_STRENGTH) ? texture(scatterStrengthTex, xfUV(XF_SCATTER_STRENGTH, inUV)).a : 1.0), 0.0, 1.0);
    float scatterG        = clamp(MAT.p6.y, -0.99, 0.99);
    vec3  multiscatterColor = MAT.p7.rgb * (slotBound(XF_MULTISCATTER_COLOR) ? texture(multiscatterColorTex, xfUV(XF_MULTISCATTER_COLOR, inUV)).rgb : vec3(1.0));
    // KHR_materials_diffuse_roughness (draft; issue #84). R channel, per spec.
    float diffuseRoughness = !F_DIFFUSE_ROUGH ? 0.0 : clamp(MAT.p6.z * (slotBound(XF_DIFFUSE_ROUGHNESS) ? texture(diffuseRoughTex, xfUV(XF_DIFFUSE_ROUGHNESS, inUV)).r : 1.0), 0.0, 1.0);
    // KHR_materials_fuzz (draft; issue #84). Weight on R; the colour and
    // roughness ride the SHEEN lanes read above, because they are the same
    // quantity from the same channels. hasFuzz picks which of the two
    // extensions those lanes belong to, and where in the stack the lobe goes.
    bool  hasFuzz    = MAT.p7.w > 0.5;
    float fuzzFactor = clamp(MAT.p6.w * (slotBound(XF_FUZZ) ? texture(fuzzTex, xfUV(XF_FUZZ, inUV)).r : 1.0), 0.0, 1.0);


    // ── KHR_materials_ior + KHR_materials_specular ───────────────────────────
    // The dielectric reflectance is no longer hard-coded at 0.04. That constant
    // was only ever the value for ior 1.5; with the extensions present it is
    // derived, then tinted and scaled. Metals keep taking f0 from base colour —
    // both extensions only affect the dielectric lobe, per spec.
    float iorF0 = (ior - 1.0) / (ior + 1.0);
    vec3 dielF0 = min(vec3(iorF0 * iorF0) * specularColor, vec3(1.0)) * specularFactor;
    vec3 f0 = mix(dielF0, albedo, metallic);
    vec3 f90 = vec3(mix(specularFactor, 1.0, metallic));

    // ── KHR_materials_iridescence ────────────────────────────────────────────
    // Replaces the specular Fresnel with the thin-film response, blended by
    // iridescenceFactor. Because it substitutes F rather than adding a lobe, it
    // costs no extra energy — it recolours the reflection that was already
    // there, which is exactly what a soap-film or fuel-slick does.
    float vdoth = max(dot(H, V), 0.0);
    vec3 F = f0 + (f90 - f0) * pow(clamp(1.0 - vdoth, 0.0, 1.0), 5.0);
    vec3 Fr_base = F_SchlickRoughness(ndotv, f0, roughness);
    if (F_IRIDESCENCE && iridescenceFactor > 0.0) {
        vec3 iriDirect = evalIridescence(1.0, iridescenceIor, vdoth, iridThickness, f0);
        vec3 iriView   = evalIridescence(1.0, iridescenceIor, ndotv, iridThickness, f0);
        F       = mix(F,       iriDirect, iridescenceFactor);
        Fr_base = mix(Fr_base, iriView,   iridescenceFactor);
    }

    // Direct directional light. Anisotropy swaps the isotropic GGX lobe for the
    // spec's anisotropic D and V; everything else is untouched.
    vec3 spec;
    if (F_ANISOTROPY && anisoStrength > 0.0 && frameValid) {
        // Rotate the tangent frame in the tangent plane, then re-derive the
        // bitangent so T/B/N stay orthonormal after the rotation.
        vec2 dir = vec2(cos(anisoRotation), sin(anisoRotation));
        vec3 aT = normalize(frameT * dir.x + frameB * dir.y);
        vec3 aB = normalize(cross(N, aT));
        // Per spec: the tangent direction gets rougher, the bitangent keeps the
        // material roughness — so the highlight stretches ALONG the tangent.
        float at = mix(a, 1.0, anisoStrength * anisoStrength);
        float ab = a;
        float tdoth = dot(aT, H), bdoth = dot(aB, H);
        float tdotv = dot(aT, V), bdotv = dot(aB, V);
        float tdotl = dot(aT, L), bdotl = dot(aB, L);
        float Da = D_GGX_anisotropic(ndoth, tdoth, bdoth, at, ab);
        float Va = V_GGX_anisotropic(ndotl, ndotv, bdotv, tdotv, tdotl, bdotl, at, ab);
        spec = Da * Va * F;
    } else {
        float D = D_GGX(ndoth, a);
        float G = G_SchlickSmith(ndotv, ndotl, a);
        spec = (D * G) * F / max(4.0 * ndotv * ndotl, 1e-4);
    }
    vec3 kd = (1.0 - F) * (1.0 - metallic);
    // Direct light is scaled by ubo.tone.z, which the renderer drops to 0 when
    // an HDRI environment is active: a real capture already contains its own
    // sun, so keeping the analytic key light would double-count the dominant
    // light source and quietly break any authoring-tool comparison.
    // KHR_materials_diffuse_roughness: the Lambertian diffuse becomes a
    // microfacet one. The multiplier is exactly 1 at roughness 0, so a material
    // without the extension takes the identical path it always did.
    float dr = diffuseOrenNayar(ndotl, ndotv, dot(L, V), diffuseRoughness);
    vec3 direct = (kd * albedo / PI * dr + spec) * vec3(keyScale) * ndotl;

    // Studio fill + rim. Added AFTER the key so the key keeps the anisotropic /
    // iridescent treatment above and the two extra lights take the base lobe.
    if (studioOn) {
        direct += studioDirectLobe(N, V, normalize(ubo.studioFill.xyz), albedo, f0, f90,
                                   a, metallic, diffuseRoughness, ndotv) * ubo.studioFill.w;
        direct += studioDirectLobe(N, V, normalize(ubo.studioRim.xyz), albedo, f0, f90,
                                   a, metallic, diffuseRoughness, ndotv) * ubo.studioRim.w;
    }

    // Scene lights: the file's own lights, through the same base lobe as the
    // studio rig. Irradiance = J * shape / d^2 (see ModelLight): shape is 1 for
    // a point, the cosine of a one-sided rect/disk emitter, or the KHR spot cone.
    // Shadowed through per-light cube maps (sceneShadow); distant lights are not.
    bool sceneOn = F_SCENE_LIGHTS && ubo.sceneInfo.y > 0.5 && ubo.sceneInfo.y < 1.5;
    vec3 sceneDiffuse = vec3(0.0);   // what transmission must take back out
    vec3 sceneIrr = vec3(0.0);       // sum E * N.L -- what the scatter lobe takes in
    if (sceneOn) {
        int nLights = int(ubo.sceneInfo.x + 0.5);
        for (int li = 0; li < MV_MAX_SCENE_LIGHTS; ++li) {
            if (li >= nLights) break;
            vec4 lp = ubo.sceneLights[li * MV_SCENE_LIGHT_VEC4S + 0];
            vec4 la = ubo.sceneLights[li * MV_SCENE_LIGHT_VEC4S + 1];
            vec4 lc = ubo.sceneLights[li * MV_SCENE_LIGHT_VEC4S + 2];
            vec4 l3 = ubo.sceneLights[li * MV_SCENE_LIGHT_VEC4S + 3];
            int ltype = int(lp.w + 0.5);
            vec3 Ls;
            float att;
            if (ltype == MV_LIGHT_DIRECTIONAL) {
                Ls = -la.xyz;
                att = 1.0;
            } else {
                vec3 dv = lp.xyz - inWorldPos;
                float d2 = max(dot(dv, dv), 1e-6);
                Ls = dv * inversesqrt(d2);
                att = 1.0 / d2;
                float cosE = dot(la.xyz, -Ls);           // angle off the emission axis
                if (ltype == MV_LIGHT_RECT) {
                    att *= max(cosE, 0.0);
                } else if (ltype == MV_LIGHT_SPOT) {     // KHR_lights_punctual cone
                    float t = clamp((cosE - la.w) / max(lc.w - la.w, 1e-4), 0.0, 1.0);
                    att *= t * t;
                }
            }
            if (ltype != MV_LIGHT_DIRECTIONAL && att > 0.0)
                att *= sceneShadow(li, lp.xyz, inWorldPos, normalize(inNormal), l3);
            vec3 E = lc.rgb * (att * ubo.sceneInfo.w);
            direct += studioDirectLobe(N, V, Ls, albedo, f0, f90, a, metallic,
                                       diffuseRoughness, ndotv) * E;
            sceneDiffuse += studioDiffuseLobe(N, V, Ls, albedo, f0, f90, metallic,
                                              diffuseRoughness, ndotv) * E;
            sceneIrr += E * max(dot(N, Ls), 0.0);
        }
    }

    // Contact shading: where the model blocks the open sky (creases, undersides) and the key.
    bool contactOn = F_NATURAL && ubo.sceneInfo.y > 2.5;
    bool natural = F_NATURAL && ubo.skyRig.w > 1.5;
    if (contactOn && transmissionFactor <= 0.0) {   // glass takes its diffuse light back out below
        float ws = 0.0, vs = 0.0;
        for (int i = 2; i < 8; ++i) {
            float w = max(dot(N, ubo.sceneLights[i * 4 + 3].xyz) + 0.25, 0.0);
            ws += w;
            if (w > 0.0) vs += w * contactVis(i, inWorldPos, Ng, ubo.sceneLights[3].w * 1.6, 3);   // six directions blur each other
        }
        float open = ws > 0.0 ? vs / ws : 1.0;
        ao *= mix(1.0, open, ubo.sceneInfo.z);
        direct *= mix(1.0, contactVis(0, inWorldPos, Ng, ubo.sceneLights[3].w, 5), 0.6);
    }

    // Sky rig: a headlight (full lobe) and a hemisphere ambient (diffuse).
    // This is the Leia Viewer's rig carried over (ModelRenderer::kSky*). Its
    // camera spot was drawn per pixel, highlight included, even on Android's
    // one-pixel-light tier (the key is "Important" and does not take the
    // slot), so the headlight takes the full base lobe like a studio light.
    // Its ambient was a near-grey sky probe, which never made a highlight.
    // Both feed sceneDiffuse / sceneIrr like a scene light (diffuse part
    // only), so transmission takes them back out and the scatter lobe puts
    // them back in exactly as it does for every other light.
    if (ubo.headlight.w > 0.0) {
        vec3 Lh = normalize(ubo.headlight.xyz);
        vec3 hFull = studioDirectLobe(N, V, Lh, albedo, f0, f90, a, metallic,
                                      diffuseRoughness, ndotv);
        vec3 hDiff = studioDiffuseLobe(N, V, Lh, albedo, f0, f90, metallic,
                                       diffuseRoughness, ndotv);
        // skyRig2.x scales the headlight's specular half on DIELECTRICS: a
        // light on the view axis puts a grey highlight on every surface facing
        // the viewer, a veil over the darks and colours of rough dielectrics.
        // Metals keep the full lobe: their highlight IS their colour, and
        // without it bronze and steel go dull.
        float hSpec = mix(ubo.skyRig2.x, 1.0, metallic);
        direct += (hDiff + (hFull - hDiff) * hSpec) * ubo.headlight.w;
        sceneDiffuse += hDiff * ubo.headlight.w;
        sceneIrr += vec3(ubo.headlight.w * max(dot(N, Lh), 0.0));
    }
    vec3 skyHemiDiffuse = vec3(0.0);
    if (ubo.skyRig.z > 0.0) {
        // three.js HemisphereLight form, as the studio rig uses below:
        // irradiance mix(ground, sky, 0.5*N.y + 0.5) * intensity, Lambertian.
        vec3 E = mix(ubo.hemiGround.rgb, ubo.hemiSky.rgb, 0.5 * N.y + 0.5) * ubo.skyRig.z * ao;
        // skyRig2.z makes the fill directional: a wrapped light from the front
        // right (opposite the key), so faces turned away from both go darker
        // instead of every crease getting the same lift. 1.6 keeps a
        // front-facing normal at about the uniform fill.
        if (ubo.skyRig2.z > 0.0) {
            float w = 0.5 + 0.5 * dot(N, normalize(vec3(0.6, 0.1, 0.8)));
            E *= mix(1.0, 1.6 * w * w, ubo.skyRig2.z);
        }
        skyHemiDiffuse = E * albedo * (1.0 - metallic) / PI;
        sceneDiffuse += skyHemiDiffuse;
        sceneIrr += E;
    }

    // Ambient = image-based lighting (split-sum): irradiance cube for diffuse,
    // prefiltered cube + BRDF LUT for specular.
    vec3 Fr = Fr_base;
    // Diffuse IBL under diffuse roughness. A view-dependent diffuse lobe does not
    // fit prefiltered irradiance, which is indexed by normal alone; the spec
    // offers three ways out and calls this one — bend the shading normal toward
    // the view by the roughness — "the least correct of these solutions but also
    // the most performant". It flattens the diffuse falloff and lifts the
    // terminator, which is the visible half of the effect. The other two options
    // (per-frame CDF sampling, or baking an average light direction into the
    // prefilter) both mean rebuilding the IBL pipeline for one draft extension.
    //
    // Half the roughness as the bend fraction: at full roughness the diffuse
    // normal is halfway to the view, which is as far as this can be pushed
    // before the sphere loses its shading entirely.
    vec3 Nd = (diffuseRoughness > 0.0)
            ? normalize(mix(N, V, 0.5 * diffuseRoughness)) : N;
    vec3 diffuseIBL = envIrradiance(Nd) * envDiffScale() * albedo * (1.0 - metallic);
    float maxLod = float(textureQueryLevels(prefilteredMap) - 1);
    // Anisotropic reflections: bend the reflection vector towards the direction
    // the highlight is stretched in. This is the glTF sample-viewer approach —
    // the extension specifies the direct-light D and V but leaves prefiltered
    // IBL to the implementation, so this is an approximation, not spec text.
    // Anisotropy affects DIRECT light only; the IBL reflection is NOT bent.
    //
    // The standard trick (glTF sample viewer) bends the reflection vector toward
    // the stretch direction so the environment term elongates too. It is
    // implemented correctly here and was then removed on the evidence: even with
    // an AUTHORED tangent frame it produces a hard vertical pinch on a sphere,
    // and the effect is non-monotonic — strength 0.17 and 0.33 look far more
    // distorted than 1.0. The cause is not the tangent frame (that was my first
    // guess, and authoring TANGENT disproved it): bending the reflection swings
    // it across the analytic sky's hard sky/ground horizon, and the two-tone
    // environment turns a smooth stretch into a visible seam.
    //
    // Anisotropic IBL is not spec text — the extension defines the direct-light
    // D and V and leaves prefiltered IBL to the implementation. Given the choice
    // between a visible artifact and an under-stated effect, a material-fidelity
    // demo takes the under-stated one. Worth revisiting under a real HDRI, where
    // there is no hard horizon for the bend to cross.
    vec3 reflDir = reflect(-V, N);
    vec3 prefiltered = envPrefiltered(reflDir, roughness * maxLod) * envSpecScale();
    vec2 ab = envBrdf(vec2(ndotv, roughness));
    vec3 specularIBL = prefiltered * (Fr * ab.x + ab.y);
    if (natural) {
        // Rough non-metals: no blue sky and no pale grazing rim (both read as a
        // plastic coat on cloth and leather). Metals only lose the blue.
        vec3 grey = vec3(dot(prefiltered, vec3(0.2126, 0.7152, 0.0722)));
        float rim = mix(1.0 - 0.75 * smoothstep(0.25, 0.65, roughness), 1.0, metallic);
        specularIBL = grey * (f0 * ab.x + ab.y * rim);
    }
    vec3 ambient = (diffuseIBL + specularIBL) * ao + skyHemiDiffuse;

    // Studio's indirect term. The page has NO environment map — its whole
    // indirect contribution is a HemisphereLight — so the sky IBL is knocked
    // down to a residual (ubo.studio.w; see kStudioIblScale for why it is not
    // 0) and three.js's hemisphere irradiance is added in its place:
    //   mix(ground, sky, 0.5*N.y + 0.5) * intensity, through BRDF_Lambert.
    // Diffuse only, exactly as three.js does it — a HemisphereLight feeds
    // RE_IndirectDiffuse and contributes no specular at all.
    if (studioOn) {
        ambient *= ubo.studio.w;
        vec3 hemi = mix(ubo.hemiGround.rgb, ubo.hemiSky.rgb, 0.5 * N.y + 0.5) * ubo.studio.z;
        ambient += hemi * albedo * (1.0 - metallic) / PI * ao;
    }

    // `direct` and `ambient` stay SEPARATE until after the coat block, and are
    // summed there. The coat's darkening needs them apart: the spec gives its
    // internal reflectance R in two forms, one using dot(N,L) for direct light
    // and an L-independent hemisphere average for IBL, and collapsing to a
    // single `color` first leaves nothing to apply two R to (issue #90).
    //
    // ── KHR_materials_sheen ──────────────────────────────────────────────────
    // Added on top of the base layer, direct + a cheap ambient term. NOTE: the
    // spec's energy compensation (scaling the base by 1 - max(sheenColor)*E,
    // where E is the sheen directional albedo) needs a lookup table we don't
    // generate, so it is omitted — sheen here adds energy rather than
    // redistributing it. Documented as an approximation in the README; it shows
    // up as a fabric that is slightly too bright at grazing angles.
    // hasFuzz means these lanes are KHR_materials_fuzz's, not sheen's, and the
    // lobe belongs above the coat rather than here. The fuzz block near the end
    // of main() picks them up. Per spec, fuzz takes precedence over sheen where
    // a material carries both.
    float sheenMax = max(sheenColor.r, max(sheenColor.g, sheenColor.b));
    if (F_SHEEN && !hasFuzz && sheenMax > 0.0) {
        // Energy compensation, per spec: the base layer is scaled by
        // 1 - max3(sheenColor)·E before sheen is added, so a sheened fabric
        // never reflects more light than falls on it. E is the hemispherical
        // integral of the very same D_Charlie/V_Ashikhmin pair evaluated below
        // (shared via sheen.glsl), baked into sheenLUT at startup.
        float E = texture(sheenLUT, vec2(ndotv, sheenRoughness)).r;
        // The compensation scales what is underneath — both halves of it.
        direct  *= (1.0 - sheenMax * E);
        ambient *= (1.0 - sheenMax * E);

        float sheenD = D_Charlie(ndoth, sheenRoughness);
        float sheenV = V_Ashikhmin(ndotl, ndotv);
        direct += sheenColor * sheenD * sheenV * keyScale * ndotl;
        // Ambient sheen: the irradiance cube stands in for the full integral.
        ambient += sheenColor * envIrradiance(N) * envDiffScale()
                 * pow(1.0 - ndotv, 3.0) * ao;
    }

    // ── KHR_materials_coat (draft) + KHR_materials_clearcoat ─────────────────
    // A second, dielectric GGX lobe layered over everything above. The base is
    // attenuated by the coat's Fresnel so the layering conserves energy: what
    // the coat reflects, the base doesn't get.
    //
    // ONE lobe serves both extensions. KHR_materials_coat is a superset that the
    // spec maps clearcoat onto 1:1 (coatFactor <- clearcoatFactor and so on), so
    // the loader folds clearcoat into the coat fields and `hasCoat` gates only
    // the four things coat ADDS: a tunable IOR, a coloured tint, darkening, and
    // anisotropy. A clearcoat-only asset arrives here with ior 1.5, white tint,
    // darkening 0 and anisotropy 0, which reduces this block exactly to the
    // clearcoat lobe that shipped before — verified byte-for-byte, not asserted.
    //
    // The coat shades with the BASE normal. Both extensions allow a separate
    // coat/clearcoat normal texture; neither is read. README, known gaps.
    if (F_COAT && clearcoatFactor > 0.0) {
        // f0 from the coat's IOR rather than the literal 0.04 this used to
        // hardcode. For a clearcoat-only asset coatIor is 1.5 and
        // ((1.5-1)/(1.5+1))^2 is exactly 0.04, so this is an identity there.
        //
        // The spec allows coatIor 0 for backwards compatibility. Clamping to 1
        // maps that to f0 = 0 — a coat that reflects nothing head-on and still
        // Fresnels toward 1 at grazing — rather than to ((0-1)/(0+1))^2 = 1, a
        // full mirror, which is certainly not what "no IOR" is asking for.
        float coatIor = max(MAT.p8.x, 1.0);
        float ccF0 = (coatIor - 1.0) / (coatIor + 1.0);
        ccF0 *= ccF0;

        bool  hasCoat      = MAT.p9.w > 0.5;
        float coatDarkAmt  = MAT.p8.y;              // 0 for clearcoat-only assets
        float coatAnisoStr = clamp(MAT.p8.z, 0.0, 1.0);
        float coatAnisoRot = MAT.p8.w;
        vec3  coatColor    = MAT.p9.rgb;
        if (hasCoat) {
            coatColor *= texture(coatColorTex, xfUV(XF_COAT_COLOR, inUV)).rgb;
            // Per spec: strength rides B; RG is a direction VECTOR biased into
            // [0,1], whose angle ADDS to the authored rotation. The absent-map
            // default for this slot is (1, 0.5, 1), not white — see
            // createSamplerAndDefaults() for why white would be a 45° rotation.
            vec3 ta = texture(coatAnisotropyTex, xfUV(XF_COAT_ANISOTROPY, inUV)).rgb;
            coatAnisoStr *= ta.b;
            coatAnisoRot += atan(ta.g * 2.0 - 1.0, ta.r * 2.0 - 1.0);
        }

        // KHR_materials_coat's coatNormalTexture — the coat gets its OWN shading
        // normal, so a smooth varnish over a bumpy base stays smooth.
        //
        // Perturbed from the GEOMETRIC normal, not the base's shaded one: the
        // coat is a layer on the surface, not a modification of the base's
        // microsurface, so it should not inherit the base's bumps. Absent map =
        // flat = Ng.
        //
        // Gated on hasCoat, which keeps every KHR_materials_clearcoat asset on
        // the base normal exactly as before — that extension has a
        // clearcoatNormalTexture too and this lobe never read it, so switching
        // those assets to Ng here would be an unrelated behavioural change
        // smuggled in on a coat commit.
        vec3 Nc = N;
        if (hasCoat) {
            Nc = applyNormalMap(Ng, texture(coatNormalTex, xfUV(XF_COAT_NORMAL, inUV)).xyz * 2.0 - 1.0,
                                frameT, frameB, frameValid);
        }
        // Every coat-lobe dot product is against Nc. Shadowing the outer names
        // inside this block is deliberate: it makes it a compile error to reach
        // for the base normal's dots by accident anywhere below.
        float ndotv = max(dot(Nc, V), 1e-4);
        float ndotl = max(dot(Nc, L), 0.0);
        float ndoth = max(dot(Nc, H), 0.0);

        float ca = clearcoatRoughness * clearcoatRoughness;
        float ccF = (ccF0 + (1.0 - ccF0) * pow(clamp(1.0 - ndotv, 0.0, 1.0), 5.0)) * clearcoatFactor;
        float ccFd = (ccF0 + (1.0 - ccF0) * pow(clamp(1.0 - vdoth, 0.0, 1.0), 5.0));

        // Coat anisotropy, direct light only — the same treatment, and the same
        // D/V pair, the base material's KHR_materials_anisotropy gets above, so
        // the two layers stretch consistently. Needs a tangent frame; without
        // one (no UVs) it falls back to the isotropic lobe rather than guessing
        // a direction. Anisotropic IBL is not attempted here for the reason
        // documented on the base lobe: bending the reflection across the
        // analytic sky's hard horizon reads as a seam, not as a stretch.
        float ccSpec;
        if (coatAnisoStr > 0.0 && frameValid) {
            vec2 cdir = vec2(cos(coatAnisoRot), sin(coatAnisoRot));
            vec3 cT = normalize(frameT * cdir.x + frameB * cdir.y);
            vec3 cB = normalize(cross(Nc, cT));
            float cat = mix(ca, 1.0, coatAnisoStr * coatAnisoStr);
            float cab = ca;
            float ccD = D_GGX_anisotropic(ndoth, dot(cT, H), dot(cB, H), cat, cab);
            float ccV = V_GGX_anisotropic(ndotl, ndotv, dot(cB, V), dot(cT, V),
                                          dot(cT, L), dot(cB, L), cat, cab);
            ccSpec = ccD * ccV * ccFd;
        } else {
            float ccD = D_GGX(ndoth, ca);
            float ccG = G_SchlickSmith(ndotv, ndotl, ca);
            ccSpec = (ccD * ccG) * ccFd / max(4.0 * ndotv * ndotl, 1e-4);
        }

        vec2 ccAb = envBrdf(vec2(ndotv, clearcoatRoughness));
        vec3 ccIbl = envPrefiltered(reflect(-V, Nc), clearcoatRoughness * maxLod) * envSpecScale()
                   * (ccF0 * ccAb.x + ccAb.y);

        // What the base sees through the coat: tint, then darkening. Both are
        // KHR_materials_coat only; for clearcoat both terms are vec3(1).
        //
        // TWO transmittances, because the spec gives R two forms and they are
        // not interchangeable (issue #90). Verbatim:
        //
        //   R_directlight = (fresnel(N, V) + fresnel(N, L)) * 0.5
        //   R_IBL         = (fresnel(N, V) + F_0 + 0.5 * F_90) * 0.5
        //
        // The IBL one is L-INDEPENDENT — "light is coming from all angles", so
        // the incoming half is the hemisphere average F_0 + 0.5*F_90 rather than
        // a Fresnel at one direction. Using the direct form for ambient light is
        // what produced #90: fresnel(N,L) goes to 1 as N·L goes to 0, so the
        // ambient term was darkened hardest exactly where there is no direct
        // light to darken — a measured -36.9% at the terminator against -3.2% on
        // the lit side, i.e. a hard dark band on the shadow side.
        vec3 baseThroughCoatDirect = vec3(1.0);
        vec3 baseThroughCoatAmb    = vec3(1.0);
        if (hasCoat) {
            // Coloured absorption. The authored colour is the tint at NORMAL
            // incidence and represents light crossing the coat TWICE, so the
            // view-dependent path length is 1/cos(theta_t) after refraction.
            // Total internal reflection (sin2T >= 1) cannot happen entering a
            // denser medium, but the guard costs nothing and keeps the pow()
            // away from a NaN if coatIor is ever driven below 1.
            float cosI  = clamp(ndotv, 1e-4, 1.0);
            float sin2T = (1.0 - cosI * cosI) / max(coatIor * coatIor, 1e-4);
            vec3 tint = vec3(0.0);
            if (sin2T < 1.0) {
                float cosT = sqrt(1.0 - sin2T);
                tint = pow(max(coatColor, vec3(1e-4)), vec3(1.0 / max(cosT, 1e-4)));
            }
            // T = (1-R)^2 is the spec's geometric series over an infinite number
            // of internal reflections, not merely a two-way pass.
            //
            // The roughness modulation scales R, NOT T: "we can approximate this
            // empirically by scaling the average reflectance, R, by
            // 1.0 - M_c * 0.5". An earlier revision here applied it to T and
            // described that as following the spec; it was backwards.
            float fV = ccF0 + (1.0 - ccF0) * pow(clamp(1.0 - ndotv, 0.0, 1.0), 5.0);
            float fL = ccF0 + (1.0 - ccF0) * pow(clamp(1.0 - ndotl, 0.0, 1.0), 5.0);
            float roughScale = 1.0 - clearcoatRoughness * 0.5;
            float Rdir = 0.5 * (fV + fL) * roughScale;
            // The incoming half for IBL is a hemisphere average, and this is
            // where we deliberately DEPART from the spec's arithmetic.
            //
            // The spec computes it as F_0 + 0.5*F_90, describing that as "the
            // hemisphere-averaged reflectance ... a value halfway between F_0
            // and F_90". With F_90 = 1 that is 0.54 — but a value halfway
            // between F_0 and F_90 is NOT a hemisphere average, because it
            // weights grazing angles as heavily as normal ones. The cosine-
            // weighted hemispherical average of a Schlick Fresnel is
            //
            //     F_0 + (1 - F_0) * integral_0^1 (1-u)^5 * 2u du
            //   = F_0 + (1 - F_0) * 2*B(2,6)
            //   = F_0 + (1 - F_0) * 0.0476
            //
            // which is 0.086 for a 1.5-IOR coat — 6.3x smaller than 0.54. Taking
            // the spec literally darkens ambient light by 48% at full weight
            // against direct light's ~8%, and that gap is what puts a hard dark
            // band on the unlit side of every coated surface (#90). With the
            // true average it is 12% against 8%, and the band goes away.
            //
            // DXR_MODELVIEWER_COAT_SPEC_HEMI=1 restores the literal formula so
            // the difference stays measurable rather than becoming folklore.
            float hemiAvg = (ubo.viewport.w > 0.5)
                          ? (ccF0 + 0.5)                       // spec, literal
                          : (ccF0 + (1.0 - ccF0) * 0.047619);  // true cosine-weighted
            float Ribl = 0.5 * (fV + hemiAvg) * roughScale;
            float Tdir = (1.0 - Rdir) * (1.0 - Rdir);
            float Tibl = (1.0 - Ribl) * (1.0 - Ribl);
            float amt  = clamp(coatDarkAmt, 0.0, 1.0) * clearcoatFactor;
            baseThroughCoatDirect = tint * mix(1.0, Tdir, amt);
            baseThroughCoatAmb    = tint * mix(1.0, Tibl, amt);
        }

        // The coat's own reflection splits the same way: its GGX highlight is
        // direct light, its prefiltered-environment term is ambient.
        direct  = direct  * (1.0 - ccF) * baseThroughCoatDirect
                + vec3(ccSpec) * keyScale * ndotl * clearcoatFactor;
        ambient = ambient * (1.0 - ccF) * baseThroughCoatAmb
                + ccIbl * ao * clearcoatFactor;
    }

    vec3 color = direct + ambient;

    // ── KHR_materials_transmission + KHR_materials_volume ────────────────────
    // Refract through the surface, find where the ray leaves the volume, project
    // that exit point to screen space and read the already-rendered scene there.
    // This is why transmission needed its own milestone: it consumes a copy of
    // the frame, and that copy is per view tile in the atlas.
    //
    // The sample is scene-linear radiance (see the sceneColor declaration), so
    // everything below — Beer-Lambert absorption, the baseColor tint, and the
    // diffuse-lobe replacement — operates on radiance, which is the only space
    // in which any of them is physically meaningful. That is the substantive
    // argument for capturing a linear copy rather than decoding the displayed
    // one: an inverse tone curve would hand this block an approximation of
    // radiance that is unrecoverably clipped wherever the scene exceeded
    // display white.
    //
    // ubo.tone.w is the issue #75 acceptance probe. It forces thickness 0 (so
    // the ray degenerates to the fragment's own screen position) and mip 0, and
    // makes the surface output its raw sample instead of shading it — the
    // display transform at the end of main() is still applied, unchanged and
    // exactly once, so a correct sample makes every transmissive surface
    // reproduce the pixels behind it and visually vanish. Enable with
    // DXR_MODELVIEWER_TRANSMISSION_PROBE=1.
    bool probe = F_DEBUG && ubo.tone.w > 0.5 && ubo.tone.w < 1.5;   // transmission probe ONLY
    if (F_TRANSMISSION && transmissionFactor > 0.0) {
        // Ray through the volume. thickness 0 (a thin surface) degenerates to
        // sampling straight behind the fragment, which is the correct
        // "infinitely thin" behaviour the transmission spec describes.
        // thicknessFactor is expressed in the material's LOCAL space, so the ray
        // has to be scaled by the model matrix before it is walked in world
        // space — Khronos' getVolumeTransmissionRay does the same. Without it a
        // scaled model refracts by the wrong distance, and this viewer auto-fits
        // every scene it loads, so scaled models are the norm rather than the
        // exception. Scale is the length of the model matrix's basis columns.
        vec3 modelScale = vec3(length(pc.model[0].xyz),
                               length(pc.model[1].xyz),
                               length(pc.model[2].xyz))
                        * length(ubo.scene[0].xyz);   // turntable scale (uniform)
        float worldThickness = volumeThickness
                             * max(max(modelScale.x, modelScale.y), modelScale.z);
        vec3 refracted = refract(-V, N, 1.0 / max(ior, 1.0001));
        vec3 exitPos = probe ? inWorldPos
                             : inWorldPos + normalize(refracted) * worldThickness;

        vec4 clip = ubo.viewProj * vec4(exitPos, 1.0);
        vec2 ndc = clip.xy / max(clip.w, 1e-5);
        // Y is inverted because the renderer rasterises through a NEGATIVE-height
        // viewport (+Y-up world without a view-matrix flip), so NDC +Y is image
        // row 0. Then scale into the viewport's sub-rect of the colour target —
        // sampling the full [0,1] would read past what was actually rendered.
        vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * ubo.viewport.xy;
        uv = clamp(uv, vec2(0.001), ubo.viewport.xy - vec2(0.001));

        // Roughness picks the mip: a rough transmissive surface blurs what is
        // behind it. Same idea as the prefiltered IBL chain, applied to scene
        // colour instead of the environment.
        float sceneLod = probe ? 0.0 : float(textureQueryLevels(sceneColor) - 1) * roughness;
        vec3 transmitted = sampleSceneColor(uv, sceneLod);

        if (probe) {
            // Acceptance probe: hand the raw sample to the display transform.
            color = transmitted;
        } else {
            // Volume absorption, Beer-Lambert: T(x) = attenuationColor^(x/distance).
            // An infinite attenuation distance (the glTF default) means no
            // absorption at all, so guard rather than divide by it.
            if (attenuationDist > 0.0 && !isinf(attenuationDist)) {
                vec3 sigma = -log(clamp(attenuationColor, vec3(1e-4), vec3(1.0))) / attenuationDist;
                transmitted *= exp(-sigma * max(volumeThickness, 0.0));
            }

            // baseColor tints what passes through; metals absorb it entirely.
            transmitted *= albedo;

            // ── KHR_materials_scatter (draft; issue #79) ─────────────────────
            // The spec's thin-walled model mixes the specular BTDF toward a
            // diffuse scatter lobe:
            //
            //   mix(specular_btdf(a) * baseColor,
            //       scatter_bsdf(multiscatterColor, g),
            //       scatterStrength)
            //
            // and splits that lobe's energy by anisotropy: (1+g)/2 forward
            // through the surface, (1-g)/2 backward as reflection. g=+1 is a
            // pure Lambertian BTDF, g=-1 a pure Lambertian BRDF (opaque).
            //
            // VOLUMETRIC MODE USES THIS SAME PATH. The spec explicitly allows
            // it — "it is acceptable to approximate volumetric mode using
            // thin-walled mode behavior" for dense subsurface materials — and
            // full transport (Kulla-Conty multi->single albedo remap driving a
            // Henyey-Greenstein walk) has no place in a forward raster pass.
            // Dense is exactly the regime these conformance assets sit in:
            // attenuationDistance 0.01 against thicknessFactor 8.9.
            //
            // Substituting the lobe also side-steps the absorption above, which
            // is the whole point of the extension: in a dense volume Beer-
            // Lambert removes essentially all the transmitted light, and
            // scattering is what puts it back. Rendered without scatter these
            // materials go nearly black, which is exactly what we measured.
            // How MUCH of the light actually undergoes multiple scattering. This
            // is the term that makes attenuationDistance matter: optical depth
            // tau = thickness / attenuationDistance, so a sparse volume (long
            // attenuation distance) barely scatters and stays a mostly-clear
            // specular BTDF showing the backdrop, while a dense one is fully
            // diffused into the scatter lobe.
            //
            // Getting this wrong is not subtle. Mixing on scatterStrength alone
            // discards the Beer-Lambert result above, and since every asset in
            // the conformance set sets scatterStrengthFactor = 1 that collapses
            // to "always fully scattered" — the 4x4 density grid then renders
            // four IDENTICAL rows, which is how the bug was caught.
            //
            // Thin-walled mode has no volume to be optically deep, so it scatters
            // on strength alone, which is what the spec's thin-walled BSDF says.
            float opticalDepth = (attenuationDist > 0.0 && !isinf(attenuationDist))
                               ? max(worldThickness, 0.0) / attenuationDist
                               : 0.0;
            float density = (volumeThickness > 0.0) ? (1.0 - exp(-opticalDepth)) : 1.0;
            float scatterMix = scatterStrength * density;
            // The spec's Kulla-Conty remap, multi-scatter albedo -> single-scatter
            // albedo. Gated behind a switch because whether it BELONGS here is a
            // real question, not a formality: the spec applies it to derive the
            // transport coefficients (sigma_s = sigma_t * rho_ss), and we do no
            // transport. A single Lambertian lobe standing in for the CONVERGED
            // multi-bounce result should carry the multi-scatter albedo the artist
            // authored, not the per-bounce one. Measured both ways below.
            vec3 lobeAlbedo = multiscatterColor;
            if (ubo.viewport.z > 0.5) {   // DXR_MODELVIEWER_KULLA_CONTY=1
                vec3 rms = clamp(multiscatterColor * scatterStrength, vec3(0.0), vec3(1.0));
                vec3 ks = vec3(4.09712) + 4.20863 * rms
                        - sqrt(vec3(9.59217) + 41.6808 * rms + 17.7126 * rms * rms);
                lobeAlbedo = (vec3(1.0) - ks * ks) / (vec3(1.0) - scatterG * ks * ks);
            }
            if (scatterMix > 0.0) {
                // Backward half: a Lambertian reflection lobe of multi-scatter
                // albedo. Same shape as the diffuse lobe, different albedo.
                // Scene lights enter the scatter lobe exactly as the key does:
                // without this, every subsurface material (paper, wax, jelly) is
                // unlit in Scene mode -- its diffuse is taken out above and
                // nothing puts the scattered light back.
                vec3 scatterBack = (lobeAlbedo / PI) * (vec3(keyScale) * ndotl + sceneIrr)
                                 + envIrradiance(N) * envDiffScale() * lobeAlbedo * ao;
                // Forward half: what lies behind, fully diffused. The top mip of
                // the scene chain is the most-blurred copy available, which is
                // the closest stand-in for a diffuse transmission lobe.
                float diffuseLod = float(textureQueryLevels(sceneColor) - 1);
                vec3 scatterFwd = sampleSceneColor(uv, diffuseLod) * lobeAlbedo;

                float fwd = 0.5 * (1.0 + scatterG);
                float bwd = 0.5 * (1.0 - scatterG);
                vec3 scatterLobe = fwd * scatterFwd + bwd * scatterBack;

                transmitted = mix(transmitted, scatterLobe, scatterMix);
            }

            // Transmission replaces the DIFFUSE lobe — the specular reflection
            // off the surface stays. That is what makes glass read as glass
            // rather than as a hole in the image.
            // Same `dr` the direct diffuse was built with, so transmission
            // subtracts exactly the lobe that was added rather than a
            // Lambertian approximation of it.
            vec3 diffuseTerm = (kd * albedo / PI * dr) * vec3(keyScale) * ndotl
                             + diffuseIBL * ao + sceneDiffuse;
            vec3 transmissionTerm = transmitted * (1.0 - metallic);
            color += (transmissionTerm - diffuseTerm) * transmissionFactor;
        }
    }

    // ── KHR_materials_fuzz (draft) ───────────────────────────────────────────
    // Fine surface fibres — peach skin, velvet, dust, soot. Intended to replace
    // KHR_materials_sheen, and its two differences from sheen are both here.
    //
    // POSITION. Fuzz is the TOPMOST layer, above the coat; sheen sits below it.
    // That is why this block is at the end of main() and the sheen block is
    // before the coat's. `hasFuzz` routes the shared colour/roughness lanes to
    // one place or the other.
    //
    // WEIGHT. Sheen used its colour as an intensity, so a black sheen colour
    // disabled the layer and black fuzz was inexpressible. Fuzz has a separate
    // weight, and the spec's layering
    //   fuzz = fuzzColor·refl·weight + base·mix(1, 1-refl, weight)
    // multiplies the COLOUR rather than gating the layer — so a black fuzzColor
    // darkens what is underneath instead of vanishing. Soot is the motivating
    // case, and it is the reason the extension exists.
    //
    // The reflectance is the directional albedo of the Charlie/Ashikhmin lobe,
    // read from the table sheen_lut.frag already bakes. The spec recommends the
    // Zeltner/Burley/Chiang LTC sheen model, which is the same family; reusing
    // one table keeps the layering weight consistent with the lobe actually
    // evaluated, exactly as sheen's energy compensation does.
    //
    // An earlier note here claimed Efz saturated at its 1.0 clamp below fuzz
    // roughness ~0.5, and that a dark fuzz therefore nulled the surface. That was
    // an artifact of issue #87, not a property of the lobe: `ndotv` was pinned at
    // its 1e-4 clamp, so every sample landed on the LUT's grazing edge, where a
    // directional albedo legitimately does approach 1. Re-measured head-on with
    // #87 fixed, E runs 0.000 at roughness 0.05 to 0.148 at 1.0 — small,
    // monotonic, and nowhere near the clamp.
    //
    // Skipped under the #75 transmission probe, which asserts on `color` being
    // the raw scene sample; a layer over the top would break that.
    if (F_FUZZ && hasFuzz && fuzzFactor > 0.0 && !probe) {
        float Efz = texture(sheenLUT, vec2(ndotv, sheenRoughness)).r;
        vec3 fuzzDirect = sheenColor * D_Charlie(ndoth, sheenRoughness)
                        * V_Ashikhmin(ndotl, ndotv) * keyScale * ndotl;
        // Ambient fuzz: the irradiance cube stands in for the full integral,
        // weighted by the same directional albedo. Same approximation the sheen
        // lobe makes, and the same caveat.
        vec3 fuzzAmb = sheenColor * envIrradiance(N) * envDiffScale() * Efz * ao;
        color = (fuzzDirect + fuzzAmb) * fuzzFactor
              + color * mix(1.0, 1.0 - Efz, fuzzFactor);
    }

    // ── KHR_materials_emissive_strength ──────────────────────────────────────
    // A plain multiplier on the emissive term, which is exactly what lets an
    // emissive surface exceed 1.0 and actually reach the tone curve's shoulder.
    if (F_EMISSIVE && (!probe || transmissionFactor <= 0.0)) color += emissive * emissiveStrength;

    // Scene-linear radiance, captured for transmission BEFORE the display
    // transform below (issue #75).
    vec3 sceneLinear = color;

    // Exposure + tone curve, THEN the transfer function. Tone mapping runs on
    // both swapchain paths — only the sRGB *encode* is conditional (an sRGB
    // swapchain format gets that from the blit's hardware write). This runs
    // exactly once per pixel per pass, and the transmitted contribution folded
    // into `color` above has not been through it before.
    if (F_DEBUG && ubo.skyRig.w > 0.5 && ubo.skyRig.w < 1.5) {
        // Leia Viewer reference: gamma-space shading, no curve, no exposure.
        // Decoded with the exact sRGB curve, so the transfer below hands the
        // display the very code value Unity wrote.
        vec3 u = clamp(unityGammaRig(N, V, albedo, metallic, roughness, ao), 0.0, 1.0);
        color = srgbToLinear(u);
    } else {
        // skyRig2.w: contrast about mid-grey before the curve (a power on
        // luminance, hue kept), so the darks go deeper and the curve
        // still rolls the highlights off.
        if (ubo.skyRig2.w != 0.0) {
            float Y = max(dot(color, vec3(0.2126, 0.7152, 0.0722)), 1e-6);
            color *= pow(Y / 0.18, ubo.skyRig2.w);
        }
        color = applyToneMapping(color, ubo.tone);
    }
    if (natural) {
        // Less saturated, as real cloth under white light (display values). Strong
        // paint colours (saturation above ~0.7) keep their colour.
        vec3 u = linearToSrgb(color);
        float hi = max(u.r, max(u.g, u.b));
        float sat = (hi - min(u.r, min(u.g, u.b))) / max(hi, 1e-4);
        float keep = mix(0.68, 0.95, smoothstep(0.55, 0.80, sat) * smoothstep(0.15, 0.40, hi));
        u = mix(vec3(dot(u, vec3(0.2126, 0.7152, 0.0722))), u, keep);
        // Comfort ceiling: large near-white areas are hard to look at in 3D and show
        // crosstalk first. Roll the brightest channel off above 0.62 towards 0.88, hue kept.
        float mx = max(u.r, max(u.g, u.b));
        if (mx > 0.62) u *= (0.62 + 0.26 * (1.0 - exp(-(mx - 0.62) / 0.26))) / mx;
        color = srgbToLinear(u);
    }
    if (ubo.cameraPos.w > 0.5) color = linearToSrgb(color);
    // Output alpha. The model pipeline has blending OFF, so this value REPLACES
    // the backdrop's alpha 1 in the colour target and reaches the swapchain as
    // is. The material alpha (base texture alpha x factor, e.g. a BLEND
    // material's soft edges or a hair card) therefore punched holes through an
    // opaque window and the desktop showed through bright, faded surfaces.
    // Opaque mode (hemiGround.w = 1) writes 1: the window is fully opaque
    // unless the user asked for the transparent background. Transparent mode
    // keeps the material alpha as before.
    //
    // glTF alphaMode: OPAQUE and MASK are fully opaque (matAlpha = 1 above), so
    // they write 1 in both modes. BLEND writes PREMULTIPLIED colour; its
    // pipeline blends ONE / ONE_MINUS_SRC_ALPHA on colour and alpha, so over
    // an opaque window the alpha stays 1, and over the transparent clear the
    // target holds premultiplied colour, which is what the compositor takes
    // (the hand overlay's SRC_ALPHA "over" lands on the same values).
    if (F_ALPHA_BLEND && alphaMode == 2) {
        outColor = vec4(color * matAlpha, matAlpha);
        outSceneLinear = vec4(sceneLinear * matAlpha, matAlpha);   // write-masked off
    } else {
        float outA = (ubo.hemiGround.w > 0.5) ? 1.0 : matAlpha;
        outColor = vec4(color, outA);
        outSceneLinear = vec4(sceneLinear, matAlpha);
    }
    // Every exit writes the sample mask (all samples unless MASK narrowed it):
    // an output written on some paths only is undefined on the others.
    // TRAP: written inside the MASK branch instead, the MoltenVK/Metal shader
    // compiler crashes (XPC_ERROR_CONNECTION_INTERRUPTED, pipeline -3).
    MV_WRITE_SAMPLE_MASK();
}

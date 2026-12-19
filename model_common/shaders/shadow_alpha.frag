#version 450
// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Scene-light shadow pass for MASK and BLEND materials (glTF alphaMode).
//
// The shadow pipeline is depth-only (pbr.vert, no fragment stage), which casts
// a cut-out's whole quad. This twin pipeline adds the one thing that matters:
// discard where the material is see-through, so leaves, cards and fur shells
// cast the shape they draw. MASK uses its own alphaCutoff; BLEND has none, so
// it casts where alpha >= 0.5 (a common engine convention: a shadow map holds
// one depth, so a half-transparent surface either occludes or does not).
//
// Base colour only: the same texture, KHR_texture_transform and factor pbr.frag
// reads. Opaque and transmissive primitives keep the depth-only pipeline.
#extension GL_GOOGLE_include_directive : require
#include "material_slots.glsl"

layout(location = 2) in vec2 inUV;

layout(push_constant) uniform Push {
    mat4 model;
    vec4 baseColorFactor;
    vec4 mrParams;
    vec4 emissive;     // w = material index
} pc;

// Must match pbr.frag's MatExt (and ModelRenderer::MaterialExtGpu): the stride
// is the layout, see material_slots.glsl. Only p10 and the base-colour UV
// transform are read here.
struct MatExt {
    vec4 p[MV_MAT_VEC4S];
    vec4 uvXf[MV_TEX_SLOTS];
    vec4 uvRot[MV_TEX_SLOTS];
};
layout(set = 0, binding = 1, std430) readonly buffer MatExtBuf {
    MatExt materials[];
} matExt;

layout(set = 1, binding = 0) uniform sampler2D baseColorTex;

void main() {
    int m = int(pc.emissive.w + 0.5);
    vec4 os = matExt.materials[m].uvXf[0];
    float r = matExt.materials[m].uvRot[0].x;
    vec2 p = inUV * os.zw;
    if (r != 0.0) {
        float c = cos(r), s = sin(r);
        p = vec2(c * p.x - s * p.y, s * p.x + c * p.y);
    }
    float a = texture(baseColorTex, p + os.xy).a * pc.baseColorFactor.a;
    vec4 p10 = matExt.materials[m].p[10];
    float cutoff = (int(p10.x + 0.5) == 1) ? p10.y : 0.5;
    if (a < cutoff) discard;
}

// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Opaque depth pre-pass: position only. Same skinning and turntable as
// pbr.vert through model_xform.glsl, and `invariant gl_Position` in both, so
// the colour pass can test depth EQUAL against what this pass wrote. The
// normal, tangent and UV work pbr.vert does is skipped. outViewZ feeds the
// transparent-mode foreground clip in depth_prepass.frag.
#version 450
#extension GL_GOOGLE_include_directive : require

layout(location = 0) in vec3  inPos;
layout(location = 3) in uvec4 inJoints0;
layout(location = 4) in vec4  inWeights0;

// Prefix of pbr.vert's UBO (std140 offsets are identical up to `scene`).
layout(set = 0, binding = 0) uniform UBO {
    mat4 viewProj;
    mat4 view;
    vec4 cameraPos;
    vec4 lightDir;     // .w = clipFar (view-space; 0 = off)
    mat4 invViewProj;
    mat4 scene;
} ubo;

layout(push_constant) uniform Push {
    mat4 model;
    vec4 baseColorFactor;
    vec4 mrParams;     // z = isSkinned, w = jointBase
    vec4 emissive;
} pc;

layout(std430, set = 3, binding = 0) readonly buffer Joints {
    mat4 jointMat[];
};

layout(location = 3) out float outViewZ;

#include "model_xform.glsl"

invariant gl_Position;

void main() {
    mat4 m = mvVertexModelMatrix();
    vec4 world = m * vec4(inPos, 1.0);
    outViewZ = (ubo.view * world).z;
    gl_Position = ubo.viewProj * world;
}

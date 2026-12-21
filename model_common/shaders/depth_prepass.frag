// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Opaque depth pre-pass, transparent-window variant: the same foreground clip
// pbr.frag applies (drop geometry behind the display plane), so the pre-pass
// writes no depth where the colour pass will not draw. In an opaque window the
// pre-pass has no fragment shader at all.
#version 450

layout(location = 3) in float inViewZ;

layout(set = 0, binding = 0) uniform UBO {
    mat4 viewProj;
    mat4 view;
    vec4 cameraPos;
    vec4 lightDir;     // .w = clipFar (view-space; 0 = off)
} ubo;

void main() {
    if (ubo.lightDir.w > 0.0 && inViewZ > ubo.lightDir.w) discard;
}

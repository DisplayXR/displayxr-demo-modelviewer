// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Background skybox. Reconstructs a world-space view ray per pixel from
// inverse(viewProj) and samples the PREFILTERED environment cube at a high mip
// (blurred) rather than the sharp analytic sky: the background sits far from
// the display's zero-disparity plane, where sharp high-contrast features (the
// sun disk, hard gradients) cause lightfield cross-talk / ghosting. A soft sky
// stays comfortable. Drawn (opaque mode only) behind the model, depth off.
//
// BACKDROP WALL (ubo.backdrop.x = 1, docs/backdrop.md). Instead of the sky, the
// same fullscreen triangle draws a soft wall a little behind the glass: each
// pixel's view ray is intersected with the plane z = -depth of the locate space
// (display plane = z 0), so every view sees the wall from its own position and
// it has real depth and head parallax. It is a light pool plus low-contrast,
// low-frequency, APERIODIC mottle (a regular pattern would give false matches
// between views), tinted from the model's average colour. Never depth tested,
// so it cannot conflict with the model.
#version 450
#extension GL_GOOGLE_include_directive : require
#include "tonemap.glsl"
#include "scene_lights.glsl"

layout(location = 0) in vec2 inUV;   // NDC [-1,1]

layout(set = 0, binding = 0) uniform UBO {
    mat4 viewProj;
    mat4 view;
    vec4 cameraPos;
    vec4 lightDir;
    mat4 invViewProj;
    mat4 scene;        // turntable: model -> world for geometry only (see UniformBlock)
    vec4 tone;         // x=exposure (2^EV), y=curve id, z=directional-light scale,
                       // w=probe select (unused here)
    vec4 viewport;     // xy = viewport/target ratio, z/w = pbr.frag switches (unused here)
                       // — full lane ownership: ModelRenderer::UniformBlock
    vec4 studio;       // (studio rig: unused here, declared to reach sceneInfo)
    vec4 studioFill;
    vec4 studioRim;
    vec4 hemiSky;
    vec4 hemiGround;
    vec4 sceneInfo;    // y = Scene mode on, z = the ambient scale pbr.frag dims the sky IBL by
    vec4 sceneLights[MV_MAX_SCENE_LIGHTS * MV_SCENE_LIGHT_VEC4S];   // (unused here)
    vec4 backdrop;       // x = 1 wall / 0 sky, y = wall depth behind the glass,
                         // z = 1 / mottle feature period, w = mottle amplitude
    vec4 backdropTint;   // OKLab L, a, b of the pool centre; w = 1 / (2 sigma^2)
    vec4 backdropCentre; // xy = centre of the canvas on the display plane, z = wall gain
} ubo;
layout(set = 2, binding = 1) uniform samplerCube prefilteredMap;

layout(location = 0) out vec4 outColor;
// Scene-linear twin of outColor — see pbr.frag (issue #75). The sky MUST write
// it: it is the backdrop most transmissive surfaces actually sample, and the
// subpass declares two colour attachments, so a shader that writes only
// location 0 leaves the linear attachment undefined wherever it draws.
layout(location = 1) out vec4 outSceneLinear;

// Inverse sRGB EOTF (accurate piecewise). Must match pbr.frag so the sky and
// the model encode identically. Gated by ubo.cameraPos.w (1 = encode, 0 = skip).
vec3 linearToSrgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return mix(hi, lo, vec3(lessThan(c, vec3(0.0031308))));
}

float bdHash(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}
// Smooth value noise in [-1, 1], quintic interpolation (no visible lattice).
float bdNoise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float a = bdHash(i), b = bdHash(i + vec2(1.0, 0.0));
    float c = bdHash(i + vec2(0.0, 1.0)), d = bdHash(i + vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y) * 2.0 - 1.0;
}
vec3 bdOklabToLinear(vec3 lab) {
    float l = lab.x + 0.3963377774 * lab.y + 0.2158037573 * lab.z;
    float m = lab.x - 0.1055613458 * lab.y - 0.0638541728 * lab.z;
    float s = lab.x - 0.0894841775 * lab.y - 1.2914855480 * lab.z;
    l = l * l * l; m = m * m * m; s = s * s * s;
    return vec3( 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
                -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
                -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s);
}

// The Leia viewer's default background, reproduced: its glow texture
// (Background_Gradient, a Gaussian spot; lifted here from 0.063..0.33 to
// 0.30..0.50 and widened, because the original read too dark on the panel) times
// 2 * tint, computed in sRGB as that app does (gamma colour space), on a wall
// about one display height behind the glass, with a fine film grain.
void backdropWall(vec3 world) {
    vec3 cam = ubo.cameraPos.xyz;
    vec3 ray = world - cam;
    float glow = 0.30;
    float grain = 0.0;
    if (ray.z < -1.0e-6) {
        vec2 hit = cam.xy + ray.xy * ((-ubo.backdrop.y - cam.z) / ray.z) - ubo.backdropCentre.xy;
        // Halo measured on the installed Leia Viewer (SR build): a smooth
        // centre-to-edge fade, no rim. Units: display heights on the wall.
        float invVH = sqrt(ubo.backdropTint.w * 1.445);   // w = 1 / (2 (0.85 vH)^2)
        float e = length((hit * invVH - vec2(0.0, 0.18)) / 0.78);
        // The pool centre is held at display 0.55 on the tint's brightest channel (hue
        // kept), so a light model never gets a white wall behind it.
        float peak = max(ubo.backdropTint.x, max(ubo.backdropTint.y, ubo.backdropTint.z));
        float centre = min(1.27, 0.275 / max(peak, 1.0e-3));
        float edge = min(0.24, 0.35 * centre);
        glow = edge + (centre - edge) * exp(-(e * e));
        vec2 q = hit * ubo.backdrop.z;
        // Fixed to the wall, so it carries the wall's disparity.
        grain = 0.6 * bdNoise(q * 25.0 + vec2(11.3, 4.7)) + 0.4 * bdNoise(q * 60.0 + vec2(-3.1, 8.9));
    }
    vec3 srgb = clamp(2.0 * ubo.backdropTint.xyz * glow * (1.0 + ubo.backdrop.w * grain), 0.0, 1.0);
    // An authored DISPLAY colour: it does not go through the scene's tone curve.
    vec3 lin = mix(srgb / 12.92, pow((srgb + 0.055) / 1.055, vec3(2.4)), step(0.04045, srgb));
    lin *= ubo.backdropCentre.z;   // the Sky look's wall gain (1 elsewhere)
    // One-code triangular dither against banding: the 8-bit intermediate holds
    // LINEAR values under an sRGB swapchain, where this dark gradient has few codes.
    float n = (bdHash(gl_FragCoord.xy) + bdHash(gl_FragCoord.xy + 17.0) - 1.0) / 255.0;
    vec3 color = ubo.cameraPos.w > 0.5 ? linearToSrgb(lin) : lin;
    outColor = vec4(color + n, 1.0);
    // Scene-linear twin, so transmissive surfaces refract the wall: the value
    // that the exposure brings back to the wall's display colour.
    outSceneLinear = vec4(lin / max(ubo.tone.x, 1.0e-4), 1.0);
}

void main() {
    vec4 farp = ubo.invViewProj * vec4(inUV, 1.0, 1.0);
    vec3 world = farp.xyz / farp.w;
    if (ubo.backdrop.x > 0.5) { backdropWall(world); return; }
    vec3 dir = normalize(world - ubo.cameraPos.xyz);
    // Blur the background: sample well up the roughness-mip chain.
    float lod = float(textureQueryLevels(prefilteredMap) - 1) * 0.6;
    // Same exposure + curve as pbr.frag — the background and the model must be
    // graded identically or the model reads as pasted onto the environment.
    // The pre-curve radiance is what pbr.frag's `color` holds at the same point
    // (exposure is applied inside applyToneMapping), so the two shaders agree
    // on what "scene-linear" means and transmission composites like with like.
    vec3 sceneLinear = textureLod(prefilteredMap, dir, lod).rgb;
    // Scene mode dims the sky by the same factor as the ambient it feeds, so a
    // lit interior is not framed by a daylight backdrop -- and so transmissive
    // surfaces, which refract this backdrop, do not glow with it.
    if (ubo.sceneInfo.y > 0.5) sceneLinear *= ubo.sceneInfo.z;
    vec3 color = applyToneMapping(sceneLinear, ubo.tone);
    if (ubo.cameraPos.w > 0.5) color = linearToSrgb(color);
    outColor = vec4(color, 1.0);
    outSceneLinear = vec4(sceneLinear, 1.0);
}

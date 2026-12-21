// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The vertex placement shared by pbr.vert and depth_prepass.vert. The opaque
// depth pre-pass draws with depth test EQUAL in the colour pass, so both
// shaders must produce bit-identical gl_Position: they compute it with this one
// function, from the same inputs, and both declare `invariant gl_Position`.
// Change the arithmetic here only, never in one of the two shaders.
//
// Expects, declared by the including shader: inPos, inJoints0, inWeights0, the
// push block `pc` (model, mrParams), the UBO `ubo` (scene) and jointMat[].

// Model -> world for this vertex: the push model matrix, or linear-blend
// skinning from the joint SSBO (mrParams.z > 0.5, jointBase in mrParams.w),
// then the turntable scene transform.
mat4 mvVertexModelMatrix() {
    mat4 m = pc.model;
    if (pc.mrParams.z > 0.5) {
        // Linear-blend skinning. Joint matrices already carry skin->world, so the
        // push model is identity and this fully places the vertex.
        int base = int(pc.mrParams.w);
        m = inWeights0.x * jointMat[base + int(inJoints0.x)]
          + inWeights0.y * jointMat[base + int(inJoints0.y)]
          + inWeights0.z * jointMat[base + int(inJoints0.z)]
          + inWeights0.w * jointMat[base + int(inJoints0.w)];
    }
    // Turntable: the model turns inside a fixed world (sky, IBL, lights).
    return ubo.scene * m;
}

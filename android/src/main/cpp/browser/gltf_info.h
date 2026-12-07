// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// What the browser shows about a model before it is loaded, read from the glTF's JSON
// only (a .glb's first chunk, or a whole .gltf), never its buffers or textures, so
// listing a folder stays cheap. Today: how many animations it has.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

namespace mvbrowser {

struct GltfInfo {
	bool ok = false;      // the JSON was found and parsed
	int animations = 0;   // entries in the top-level "animations" array
};

// Reads `n` bytes at `offset` into `out`; false if it can't.
using ReadAt = std::function<bool(uint64_t offset, size_t n, void *out)>;

// `size` is the file's length. A file that starts with the "glTF" magic is read as a
// .glb (12-byte header, then the JSON chunk); anything else as .gltf JSON.
GltfInfo ReadGltfInfo(const ReadAt &read, uint64_t size);

} // namespace mvbrowser

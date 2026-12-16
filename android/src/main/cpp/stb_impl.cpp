// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// stb_image implementation TU. The glTF loader builds tinygltf with
// TINYGLTF_NO_STB_IMAGE and supplies a custom image loader that calls stbi_*;
// on desktop the stb implementation comes from displayxr::common, which the
// Android leg doesn't link — so define it here once. stb_image.h is supplied
// by tinygltf (FetchContent) on the include path.
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"


// stb_image_write likewise: the thumbnail cache encodes its PNGs with it
// (model_common/browser/thumbnail_cache.cpp). On desktop displayxr::common (or, on
// Linux, tinyusdz) carries the implementation. tinygltf ships the header.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

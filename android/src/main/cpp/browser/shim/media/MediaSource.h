// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// SHIM for the media player's src/media/MediaSource.h, which the copied
// browser/MediaLibrary.cpp includes for one call: MediaSource::IsSupported(name),
// "can the app open this file". The player's version knows image and video
// containers; here the answer is the formats the Android leg loads (glTF only,
// see android/src/main/cpp/CMakeLists.txt). Same namespace and signature as the
// original, nothing else from it.
#pragma once

#include <cctype>
#include <string>

namespace mp {

class MediaSource {
public:
    // True for the model formats the Android leg loads: .glb and .gltf, any case.
    static bool IsSupported(const std::string& path) {
        const size_t dot = path.rfind('.');
        if (dot == std::string::npos) return false;
        std::string ext = path.substr(dot + 1);
        for (char& c : ext) c = (char)std::tolower((unsigned char)c);
        return ext == "glb" || ext == "gltf";
    }
};

}  // namespace mp

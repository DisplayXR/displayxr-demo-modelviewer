// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The bundled sample models: the in-app browser's "Samples" source on every leg, in this
// order. Android ships them in its APK assets (android/src/main/assets/) and cycles them on
// a double tap; desktop copies them next to the executable, their thumbnails in thumbs/
// beside them (browser.cmake's mv_copy_browser_samples, and the installers).
//
// Thumbnail: `thumbs/<stem>_2x1.png`, a view pair (two 512 px views side by side), rendered
// by the viewer itself (its 3D mode's two views, default lighting and backdrop wall) with
// scripts/sample_thumbs/ and committed under android/src/main/assets/thumbs/. The browser's
// 2D page shows the left view; its 3D grid shows both (model_browser.h). A sample with no
// thumbnail shows the plain model glyph.
//
// The models listed in assets/remote_samples.json are too large for git: every build fetches
// them (sha256-verified) into the gitignored sample cache with scripts/fetch_samples.cmake,
// and the legs package them from there like the others (Android: an extra assets folder).
//
// Licences: docs/CREDITS.md (and NOTICE). The browser shows none: it browses whatever is
// on disk, so the bundled samples' attribution lives with the docs, not on that page.
#pragma once

namespace mvbrowser {

struct SampleModel {
	const char *file;   // e.g. "CesiumMan.glb"
	const char *title;  // the tile's caption
};

inline constexpr SampleModel kSampleModels[] = {
    {"sample.glb", "Damaged Helmet"},
    // Not in git: fetched at build time from the sample-models-v1 release
    // (assets/remote_samples.json, scripts/fetch_samples.cmake), like the four below.
    {"red_sentinel_robot.glb", "Sentinel Robot"},
    {"horse_head.glb", "Bronze Horse"},
    {"marble_bust.glb", "Roman Bust"},
    {"CesiumMan.glb", "Cesium Man"},
    // Not in git: fetched at build time from the sample-models-v1 release
    // (assets/remote_samples.json, scripts/fetch_samples.cmake).
    {"monster_hunter_jagernaut.glb", "Monster Hunter"},
    {"sneaker.glb", "Sneaker"},
    {"jetpack_cat.glb", "Jetpack Cat"},
    {"sea_turtle.glb", "Sea Turtle"},
    // In git (assets/Dexi.glb), like Cesium Man: our own furry character,
    // 5 clips, skin + morph-target face (docs/CREDITS.md).
    {"Dexi.glb", "Dexi"},
};
inline constexpr int kSampleModelCount = (int)(sizeof(kSampleModels) / sizeof(kSampleModels[0]));

} // namespace mvbrowser

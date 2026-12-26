# Model Viewer: credits

## App icon and bundled sample model

The Model Viewer icon shows a render of the bundled sample model, **"Battle Damaged Sci-fi Helmet - PBR"** (also known as *DamagedHelmet*),
from the Khronos glTF Sample Assets collection: <https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/DamagedHelmet>

- Rebuild and conversion to glTF: (c) 2018 ctxwing, licensed **CC BY 4.0** (<https://creativecommons.org/licenses/by/4.0/>).
- Earlier version of the model: (c) 2016 theblueturtle_, licensed **CC BY-NC 4.0** (<https://creativecommons.org/licenses/by-nc/4.0/>).
- TODO (legal): decide whether the NonCommercial term of the earlier version applies to this distribution of the icon and the sample.

## In-app browser samples

Every leg (the Android APK, and the Windows, macOS and Linux installers) bundles one
more model from the Khronos glTF Sample Assets
(<https://github.com/KhronosGroup/glTF-Sample-Assets>) as the in-app browser's
"Samples", with thumbnails rendered from them. Their credits live here and in NOTICE;
the browser itself shows none, since it browses whatever is on disk.

- **Cesium Man**: (c) 2017 Cesium, **CC BY 4.0**. (The Cesium logo on the model is a trademark of Cesium.)

One more bundled sample is our own:

- **Dexi** (`Dexi.glb`): the DisplayXR mascot, an original furry animated character (earlier sample name: Ollo; made in-house: our own concept images, a body mesh and textures generated from them, and our own rig, fur, morph-target face and five clips, Idle, Wave, Talk, Happy and Boop; no existing character or brand was used as a reference), (c) 2026 The DisplayXR Project and its contributors, licensed under the **Apache License 2.0** like the rest of this repository.

CC BY 4.0: <https://creativecommons.org/licenses/by/4.0/>. CC0 1.0: <https://creativecommons.org/publicdomain/zero/1.0/>.

Seven more samples are not in git: every build fetches them (sha256-verified) from this
repo's `sample-models-v1` release (`assets/remote_samples.json`,
`scripts/fetch_samples.cmake`) and every leg bundles them like the others.

- **Sentinel Robot** (`red_sentinel_robot.glb`): the red robot enemy of the Godot TPS demo (<https://github.com/godotengine/tps-demo/tree/master/enemies/red_robot>), (c) 2018 Juan Linietsky, Fernando Miguel Calabró, **CC BY 3.0** (<https://creativecommons.org/licenses/by/3.0/>). Repackaged as glTF for this viewer (glTF-Transform).
- **Bronze Horse** (`horse_head.glb`): "Horse Head" by Tina, from Poly Haven (<https://polyhaven.com/a/horse_head>), **CC0 1.0**. Repackaged for this viewer (glTF-Transform).
- **Roman Bust** (`marble_bust.glb`): "Marble Bust 01" by Rico Cilliers, from Poly Haven (<https://polyhaven.com/a/marble_bust_01>), **CC0 1.0**. Repackaged for this viewer (glTF-Transform).

- **Monster Hunter** (`monster_hunter_jagernaut.glb`, release assets `monster_hunter_jagernaut_v3.glb`, and `_v2` with smaller textures on Android: its emission removed, which washed the model out): source: converted from the Leia Viewer app's bundled samples; publication rights confirmed by the project owner in December 2026; author and licence text still to be recorded.
- **Sneaker** (`sneaker.glb`, release asset `sneaker_v2.glb`: turned 40° about the vertical and tipped 10° toward the viewer so it opens at a three-quarter view, toe to the right, a parent node only): source: converted from the Leia Viewer app's bundled samples; publication rights confirmed by the project owner in December 2026; author and licence text still to be recorded.
- **Jetpack Cat** (`jetpack_cat.glb`, release assets `jetpack_cat_v2.glb`, and `jetpack_cat.glb` with smaller textures on Android): source: converted from the Leia Viewer app's bundled samples; publication rights confirmed by the project owner in December 2026; author and licence text still to be recorded.
- **Sea Turtle** (`sea_turtle.glb`, release asset `sea_turtle_v2.glb`: turned 180° about the vertical so it opens facing the viewer, a parent node only): source: converted from the Leia Viewer app's bundled samples; publication rights confirmed by the project owner in December 2026; author and licence text still to be recorded.
- TODO (legal): record the author and licence of these four Leia Viewer samples.

## About-screen text

> Sample model and icon: "Battle Damaged Sci-fi Helmet - PBR" (DamagedHelmet), (c) 2018 ctxwing, CC BY 4.0; based on an earlier version (c) 2016 theblueturtle_, CC BY-NC 4.0. From the Khronos glTF Sample Assets.

# Model Viewer: credits

## App icon and bundled sample model

The Model Viewer icon shows a render of the bundled sample model, **"Battle Damaged Sci-fi Helmet - PBR"** (also known as *DamagedHelmet*),
from the Khronos glTF Sample Assets collection: <https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/DamagedHelmet>

- Rebuild and conversion to glTF: (c) 2018 ctxwing, licensed **CC BY 4.0** (<https://creativecommons.org/licenses/by/4.0/>).
- Earlier version of the model: (c) 2016 theblueturtle_, licensed **CC BY-NC 4.0** (<https://creativecommons.org/licenses/by-nc/4.0/>).
- TODO (legal): decide whether the NonCommercial term of the earlier version applies to this distribution of the icon and the sample.

## In-app browser samples

Every leg (the Android APK, and the Windows, macOS and Linux installers) bundles four
more models from the Khronos glTF Sample Assets
(<https://github.com/KhronosGroup/glTF-Sample-Assets>) as the in-app browser's
"Samples", with thumbnails rendered from them. Their credits live here and in NOTICE;
the browser itself shows none, since it browses whatever is on disk.

- **Fox**: model (c) PixelMannen, **CC0 1.0**; rigging and animation (c) 2014 tomkranis, **CC BY 4.0**; glTF conversion (c) 2017 AsoboStudio and scurest, **CC BY 4.0**.
- **Cesium Man**: (c) 2017 Cesium, **CC BY 4.0**. (The Cesium logo on the model is a trademark of Cesium.)
- **Box Animated**: (c) 2017 Cesium, **CC BY 4.0**.
- **Animated Morph Cube**: (c) 2017 Microsoft, **CC0 1.0**.

CC BY 4.0: <https://creativecommons.org/licenses/by/4.0/>. CC0 1.0: <https://creativecommons.org/publicdomain/zero/1.0/>.

Four more samples are not in git: every build fetches them (sha256-verified) from this
repo's `sample-models-v1` release (`assets/remote_samples.json`,
`scripts/fetch_samples.cmake`) and every leg bundles them like the others.

- **Monster Hunter** (`monster_hunter_jagernaut.glb`): source: converted from the Leia Viewer app's bundled samples; licence to be confirmed.
- **Tree Cascade** (`tree_cascade.glb`): source: converted from the Leia Viewer app's bundled samples; licence to be confirmed.
- **Jetpack Cat** (`jetpack_cat.glb`): source: converted from the Leia Viewer app's bundled samples; licence to be confirmed.
- **Sea Turtle** (`sea_turtle.glb`): source: converted from the Leia Viewer app's bundled samples; licence to be confirmed.
- TODO (legal): confirm the licence of each of these four before a release ships them.

## About-screen text

> Sample model and icon: "Battle Damaged Sci-fi Helmet - PBR" (DamagedHelmet), (c) 2018 ctxwing, CC BY 4.0; based on an earlier version (c) 2016 theblueturtle_, CC BY-NC 4.0. From the Khronos glTF Sample Assets.

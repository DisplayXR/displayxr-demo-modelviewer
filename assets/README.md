# Test assets

Animation/skinning test models, loaded via the CLI arg or drag-drop — **not**
bundled next to the desktop executable (the Android APK bundles copies of `CesiumMan.glb` and
`Ollo.glb` as in-app browser samples, `android/src/main/assets/`, and the desktop
builds copy those two next to the executable) (the shipped default is `windows/assets/sample.glb`
= DamagedHelmet). Run e.g.:

```
build\windows\model_viewer_handle_vk_win.exe assets\CesiumMan.glb
```

| File | Exercises | Source / license |
|---|---|---|
| `BoxAnimated.glb` | Node/TRS animation (Phase 1) | Khronos [glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) — © 2017 Cesium, CC BY 4.0 |
| `CesiumMan.glb` | Skinning + a walk clip (Phase 2) | Khronos [glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) — © 2017 Cesium, CC BY 4.0 |
| `Ollo.glb` | Skinning + morph-target face + 8 clips (Idle, Wave, Talk, Think, Happy, Surprise, Point, Dance); a browser sample on every leg | Original DisplayXR character, made in-house — © 2026 The DisplayXR Project and its contributors, Apache-2.0 (docs/CREDITS.md) |
| `AnimatedMorphCube.glb` | Morph targets + animated weights (Phase 3) | Khronos [glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) — © 2017 Microsoft, CC0 1.0 |
| `Fox.glb` | Multi-clip skinning — Survey/Walk/Run (Phase 4 clip cycling) | Khronos [glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) — model © PixelMannen, CC0 1.0; rigging and animation © 2014 tomkranis, CC BY 4.0; glTF conversion © 2017 AsoboStudio and scurest, CC BY 4.0 |

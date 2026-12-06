# In-app model browser (Android)

The Model Viewer's Android leg opens models from an in-app browser: a full-window
grid of the bundled samples, with "Other files..." for the system picker. It is the
media player's browser, trimmed.

## `displayxr::browser`: the shared part

The parts that are not about one kind of content (the item and provider types, the
library, the grid layout, touch scrolling with fling, the thumbnail slots) come from
displayxr-common's content browser, `displayxr::browser` (`common/browser/`, namespace
`dxr::browser`; see that repo's README, "Content browser"). It draws nothing:
`GridView` says which tiles are on screen and where, `ThumbnailFeeder` hands each
thumbnail to an upload callback, and this app paints with Dear ImGui into its own
Vulkan atlas. `android/src/main/cpp/CMakeLists.txt` pins displayxr-common, adds only
`common/browser/` (its own self-contained CMake) and links the target; its headers are
included as `"dxr_browser/<file>.h"`.

## `from_mediaplayer/`: verbatim copies, do not edit

Every file under `from_mediaplayer/` is a **byte-identical** copy of the file of the
same path under `src/` in
[`DisplayXR/displayxr-demo-mediaplayer`](https://github.com/DisplayXR/displayxr-demo-mediaplayer)
at commit **`d10a520fdd29da0523617bb85a73ae3e41b93e3b`** ("Release v1.27.1").

They stay byte-identical so they can later be pulled out into one shared component
that both apps use. Do not edit or reformat them (no `clang-format`). To change one,
change it in the player and copy it again. To check the copies:

```sh
cd displayxr-demo-mediaplayer
for f in $(cd <this dir>/from_mediaplayer && find . -type f); do
  git show d10a520:src/${f#./} | diff -q - <this dir>/from_mediaplayer/$f
done
```

| File | What it does |
|---|---|
| `browser/ThumbnailAtlas.{h,cpp}` | thumbnails in one Vulkan atlas, registered as ImGui textures |
| `ui/ImGuiLayer.{h,cpp}` | Dear ImGui rendered into an OpenXR HUD swapchain, touch through `PushPointer` |
| `ui/Icons.{h,cpp}`, `ui/UiText.{h,cpp}`, `ui/UiScale.h` | hand-drawn icons, text fitting, dp and UI scale |
| `ColorPolicy.h`, `Log.h` | swapchain format helpers, the log interface |

The Inter SemiBold UI font (OFL-1.1) is copied from the player's
`third_party/fonts/inter/` to `android/third_party/fonts/inter/` and compiled in as
`ui_font.h` by `android/src/main/cpp/CMakeLists.txt`, as the player's
`cmake/UiFont.cmake` does.

## `shim/`: what the copies include that is not copied

| Shim | Stands in for | Why |
|---|---|---|
| `shim/ui/TransportUI.h` + `shim/transport_ui_shim.cpp` | the player's `src/ui/TransportUI.{h,cpp}` | `ImGuiLayer.cpp` and `Icons.cpp` use its style and type scale only; the bodies are the player's |
| `shim/log_android.cpp` | the player's Android log implementation | `mp::Log` to logcat |

## The model viewer's own files

- `sample_provider.{h,cpp}`: the one source, "Samples", a `dxr::browser::ContentProvider` over the
  models in the APK's assets and their committed thumbnails (`assets/thumbs/*.png`,
  512 px, rendered headless in Blender by `scripts/sample_thumbs/`).
- `model_browser.{h,cpp}`: the grid view, a trimmed copy of the player's touch
  `MediaBrowser`: top bar with Back, the source name and "Other files...", the grid
  (a `dxr::browser::GridView` fed by a `ThumbnailFeeder`), and a footer with the
  models' licences. The one source is the library's default source, named "Samples"
  and kept in the provider's order; which files open (`.glb`, `.gltf`) is its
  `Library::SetSupported` callback.
- `browser_hud.{h,cpp}`: the HUD swapchain and layer, its command buffers, the JNI
  facing calls, and the flat-mode borrow while the browser shows.

Left for later: user folders, thumbnails captured when a model is opened, recents,
and staging multi-file `.gltf` models.

# In-app model browser (every leg)

The Model Viewer opens models from an in-app browser: a full-window grid, with
"Other files..." for the system picker. It is the media player's browser, trimmed,
and one copy of it serves all four legs:

| Leg | Look | Sources | Open (Ctrl+O / Load) |
|---|---|---|---|
| Android | touch (`Look::Touch`) | Samples (APK assets) | always the browser |
| Windows, macOS, Linux | mouse and keyboard (`Look::Desktop`) | Samples (beside the executable), Recent, the user's folders | the browser when **standalone**; under a workspace controller, the workspace's file dialog (`XR_DXR_workspace_file_dialog`) as before |

While it shows, the page is a full-window `XR_DXR` window-space layer over the model
(the last layer at `xrEndFrame`), the panel is asked for its 2D mode, and its previous
mode is handed back on close (Back, Esc, or a pick). It never turns the panel off.

**The 3D grid.** When the panel has a 3D mode, a "2D | 3D" switch sits in the top bar,
left of "Other files...". On 3D the panel is asked for its 3D mode instead, and the tiles
show their thumbnails as view pairs: the leg hands its projection image to the browser
(`mvbrowser::render_grid_3d`) instead of rendering the model, and `grid_3d_renderer.cpp`
draws every tile there, the pair's left view into the first view and its right view into
the others, the tile's border faded to the page colour so its edge sits on the display
plane. The page above stays flat (bars, captions, badges, highlights) and is see-through
over the grid. Back, Esc or a pick hand back the mode in force before the browser opened.
The switch is remembered between openings and launches, in `browser_view.txt` (the app's
data directory on Android, the state directory below on desktop; `dxr::browser::ViewPrefs`
text, `grid3d=on`), so a settings page can read and write the same value; a fresh install
starts in 2D. Each leg lays the page out (`mvbrowser::render`) before rendering the
projection, so a scrolling tile is never a frame behind its caption.

The samples' thumbnails are view pairs, `thumbs/<stem>_2x1.png` (two 512 px views side by
side), rendered by the viewer itself with `scripts/sample_thumbs/` (its 3D mode's two
views, default lighting and backdrop wall); the 2D page
shows the left view. A single-view thumbnail (a user model's, later) shows flat in 3D.
`DXR_MODELVIEWER_BROWSER=0` turns it off on desktop (Open is then the system dialog);
`=open` shows it at start.

The bundled samples' licences are in `docs/CREDITS.md` and `NOTICE`, not on the page:
the browser shows whatever is on disk.

**Samples too large for git.** `assets/remote_samples.json` lists models (file, url, sha256,
size) published as assets of this repo's `sample-models-v1` GitHub release, a pre-release
that is never Latest and never matches the `v*` app-release tags. `scripts/fetch_samples.cmake`
is the one fetcher: it downloads them into the gitignored `.sample-cache/` (or
`$DXR_MV_SAMPLE_CACHE`), verifies each sha256, fails the build on a mismatch, and keeps a
verified copy, so a warm cache builds offline. The desktop CMake configure runs it (then
`mv_copy_browser_samples` copies them next to the executable), Gradle's `fetchSampleModels`
runs it before every Android build (the cache is an extra assets folder), the macOS `.pkg`
and Linux `.deb` scripts run it before staging, and every CI workflow restores the cache with
`actions/cache` keyed on the manifest's hash first. By hand: `cmake -P scripts/fetch_samples.cmake`.
Offline with a cold cache: drop verified copies into the cache folder. To change a model,
upload it to a NEW `sample-models-vN` release (never replace an asset in place) and update
the manifest. Not Git LFS: the org's LFS budget is a $0 hard stop.

## `displayxr::browser`: the shared part

The parts that are not about one kind of content (the item and provider types, the
library, the grid layout, touch scrolling with fling, the thumbnail slots) come from
displayxr-common's content browser, `displayxr::browser` (`common/browser/`, namespace
`dxr::browser`; see that repo's README, "Content browser"). It draws nothing:
`GridView` says which tiles are on screen and where, `ThumbnailFeeder` hands each
thumbnail to an upload callback, and this app paints with Dear ImGui into its own
Vulkan atlas. `common/CMakeLists.txt` (desktop) and `android/src/main/cpp/CMakeLists.txt`
pin displayxr-common (v2.39.0 or later: `grid_3d.h`, `ViewPrefs::grid3D`) and link `displayxr::browser`; its headers are included as
`"dxr_browser/<file>.h"`.

`browser.cmake` (included by `model_common/CMakeLists.txt`, which builds the
`model_browser` static library for the desktop legs, and by the Android CMake) fetches
Dear ImGui v1.91.5, compiles in the UI font, lists the sources, and gives
`mv_copy_browser_samples(<target>)`, which copies the extra samples and `thumbs/` next to
a desktop executable.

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
| `ui/ImGuiLayer.{h,cpp}` | Dear ImGui rendered into an OpenXR HUD swapchain, touch through `PushPointer`; desktop feeds ImGui's mouse and keys directly |
| `ui/Icons.{h,cpp}`, `ui/UiText.{h,cpp}`, `ui/UiScale.h` | hand-drawn icons, text fitting, dp and UI scale |
| `ColorPolicy.h`, `Log.h` | swapchain format helpers, the log interface |

The Inter SemiBold UI font (OFL-1.1) is copied from the player's
`third_party/fonts/inter/` to `third_party/fonts/inter/` here and compiled in as
`ui_font.h` by `browser.cmake`, as the player's `cmake/UiFont.cmake` does.

## `shim/`: what the copies include that is not copied

| Shim | Stands in for | Why |
|---|---|---|
| `shim/ui/TransportUI.h` + `shim/transport_ui_shim.cpp` | the player's `src/ui/TransportUI.{h,cpp}` | `ImGuiLayer.cpp` and `Icons.cpp` use its style and type scale only; the bodies are the player's |
| `android/src/main/cpp/browser/log_android.cpp` | the player's Android log implementation | `mp::Log` to logcat |
| `log_desktop.cpp` | the player's desktop log implementation | `mp::Log` to the app's log (Windows) or stdout (macOS, Linux) |

## The model viewer's own files

- `sample_models.h`: the bundled samples, in order, with their captions (Android's
  double-tap cycle uses the same list).
- `model_provider.{h,cpp}`: a `dxr::browser::ContentProvider` over a catalog of models,
  read through a `ModelIo` (Android: `AssetModelIo` in
  `android/src/main/cpp/browser/asset_model_io.{h,cpp}`; desktop: `FileModelIo`). It
  reads each glTF's header for the animated badge, on a worker thread on desktop.
- `desktop_places.{h,cpp}`: the desktop sources: Samples (beside the executable, with
  `thumbs/<stem>_2x1.png`), Recent (the last 24 opened files) and up to 16 user folders
  (scanned to depth 4), kept in `browser.txt` in the per-user state directory
  (`%APPDATA%\DisplayXR\ModelViewer`, `~/Library/Application Support/DisplayXR/ModelViewer`,
  `$XDG_CONFIG_HOME/displayxr/modelviewer`). `ThumbnailCachePath()` is the hook for
  thumbnails captured when a model is opened (not built yet); a `<hash>_2x1.png` there is
  taken first, as a view pair.
- `model_browser.{h,cpp}`: the view. Touch is a trimmed copy of the player's
  `MediaBrowser`; desktop of its `MediaBrowserDesktop` (header with Back and
  "Other files...", a sidebar of places with "Add folder...", tiles with captions, hover
  and press, wheel, click, Esc, PageUp/PageDown/Home/End).
- `browser_hud.{h,cpp}`: the HUD swapchain and layer, its command buffers, the
  thread-safe input queue, the platform-facing calls, the mode borrow (2D, or 3D with the
  grid switch on) and the remembered switch.
- `grid_3d_renderer.{h,cpp}` with `../shaders/grid_3d.{vert,frag}`: the 3D grid's
  projection pass (the media player's `StereoGridRenderer`, on `dxr::browser::Grid3DFrame`).

Each leg's `main` wires the Open path, routes its window's mouse and keys to the browser
while it shows, runs "Other files..." / "Add folder..." with its own dialogs, and records
opened files in Recent.

Left for later: thumbnails captured when a model is opened, and staging multi-file
`.gltf` models.

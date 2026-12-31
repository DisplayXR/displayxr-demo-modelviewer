# In-app model browser (every leg)

The Model Viewer opens models from an in-app browser: a full-window grid, with
"Other files..." for the system picker. It is the media player's browser, trimmed,
and one copy of it serves all four legs:

| Leg | Look | Sources | Open (Ctrl+O / Load) |
|---|---|---|---|
| Android | touch (`Look::Touch`) | Samples (APK assets), Recent, the user's folders (a sheet under the title) | always the browser |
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
shows the left view. A single-view thumbnail shows flat in 3D.

A user's model gets the same kind of view pair the first time it opens
(`model_thumbnail.{h,cpp}`, `ThumbnailOnOpen`): once it has loaded and settled (30 frames
and a second), one offscreen pair of its OPENING view is rendered from a fixed, centred
nominal viewer (the samples' rig: 0.5 m, 60 mm between the views, `ThumbnailShot`), at the
opening pose of its first animation, on the normal opaque backdrop, without UI; cropped
around the model like the samples, graded like them, and written off the render thread
as `<key>_2x1.png` in the thumbnail cache (`thumbnail_cache.{h,cpp}`). The key is
`ThumbnailKey(path_or_uri, size, mtime)`, one function for the writer and every reader,
so a replaced file gets a new picture. Written to a temp name and renamed; the cache keeps
500 files (oldest removed). A missing or failed picture is the plain icon, never an error,
and a failed key is not tried again in that run. A file closed or changed before it
settles gets none; bundled samples keep their committed ones. The Library shows the new
picture at once if it is open, else the next time it shows. Off with
`DXR_MODELVIEWER_THUMBS=0` (Android: `setprop debug.dxr.mv.thumbs 0`), and in
deterministic runs. The capture is a free function of the renderer
(`RenderThumbnailPair`), so it can render a model that is not on screen.

While the Library is shown, the user's models in the source on show that have no picture
get one without being opened (`thumbnail_backfill.{h,cpp}`, `ThumbnailBackfill`): one at a
time, the tiles on screen first, through the same loader worker and the same capture into
a renderer of its own, so it is the same picture under the same key. The model is freed
right after. It does nothing while a model loads or is shown without the Library, stops at
once when the user opens something or leaves the Library, and holds off while the user
scrolls or points in it; the upload is spread over frames, the capture comes a frame after
the upload's last step, and two models are a few frames apart. Files over 150 MB (Android: 60 MB),
or whose decoded textures would pass 512 MB (Android: 256 MB), keep the plain icon. Before
a model is tried, `<key>.trying` is written next to the pictures, and removed once its
picture is captured: a file that fails, or that the app dies on, is tried once and not
again until it changes. Android copies a folder document to a temporary folder of its own
for the try (not among Recent's copies) and deletes it after; it skips documents of other
providers (they may be in the cloud), virtual documents, and low battery or power saving.
Off with the thumbnails on first open, and in deterministic runs. The pure part (limits,
marker, which candidates) is `thumbnail_backfill_pick.{h,cpp}`, unit-tested.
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
An entry's optional `android` block names a smaller file for the Android app (Monster Hunter
needs about 690 MB of texture memory at full size); that set lives in `.sample-cache/android/`
(`cmake -DVARIANT=android -P scripts/fetch_samples.cmake`).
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
`model_browser` static library for the desktop legs, and by the Android CMake) lists the
sources and gives `mv_copy_browser_samples(<target>)`, which copies the extra samples and
`thumbs/` next to a desktop executable. Dear ImGui, the HUD layer, the icons, the text
helpers and the UI font come from displayxr-common's viewer control kit,
`displayxr::ui` (`common/ui/`, namespace `dxr::ui`), which every leg links.

## The viewer chrome (`displayxr::ui`)

While the page is hidden, the same HUD layer carries the viewer's own controls, drawn by
the kit's `dxr::ui::Chrome` from controls passed as data (`browser_hud.cpp`,
`ViewerFrame`):

- **Top bar:** Back to Library (when the Library is available), the model's name, Open,
  Help, More.
- **Dock:** 2D | 3D, play / pause and the clip picker (animated models; its first entry,
  Auto, plays the clips in random order), auto-rotate, reset, lighting.
- **More:** see-through (desktop), the 3D settings (3D depth, the share of the model in
  front of the screen, whether it keeps that while turning, "Restore 3D defaults";
  `common/depth_settings.h`, `depth_settings_hud.h`), lighting, exposure, tone curve,
  render quality (a stepper, where the leg fills `ViewerState::quality`: Android), info,
  the shortcuts. The 3D settings hold for every model, are remembered in `depth.txt`
  beside `browser_view.txt`, and a model that opens with changed ones says so in a chip.
- **Sheets:** More, the clip list and the shortcuts (Gestures on touch); bottom sheets on
  a narrow touch window.

It lays out by window size class (Compact under 600 dp, Medium, Expanded from 1024 dp;
one merged bottom bar under 480 dp tall): labels drop first, then the lowest-priority
controls fold into More. In 3D it fades after 4 s without input and comes back on any;
in 2D it stays. It is an overlay: the model is framed on the whole window
(`common/model_safe_area.h`), and the bars' backing is thinner than the kit's
(`kChromeGlassAlpha`) so the model reads through. In see-through mode there is no chrome at all, only the model.

Each leg describes its state every frame (`mvbrowser::ViewerState`) and services what was
pressed (`ViewerPress`): the 2D | 3D switch raises the same request as the leg's mode
keys, so the `dxr::ModeSwitch` glide runs. A press that starts on the chrome
(`mvbrowser::chrome_hit`) belongs to it and never orbits the model. The Library is the
home screen: a standalone launch that names no model opens on it, with the sample loaded
behind it (`DXR_MODELVIEWER_BROWSER=model`, Android `debug.dxr.mv.browser=model`, skips
it). `DXR_MODELVIEWER_CHROME=pin|hide|help|more` (desktop) keeps the chrome up, hides it,
or opens a sheet, for captures.

## `from_mediaplayer/`: verbatim copies, do not edit

Every file under `from_mediaplayer/` is a **byte-identical** copy of the file of the
same path under `src/` in
[`DisplayXR/displayxr-demo-mediaplayer`](https://github.com/DisplayXR/displayxr-demo-mediaplayer)
at commit **`d10a520fdd29da0523617bb85a73ae3e41b93e3b`** ("Release v1.27.1").
Do not edit or reformat them (no `clang-format`); to change one, change it in the player
and copy it again. The player's `ui/` copies and their shims are gone: the kit replaced
them.

| File | What it does |
|---|---|
| `browser/ThumbnailAtlas.{h,cpp}` | thumbnails in one Vulkan atlas, registered as ImGui textures |
| `ColorPolicy.h`, `Log.h` | swapchain format helpers, the log interface |

`android/src/main/cpp/browser/log_android.cpp` and `log_desktop.cpp` implement `mp::Log`
(logcat; the app's log or stdout).

## The model viewer's own files

- `sample_models.h`: the bundled samples, in order, with their captions (Android's
  double-tap cycle uses the same list).
- `model_provider.{h,cpp}`: a `dxr::browser::ContentProvider` over a catalog of models,
  read through a `ModelIo` (Android: `AndroidModelIo` in
  `android/src/main/cpp/browser/android_places.{h,cpp}`, over `AssetModelIo` and the
  cache's copies; desktop: `FileModelIo`). It reads each glTF's header for the animated
  badge, on a worker thread.
- Android's places: `android/src/main/cpp/browser/android_places.{h,cpp}` lists Samples,
  Recent and the user's folders from a JSON snapshot the activity hands over;
  `LibraryStore.kt` keeps the folders ("Add folder...": Storage Access Framework trees,
  read permission persisted, 16 at most, rescanned on a worker thread each time the
  Library opens, 4 levels and 1000 models deep like the desktop; one that cannot be read
  shows as unavailable and can be removed) and Recent (24, newest first, from the folders
  and "Other files...") in `filesDir/library.json`. Opening a user's model copies it (and
  a `.gltf`'s own files) into `cacheDir/library/<id>/` and opens the copy; the copies stay
  under 2 GB and never leave less than 1 GB free (`PlanCopyEviction`, oldest first, never
  the open model's). A model whose copy was removed is copied again when it is opened, if
  it can still be read; otherwise it leaves Recent. Its thumbnail key is the document's
  uri, size and modified time.
- `desktop_places.{h,cpp}`: the desktop sources: Samples (beside the executable, with
  `thumbs/<stem>_2x1.png`), Recent (the last 24 opened files) and up to 16 user folders
  (scanned to depth 4), kept in `browser.txt` in the per-user state directory
  (`%APPDATA%\DisplayXR\ModelViewer`, `~/Library/Application Support/DisplayXR/ModelViewer`,
  `$XDG_CONFIG_HOME/displayxr/modelviewer`). `ThumbnailCachePath()` names a model's
  thumbnail in `<state dir>/thumbs` (`ThumbnailKey`); it is shown, as a view pair, when it
  exists.
- `library_cache.{h,cpp}` (namespace `dxr::library`, byte for byte the same files as the
  Gaussian Splat viewer's): `ThumbnailKey`,
  the 500-file limit (`TrimThumbnailCache`), `SanitizeDisplayName`, and which of Android's
  copies of opened documents go when space is short (`PlanCopyEviction`).
  `thumbnail_cache.{h,cpp}`: a local file's key and cache file, and the writer thread.
  `thumbnail_shot.{h,cpp}`: the capture's fixed rig, crop and resample (no Vulkan).
  `model_thumbnail.{h,cpp}`: the capture through the renderer, and `ThumbnailOnOpen`. All
  unit-tested in `tests/thumbnail_tests.cpp`.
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


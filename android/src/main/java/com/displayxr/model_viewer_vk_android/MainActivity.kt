// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Thin NativeActivity wrapper for the vendor-neutral model viewer. Three jobs:
//   1. Push the authoritative 4-way display rotation to native on launch and on
//      every rotation (incl. 180° flips, via a DisplayListener) — the renderer
//      can't derive true rotation from its own surface, and
//      Configuration.orientation only distinguishes portrait/landscape.
//   2. Forward touch from the runtime's MonadoView overlay (which covers our
//      window and is the only view that receives touch) to native via
//      dispatchTouchEvent (runtime#499) — a NativeActivity's native input queue
//      is NOT fed by dispatchTouchEvent.
//   3. Wake the DisplayXR runtime out of Android's "stopped" state before
//      xrCreateInstance and, if it can't be reached, prompt the user.
//   4. The Library's places (LibraryStore.kt): the user's folders ("Add folder...",
//      Storage Access Framework trees), rescanned each time the Library opens, Recent, and
//      the copies of the documents it opens (including "Other files...").
//
// Vendor-neutral + out-of-process (ADR-025): no CNSDK, no CAMERA — the OOP
// runtime service owns eye tracking. Binds to whichever runtime flavor is
// installed (out_of_process preferred, in_process dev fallback).

package com.displayxr.model_viewer_vk_android

import android.app.AlertDialog
import android.app.NativeActivity
import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.hardware.display.DisplayManager
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.GestureDetector
import android.view.MotionEvent
import android.view.WindowInsets
import android.widget.Toast

class MainActivity : NativeActivity() {

    companion object {
        // Polls (250 ms each) a model must be on screen before the gesture hint shows.
        private const val CONTROLS_HINT_POLLS = 6

        // Load the native lib into the JVM so the external JNI functions below
        // resolve (NativeActivity also dlopens it for android_main; this load
        // is what binds the Java_… symbols).
        init {
            System.loadLibrary("model_viewer_vk_android")
        }

        // Runtime flavors, in discovery preference order. ADR-025: the
        // out-of-process runtime is production; in_process is dev-only.
        private val RUNTIME_PACKAGES = arrayOf(
            "org.freedesktop.monado.openxr_runtime.out_of_process",
            "org.freedesktop.monado.openxr_runtime.in_process",
        )

        private const val REQUEST_PICK_MODEL = 1001
        private const val REQUEST_ADD_FOLDER = 1002
    }

    // Implemented in main.cpp. rotation = Surface.ROTATION_0/90/180/270 → 0/1/2/3.
    private external fun nativeSetRotation(rotation: Int)

    // True once xrCreateInstance failed with RUNTIME_UNAVAILABLE.
    private external fun nativeRuntimeUnavailable(): Boolean

    // True once the OpenXR instance is up (runtime reached).
    private external fun nativeXrReady(): Boolean

    // True once native bring-up succeeded and the Library was shown or skipped.
    private external fun nativeBringUpDone(): Boolean

    // Touch bridge: single-finger drag = orbit; two-finger pinch = zoom
    // (handled native-side). The MonadoView overlay forwards events here.
    private external fun nativeOnTouch(
        action: Int, count: Int, x0: Float, y0: Float, x1: Float, y1: Float,
    )

    // Double-tap resets the viewpoint to the initial framing (instant; no
    // model reload — model switching moves to the planned button UI).
    private external fun nativeResetView()

    // Polled: true once when the chrome's Open (or Back with no Library) was tapped → launch the
    // SAF document picker (native code can't start an Intent itself).
    private external fun nativeConsumeOpenRequest(): Boolean

    // Hand a picked model (already copied into app-private storage) to native.
    private external fun nativeOpenModelPath(path: String)

    // ── The Library's places (LibraryStore.kt, android_places.h) ────────────
    // Strings that carry file names go as UTF-8 bytes (JNI's own string encoding differs).
    // A user's document, copied into the cache: the copy's path, and the document's uri,
    // size and modified time (ms), which key its thumbnail.
    private external fun nativeOpenModelDocument(path: ByteArray, uri: ByteArray, size: Long, mtimeMs: Long)

    // The places, as JSON (android_places.h).
    private external fun nativeSetLibrary(json: ByteArray)

    // Polled: a Library pick that is the user's (a document uri or its copy's path), once.
    private external fun nativeConsumeDocumentRequest(): ByteArray?

    // Polled: "Add folder..." was tapped, once.
    private external fun nativeConsumeAddFolder(): Boolean

    // Polled: the index of a folder whose cross was tapped, once; -1 = none.
    private external fun nativeConsumeRemoveFolder(): Int

    // After "Add folder...": show that folder once it is listed.
    private external fun nativeShowFolder(index: Int)

    // SanitizeDisplayName (library_cache.h).
    private external fun nativeSanitizeDisplayName(name: ByteArray): ByteArray

    // PlanCopyEviction (library_cache.h): which copies' folders to remove.
    private external fun nativePlanCopyEviction(
        paths: Array<String>, bytes: LongArray, lastUsed: LongArray, incoming: Long, free: Long, keep: String,
    ): IntArray

    private val library by lazy {
        LibraryStore(this) { name ->
            try {
                String(nativeSanitizeDisplayName(name.toByteArray(Charsets.UTF_8)), Charsets.UTF_8)
            } catch (_: Throwable) {
                "model"
            }
        }.also { store ->
            store.planEviction = { paths, bytes, used, incoming, free, keep ->
                nativePlanCopyEviction(paths, bytes, used, incoming, free, keep)
            }
        }
    }

    // One worker for the Library's scans, copies and state: in order, never the UI thread.
    private val libraryWorker = java.util.concurrent.Executors.newSingleThreadExecutor()
    // The copies the Library's pictures need (thumbnail_backfill.h), on a thread of their own
    // so a pick never waits behind one.
    private val thumbnailWorker = java.util.concurrent.Executors.newSingleThreadExecutor()
    private var thumbnailCopying = false  // UI thread
    private var powerCheckedAt = 0L
    private var thumbnailsPaused = false

    // The Library's pictures without opening: a document to copy for it (thumbnail_source in
    // main.cpp), whether that is still wanted, the copy, and the power state.
    private external fun nativeConsumeThumbnailSource(): ByteArray?
    private external fun nativeThumbnailSourceWanted(id: Long): Boolean
    private external fun nativeThumbnailSourceDone(id: Long, path: ByteArray?, status: Int): Boolean
    private external fun nativeSetThumbnailsPaused(paused: Boolean)
    private var libraryShown = false

    // ── In-app model browser (native, browser/browser_hud.h) ────────────────
    // True while the browser (the Library page) shows: touches go to it, not to the orbit.
    private external fun nativeBrowserShowing(): Boolean

    // One touch for the HUD (the Library page or the viewer chrome), in window fractions.
    private external fun nativeBrowserTouch(action: Int, fx: Float, fy: Float)

    // Back: true if it closed a chrome sheet or the Library.
    private external fun nativeBrowserBack(): Boolean

    // ── The viewer chrome (displayxr::ui, drawn natively in the HUD layer) ──
    // Does a press at window fraction (fx, fy) land on the chrome? Then the whole
    // gesture goes to nativeBrowserTouch, not the orbit.
    private external fun nativeChromeHit(fx: Float, fy: Float): Boolean

    // The system bars' and the cutout's insets, as window fractions (l, t, r, b).
    private external fun nativeSetInsets(l: Float, t: Float, r: Float, b: Float)

    // First installed runtime package, preferring out_of_process. Null if none.
    private val installedRuntime: String? by lazy {
        RUNTIME_PACKAGES.firstOrNull {
            try {
                packageManager.getLaunchIntentForPackage(it) != null ||
                    packageManager.getPackageInfo(it, 0) != null
            } catch (_: Throwable) {
                false
            }
        }
    }

    private val gestureDetector by lazy {
        GestureDetector(
            this,
            object : GestureDetector.SimpleOnGestureListener() {
                override fun onDoubleTap(e: MotionEvent): Boolean {
                    try {
                        nativeResetView()
                    } catch (_: Throwable) {
                    }
                    return true
                }

            },
        )
    }

    override fun dispatchTouchEvent(event: MotionEvent): Boolean {
        if (routeTouchToHud(event)) return true
        gestureDetector.onTouchEvent(event) // double-tap → re-frame
        val n = event.pointerCount
        val x1 = if (n > 1) event.getX(1) else 0f
        val y1 = if (n > 1) event.getY(1) else 0f
        try {
            nativeOnTouch(event.actionMasked, n, event.getX(0), event.getY(0), x1, y1)
        } catch (_: Throwable) {
            // Native lib not bound yet — ignore until it is.
        }
        return super.dispatchTouchEvent(event)
    }

    // While the Library shows, every touch is its own (one finger, the first): no orbit.
    // Otherwise a press that starts on the viewer chrome (its bars, or anywhere while a
    // sheet is open) is the chrome's, to its release. Coordinates are fractions of the
    // WINDOW (decorView), as in the media player, so they map 1:1 onto the full-window
    // HUD layer.
    private var hudTouchActive = false

    private fun routeTouchToHud(event: MotionEvent): Boolean {
        val showing = try { nativeBrowserShowing() } catch (_: Throwable) { false }
        val decor = window?.decorView
        val w = (decor?.width ?: 0).takeIf { it > 0 } ?: resources.displayMetrics.widthPixels
        val h = (decor?.height ?: 0).takeIf { it > 0 } ?: resources.displayMetrics.heightPixels
        val action = when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> 0
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> 1
            MotionEvent.ACTION_MOVE -> 2
            else -> -1 // a second finger: ignored
        }
        // A press that began on the HUD is finished on it, even if it closed meanwhile.
        if (action == 0) {
            val fx = event.getX(0) / w.toFloat()
            val fy = event.getY(0) / h.toFloat()
            val onChrome = !showing && try { nativeChromeHit(fx, fy) } catch (_: Throwable) { false }
            if (!showing && !onChrome) return false
            hudTouchActive = true
        }
        if (!hudTouchActive) return showing && action != 0
        if (action < 0) return true
        if (action == 1) hudTouchActive = false
        try {
            nativeBrowserTouch(action, event.getX(0) / w.toFloat(), event.getY(0) / h.toFloat())
        } catch (_: Throwable) {
        }
        return true
    }

    // Back closes an open chrome sheet, then the Library; otherwise the default behaviour.
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        val handled = try { nativeBrowserBack() } catch (_: Throwable) { false }
        @Suppress("DEPRECATION")
        if (!handled) super.onBackPressed()
    }

    // Watch native bring-up just until it resolves: if the runtime can't be
    // reached, prompt to launch DisplayXR; if it comes up, stop. Bounded poll.
    private fun watchForRuntimeUnavailable() {
        val handler = Handler(Looper.getMainLooper())
        handler.postDelayed(
            object : Runnable {
                var tries = 0
                override fun run() {
                    if (isFinishing) return
                    val unavailable = try { nativeRuntimeUnavailable() } catch (_: Throwable) { false }
                    if (unavailable) {
                        showRuntimeMissingDialog()
                        return
                    }
                    val ready = try { nativeXrReady() } catch (_: Throwable) { false }
                    if (ready) return
                    if (tries++ < 15) handler.postDelayed(this, 1000)
                }
            },
            2000,
        )
    }

    private fun showRuntimeMissingDialog() {
        try {
            AlertDialog.Builder(this)
                .setTitle("DisplayXR not running")
                .setMessage(
                    "Couldn't reach the DisplayXR runtime.\n\n" +
                        "Open the DisplayXR app once (it shows the logo), then reopen this app.",
                )
                .setCancelable(false)
                .setPositiveButton("Open DisplayXR") { _, _ ->
                    installedRuntime?.let { pkg ->
                        packageManager.getLaunchIntentForPackage(pkg)?.let { startActivity(it) }
                    }
                    finish()
                }
                .setNegativeButton("Close") { _, _ -> finish() }
                .show()
        } catch (_: Throwable) {
        }
    }

    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayChanged(displayId: Int) = pushRotation()
        override fun onDisplayAdded(displayId: Int) {}
        override fun onDisplayRemoved(displayId: Int) {}
    }

    private fun pushRotation() {
        @Suppress("DEPRECATION")
        val rotation = windowManager.defaultDisplay.rotation // Surface.ROTATION_*
        try {
            nativeSetRotation(rotation)
        } catch (_: Throwable) {
            // Native lib not bound yet — a later display/config change retries.
        }
    }

    // The runtime wake used to live here, as a private wakeRuntime() using
    // startService with a silent catch. It never worked: startService is refused
    // from a background context by Android 8+ limits, and on OEM builds that block
    // "related start" of another package's components no service API can work at
    // all. The exception was swallowed, so it looked like it did. All five demos
    // shipped that same code.
    //
    // It is now the displayxr_client library, which ships with the runtime and
    // starts the runtime's no-display WakeActivity -- the one gesture those OEM
    // policies permit. The library registers itself through androidx.startup, so
    // there is deliberately NOTHING to call from here: adding a call site back is
    // how the five copies happened. See runtime#1453 / #1454.

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        pushRotation()
        (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager)
            .registerDisplayListener(displayListener, null)
        watchForRuntimeUnavailable()
        watchForOpenRequest()
        libraryWorker.execute {
            library.load()
            library.clearThumbnailSource()  // a picture's copy left by the last run
            pushLibrary(library.snapshot())
        }
        watchInsets()
    }

    // The system bars and the display cutout: the chrome keeps its controls inside them
    // (window fractions, so they map onto the HUD at any size).
    private fun watchInsets() {
        val decor = window?.decorView ?: return
        decor.setOnApplyWindowInsetsListener { v, insets ->
            val w = v.width.toFloat()
            val h = v.height.toFloat()
            if (w > 0f && h > 0f) {
                val l: Int; val t: Int; val r: Int; val b: Int
                if (android.os.Build.VERSION.SDK_INT >= 30) {
                    val i = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                    l = i.left; t = i.top; r = i.right; b = i.bottom
                } else {
                    @Suppress("DEPRECATION")
                    run {
                        l = insets.systemWindowInsetLeft; t = insets.systemWindowInsetTop
                        r = insets.systemWindowInsetRight; b = insets.systemWindowInsetBottom
                    }
                }
                try { nativeSetInsets(l / w, t / h, r / w, b / h) } catch (_: Throwable) {}
            }
            v.onApplyWindowInsets(insets)
        }
        decor.requestApplyInsets()
    }

    // ── Open-model flow (the chrome's Open → SAF picker → native load) ──────
    // Native can't start an Intent, so a light poll consumes its open request
    // (same polling pattern as watchForRuntimeUnavailable).
    private fun watchForOpenRequest() {
        val handler = Handler(Looper.getMainLooper())
        handler.postDelayed(
            object : Runnable {
                override fun run() {
                    if (isFinishing) return
                    val requested = try { nativeConsumeOpenRequest() } catch (_: Throwable) { false }
                    if (requested) launchModelPicker()
                    pollLibrary()
                    handler.postDelayed(this, 250)
                }
            },
            2000,
        )
    }

    // The Library's requests: a rescan each time it opens, "Add folder...", a folder's cross,
    // and a pick of the user's own model (copied, then opened).
    private fun pollLibrary() {
        val showing = try { nativeBrowserShowing() } catch (_: Throwable) { false }
        if (showing && !libraryShown) rescanLibrary()
        libraryShown = showing
        noteViewerForControlsHint(showing)
        val add = try { nativeConsumeAddFolder() } catch (_: Throwable) { false }
        if (add) launchFolderPicker()
        val remove = try { nativeConsumeRemoveFolder() } catch (_: Throwable) { -1 }
        if (remove >= 0) {
            libraryWorker.execute {
                library.removeFolder(remove)
                pushLibrary(library.snapshot())
            }
        }
        val doc = try { nativeConsumeDocumentRequest() } catch (_: Throwable) { null }
        if (doc != null) openLibraryDocument(String(doc, Charsets.UTF_8))
        pushPowerState()
        if (!thumbnailCopying) {
            val req = try { nativeConsumeThumbnailSource() } catch (_: Throwable) { null }
            if (req != null) copyForThumbnail(String(req, Charsets.UTF_8))
        }
    }

    // A document the Library wants for its picture: "<id>\n<uri>". Copied off the UI thread,
    // and only while it is still wanted.
    private fun copyForThumbnail(req: String) {
        val id = req.substringBefore('\n').toLongOrNull() ?: return
        val uri = req.substringAfter('\n', "")
        thumbnailCopying = true
        thumbnailWorker.execute {
            val wanted = { try { nativeThumbnailSourceWanted(id) } catch (_: Throwable) { false } }
            val (file, status) = try {
                library.copyForThumbnail(uri, wanted)
            } catch (t: Throwable) {
                android.util.Log.w("model_viewer", "library: copy for a picture failed", t)
                Pair(null, LibraryStore.THUMB_UNREADABLE)
            }
            val taken = try {
                nativeThumbnailSourceDone(id, file?.path?.toByteArray(Charsets.UTF_8), status)
            } catch (_: Throwable) {
                false
            }
            if (!taken) library.clearThumbnailSource()
            runOnUiThread { thumbnailCopying = false }
        }
    }

    // Low battery (and not charging) or power saving: the Library makes no pictures. Checked
    // every few seconds.
    private fun pushPowerState() {
        val now = android.os.SystemClock.uptimeMillis()
        if (now - powerCheckedAt < 5000) return
        powerCheckedAt = now
        val paused = try {
            val bm = getSystemService(Context.BATTERY_SERVICE) as android.os.BatteryManager
            val pm = getSystemService(Context.POWER_SERVICE) as android.os.PowerManager
            val level = bm.getIntProperty(android.os.BatteryManager.BATTERY_PROPERTY_CAPACITY)
            pm.isPowerSaveMode || (!bm.isCharging && level in 0..19)
        } catch (_: Throwable) {
            false
        }
        if (paused == thumbnailsPaused) return
        thumbnailsPaused = paused
        try { nativeSetThumbnailsPaused(paused) } catch (_: Throwable) {}
    }

    private fun rescanLibrary() {
        libraryWorker.execute { pushLibrary(library.scan()) }
    }

    private fun pushLibrary(json: String) {
        try {
            nativeSetLibrary(json.toByteArray(Charsets.UTF_8))
        } catch (t: Throwable) {
            android.util.Log.w("model_viewer", "library: snapshot not handed over", t)
        }
    }

    private fun launchFolderPicker() {
        try {
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).apply {
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
            }
            startActivityForResult(intent, REQUEST_ADD_FOLDER)
        } catch (t: Throwable) {
            android.util.Log.e("model_viewer", "folder picker launch failed", t)
        }
    }

    // A pick from the Library that is not a bundled sample: copy it into the cache if it is
    // not there (with a .gltf's own files), then open the copy.
    private fun openLibraryDocument(entry: String) {
        libraryWorker.execute {
            val doc = library.findDoc(entry)
            if (doc == null) {
                showCouldNotOpen()
                return@execute
            }
            openDocument(doc, false)
        }
    }

    // On the Library's worker: copy (if need be), open, and put it at the top of Recent.
    private fun openDocument(doc: LibraryStore.Doc, persisted: Boolean) {
        val file = library.ensureCopy(doc)
        if (file == null) {
            showCouldNotOpen()
            pushLibrary(library.snapshot())  // a document that cannot be read leaves Recent
            return
        }
        android.util.Log.i("model_viewer", "library: opening ${file.path}")
        library.openCopy = file
        nativeOpenModelDocument(
            file.path.toByteArray(Charsets.UTF_8), doc.uri.toByteArray(Charsets.UTF_8), doc.size, doc.mtime,
        )
        library.noteOpened(doc, persisted)
        library.evict()
        pushLibrary(library.snapshot())
    }

    private fun showCouldNotOpen() {
        runOnUiThread { Toast.makeText(this, "Could not open this model", Toast.LENGTH_SHORT).show() }
    }

    private fun launchModelPicker() {
        try {
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                // .glb/.gltf usually surface as octet-stream; let everything
                // through and let the native loader reject non-glTF.
                type = "*/*"
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            startActivityForResult(intent, REQUEST_PICK_MODEL)
        } catch (t: Throwable) {
            android.util.Log.e("model_viewer", "model picker launch failed", t)
        }
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        @Suppress("DEPRECATION")
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == REQUEST_ADD_FOLDER) {
            val tree = data?.data
            if (resultCode != RESULT_OK || tree == null) return
            libraryWorker.execute {
                val index = library.addFolder(tree)
                if (index < 0) {
                    runOnUiThread {
                        Toast.makeText(
                            this, "This folder could not be added (${LibraryStore.MAX_FOLDERS} at most)",
                            Toast.LENGTH_SHORT,
                        ).show()
                    }
                    return@execute
                }
                pushLibrary(library.scan())
                try { nativeShowFolder(index) } catch (_: Throwable) {}
            }
            return
        }
        if (requestCode != REQUEST_PICK_MODEL || resultCode != RESULT_OK) return
        val uri = data?.data ?: return
        // Into the Library's cache and Recent (LibraryStore.kt), off the UI thread: the glTF
        // loader needs a file path, SAF hands out a content uri.
        libraryWorker.execute {
            val (doc, persisted) = library.pickedDocument(uri)
            openDocument(doc, persisted)
        }
    }

    // Brief on-screen legend of the touch controls (gesture-driven, no on-screen
    // buttons). A Toast sits above the weave overlay, so no Vulkan HUD needed.
    // Once per launch, and only over the viewer: the gestures mean nothing in the Library,
    // so it waits until a model has been on screen for a moment (pollLibrary, every 250 ms).
    private var controlsHintShown = false
    private var viewerPolls = 0

    private fun noteViewerForControlsHint(libraryShowing: Boolean) {
        if (controlsHintShown) return
        val ready = try { nativeBringUpDone() } catch (_: Throwable) { false }
        viewerPolls = if (ready && !libraryShowing) viewerPolls + 1 else 0
        if (viewerPolls < CONTROLS_HINT_POLLS || isFinishing) return
        controlsHintShown = true
        Toast.makeText(
            this,
            "Drag: rotate · Pinch: zoom · Double-tap: re-frame",
            Toast.LENGTH_LONG,
        ).show()
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        pushRotation()
    }

    override fun onResume() {
        super.onResume()
        pushRotation()
        // Back from the background with the Library up: its folders may have changed while
        // the app was away, so the next poll scans them as if the Library had just opened.
        libraryShown = false
    }

    override fun onDestroy() {
        libraryWorker.shutdown()
        thumbnailWorker.shutdownNow()
        try {
            (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager)
                .unregisterDisplayListener(displayListener)
        } catch (_: Throwable) {
        }
        super.onDestroy()
    }
}

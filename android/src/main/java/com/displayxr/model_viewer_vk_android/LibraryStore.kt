// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Library's places on Android, the activity's side (the native side is
// android/src/main/cpp/browser/android_places.h):
//
//  - The user's folders ("Add folder..."): Storage Access Framework trees whose read
//    permission is persisted. At most MAX_FOLDERS, like the desktop. Each is scanned, MAX_DEPTH
//    levels deep and MAX_FOLDER_MODELS models at most (the desktop's limits), each time the
//    Library opens, on a worker thread. A folder whose permission was lost, or that is gone,
//    is listed as unavailable (never a crash) and can be removed.
//  - Opening a document copies it into the app's cache (cacheDir/library/<id>/), and for a
//    .gltf the files it refers to as well (buffers, images: relative uris inside the glTF's
//    own folder). File names are sanitised by the native SanitizeDisplayName, and no path
//    can leave the copy's folder. The copy is what the native loader opens.
//
// State lives in filesDir/library.json and survives restarts. Everything here runs off the
// UI and render threads (the activity calls it from worker threads); `lock` guards it.

package com.displayxr.model_viewer_vk_android

import android.content.Context
import android.content.Intent
import android.database.Cursor
import android.net.Uri
import android.provider.DocumentsContract
import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.security.MessageDigest

class LibraryStore(
    private val ctx: Context,
    // SanitizeDisplayName (library_cache.h), through JNI: one rule for both sides.
    private val sanitize: (String) -> String,
) {
    companion object {
        const val MAX_FOLDERS = 16
        const val MAX_DEPTH = 4
        const val MAX_FOLDER_MODELS = 1000
        private const val STATE_FILE = "library.json"
        private const val TAG = "model_viewer"
        private const val COMPLETE = ".complete"  // a copy's folder holds every file it needs

        fun isModel(name: String) = name.endsWith(".glb", true) || name.endsWith(".gltf", true)
    }

    data class Folder(val treeUri: String, val name: String)

    // A model document: where it is, and what the thumbnail key and the copy need.
    data class Doc(
        val uri: String,      // the document's uri
        val treeUri: String,  // the folder it was found in ("" = none)
        val relPath: String,  // its path inside that folder, "/"-separated ("" = unknown)
        val name: String,
        val size: Long,
        val mtime: Long,      // ms, 0 = unknown
    )

    private class Scanned(val folder: Folder, val available: Boolean, val docs: List<Doc>)

    private val lock = Any()
    private val folders = ArrayList<Folder>()
    private var scanned: List<Scanned> = emptyList()
    val copyRoot = File(ctx.cacheDir, "library")

    // ── State ───────────────────────────────────────────────────────────────

    fun load() = synchronized(lock) {
        folders.clear()
        try {
            val f = File(ctx.filesDir, STATE_FILE)
            if (!f.isFile) return@synchronized
            val j = JSONObject(f.readText())
            val fa = j.optJSONArray("folders") ?: JSONArray()
            for (i in 0 until fa.length()) {
                val o = fa.optJSONObject(i) ?: continue
                val uri = o.optString("tree")
                if (uri.isNotEmpty() && folders.size < MAX_FOLDERS && folders.none { it.treeUri == uri }) {
                    folders.add(Folder(uri, o.optString("name", "Folder")))
                }
            }
            loadMore(j)
        } catch (t: Throwable) {
            Log.w(TAG, "library: state not read", t)
        }
    }

    // Holds the lock. Write to a temp name, then rename.
    private fun save() {
        try {
            val j = JSONObject()
            val fa = JSONArray()
            for (f in folders) fa.put(JSONObject().put("tree", f.treeUri).put("name", f.name))
            j.put("folders", fa)
            saveMore(j)
            val dst = File(ctx.filesDir, STATE_FILE)
            val tmp = File(ctx.filesDir, "$STATE_FILE.tmp")
            tmp.writeText(j.toString())
            if (!tmp.renameTo(dst)) {
                dst.delete()
                tmp.renameTo(dst)
            }
        } catch (t: Throwable) {
            Log.w(TAG, "library: state not written", t)
        }
    }

    // Recent (a later step) adds its own state here.
    private fun loadMore(@Suppress("UNUSED_PARAMETER") j: JSONObject) {}
    private fun saveMore(@Suppress("UNUSED_PARAMETER") j: JSONObject) {}

    // ── Folders ─────────────────────────────────────────────────────────────

    // A tree the user picked (ACTION_OPEN_DOCUMENT_TREE): keep its read permission and list
    // it. Returns its index, or -1 (the limit, or no permission).
    fun addFolder(tree: Uri): Int {
        try {
            ctx.contentResolver.takePersistableUriPermission(tree, Intent.FLAG_GRANT_READ_URI_PERMISSION)
        } catch (t: Throwable) {
            Log.w(TAG, "library: no lasting permission for $tree", t)
            return -1
        }
        val name = treeName(tree)
        synchronized(lock) {
            val have = folders.indexOfFirst { it.treeUri == tree.toString() }
            if (have >= 0) return have
            if (folders.size >= MAX_FOLDERS) {
                Log.w(TAG, "library: $MAX_FOLDERS folders already; not added")
                releaseIfUnused(tree.toString())
                return -1
            }
            folders.add(Folder(tree.toString(), name))
            save()
            return folders.size - 1
        }
    }

    fun removeFolder(index: Int) {
        val removed = synchronized(lock) {
            if (index < 0 || index >= folders.size) return
            val f = folders.removeAt(index)
            save()
            f
        }
        releaseIfUnused(removed.treeUri)
    }

    // Give the folder's permission back, unless something still uses it.
    private fun releaseIfUnused(treeUri: String) {
        if (usesPermission(treeUri)) return
        try {
            ctx.contentResolver.releasePersistableUriPermission(
                Uri.parse(treeUri), Intent.FLAG_GRANT_READ_URI_PERMISSION,
            )
        } catch (_: Throwable) {
        }
    }

    // Recent (a later step) may keep using a removed folder's documents.
    private fun usesPermission(treeUri: String): Boolean = synchronized(lock) {
        folders.any { it.treeUri == treeUri }
    }

    private fun hasPermission(uri: String): Boolean =
        ctx.contentResolver.persistedUriPermissions.any { it.uri.toString() == uri && it.isReadPermission }

    private fun treeName(tree: Uri): String {
        try {
            val doc = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree))
            ctx.contentResolver.query(
                doc, arrayOf(DocumentsContract.Document.COLUMN_DISPLAY_NAME), null, null, null,
            )?.use { c -> if (c.moveToFirst()) c.getString(0)?.let { if (it.isNotEmpty()) return it } }
        } catch (_: Throwable) {
        }
        return tree.lastPathSegment?.substringAfterLast(':')?.substringAfterLast('/')?.ifEmpty { null } ?: "Folder"
    }

    // ── Scan ────────────────────────────────────────────────────────────────

    // Scan every folder now (a worker thread) and return the snapshot for the native side
    // (android_places.h).
    fun scan(): String {
        val list = synchronized(lock) { ArrayList(folders) }
        val out = ArrayList<Scanned>()
        for (f in list) {
            var available = false
            val docs = ArrayList<Doc>()
            try {
                if (hasPermission(f.treeUri)) {
                    val tree = Uri.parse(f.treeUri)
                    val root = DocumentsContract.getTreeDocumentId(tree)
                    available = walk(tree, root, "", 0, docs)
                }
            } catch (t: Throwable) {
                Log.w(TAG, "library: ${f.name} not readable", t)
                available = false
            }
            if (!available) docs.clear()
            docs.sortBy { it.relPath.lowercase() }
            out.add(Scanned(f, available, docs))
            Log.i(TAG, "library: folder ${f.name}: ${docs.size} model(s)${if (available) "" else " (unavailable)"}")
        }
        synchronized(lock) { scanned = out }
        return snapshot()
    }

    // The models under `docId`, depth levels below the folder. False: it cannot be listed.
    private fun walk(tree: Uri, docId: String, rel: String, depth: Int, out: MutableList<Doc>): Boolean {
        val children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId)
        val c: Cursor = ctx.contentResolver.query(children, CHILD_COLUMNS, null, null, null) ?: return false
        c.use {
            while (it.moveToNext() && out.size < MAX_FOLDER_MODELS) {
                val id = it.getString(0) ?: continue
                val name = it.getString(1) ?: continue
                val mime = it.getString(2) ?: ""
                if (mime == DocumentsContract.Document.MIME_TYPE_DIR) {
                    if (depth < MAX_DEPTH - 1 && !name.startsWith(".")) {
                        try {
                            walk(tree, id, "$rel$name/", depth + 1, out)
                        } catch (_: Throwable) {
                        }
                    }
                } else if (isModel(name)) {
                    out.add(
                        Doc(
                            DocumentsContract.buildDocumentUriUsingTree(tree, id).toString(), tree.toString(),
                            rel + name, name, if (it.isNull(3)) 0L else it.getLong(3),
                            if (it.isNull(4)) 0L else it.getLong(4),
                        ),
                    )
                }
            }
        }
        return true
    }

    private val CHILD_COLUMNS = arrayOf(
        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
        DocumentsContract.Document.COLUMN_DISPLAY_NAME,
        DocumentsContract.Document.COLUMN_MIME_TYPE,
        DocumentsContract.Document.COLUMN_SIZE,
        DocumentsContract.Document.COLUMN_LAST_MODIFIED,
    )

    // The snapshot of the last scan, plus Recent.
    fun snapshot(): String = synchronized(lock) {
        val j = JSONObject()
        val fa = JSONArray()
        // A folder added since the last scan shows (empty) until the next one.
        for (f in folders) {
            val s = scanned.firstOrNull { it.folder.treeUri == f.treeUri }
            val docs = JSONArray()
            s?.docs?.forEach { docs.put(docJson(it)) }
            fa.put(
                JSONObject().put("name", f.name).put("available", s?.available ?: hasPermission(f.treeUri))
                    .put("docs", docs),
            )
        }
        j.put("folders", fa)
        j.put("recent", recentJson())
        j.toString()
    }

    private fun docJson(d: Doc): JSONObject {
        val copy = copyFileFor(d)
        return JSONObject().put("uri", d.uri).put("name", d.name).put("size", d.size).put("mtime", d.mtime)
            .put("copy", if (copy != null && isComplete(copy.parentFile)) copy.path else "")
    }

    // Recent (a later step).
    private fun recentJson(): JSONArray = JSONArray()

    // The document a Library pick names: its uri, or the path of its copy.
    fun findDoc(entry: String): Doc? = synchronized(lock) {
        for (s in scanned) {
            for (d in s.docs) {
                if (d.uri == entry || copyFileFor(d)?.path == entry) return d
            }
        }
        null
    }

    // ── Copies ──────────────────────────────────────────────────────────────

    // Each document's copy has a folder of its own, named after its uri.
    fun copyDirFor(uri: String): File {
        val md = MessageDigest.getInstance("SHA-256").digest(uri.toByteArray(Charsets.UTF_8))
        val hex = md.take(8).joinToString("") { "%02x".format(it) }
        return File(copyRoot, hex)
    }

    private fun copyFileFor(d: Doc): File? {
        val dir = copyDirFor(d.uri)
        val name = sanitize(d.name)
        return File(dir, name).takeIf { inside(dir, it) }
    }

    private fun isComplete(dir: File?): Boolean = dir != null && File(dir, COMPLETE).isFile

    private fun inside(dir: File, f: File): Boolean = try {
        val d = dir.canonicalFile
        val c = f.canonicalFile
        c.path.startsWith(d.path + File.separator)
    } catch (_: Throwable) {
        false
    }

    // The document's copy in the cache, made now if there is none: the file the native
    // loader opens, or null when it cannot be read.
    fun ensureCopy(d: Doc): File? {
        val dir = copyDirFor(d.uri)
        val main = copyFileFor(d) ?: return null
        if (isComplete(dir) && main.isFile && (d.size <= 0 || main.length() == d.size)) {
            dir.setLastModified(System.currentTimeMillis())  // the newest copy is evicted last
            return main
        }
        dir.deleteRecursively()
        if (!dir.mkdirs()) return null
        if (!copyDocument(Uri.parse(d.uri), main)) {
            dir.deleteRecursively()
            return null
        }
        if (d.name.endsWith(".gltf", true)) copyGltfFiles(d, main, dir)
        File(dir, COMPLETE).writeText("")
        return main
    }

    private fun copyDocument(src: Uri, dst: File): Boolean = try {
        dst.parentFile?.mkdirs()
        val tmp = File(dst.path + ".part")
        ctx.contentResolver.openInputStream(src)?.use { input ->
            tmp.outputStream().use { output -> input.copyTo(output) }
        } ?: throw IllegalStateException("no stream")
        if (!tmp.renameTo(dst)) throw IllegalStateException("rename")
        true
    } catch (t: Throwable) {
        Log.w(TAG, "library: copy of $src failed", t)
        false
    }

    // A .gltf's buffers and images that are separate files: copy each one that sits in the
    // glTF's own folder or below it, from the same folder tree. A missing one is left out
    // (the loader then says what is missing).
    private fun copyGltfFiles(d: Doc, gltf: File, dir: File) {
        if (d.treeUri.isEmpty() || d.relPath.isEmpty()) return
        val refs = try {
            val j = JSONObject(gltf.readText())
            val out = LinkedHashSet<String>()
            for (key in arrayOf("buffers", "images")) {
                val a = j.optJSONArray(key) ?: continue
                for (i in 0 until a.length()) a.optJSONObject(i)?.optString("uri")?.let { if (it.isNotEmpty()) out.add(it) }
            }
            out
        } catch (t: Throwable) {
            Log.w(TAG, "library: ${d.name} is not readable glTF", t)
            return
        }
        val tree = Uri.parse(d.treeUri)
        val baseDir = d.relPath.substringBeforeLast('/', "")
        for (ref in refs) {
            if (ref.startsWith("data:") || ref.contains("://") || ref.startsWith("/")) continue
            val rel = Uri.decode(ref)
            val segments = rel.split('/').filter { it.isNotEmpty() && it != "." }
            if (segments.isEmpty() || segments.any { it == ".." || it.contains('\\') }) {
                Log.w(TAG, "library: ${d.name}: $ref is outside its folder; not copied")
                continue
            }
            // The copy keeps the glTF's own names (the loader looks them up as written), but
            // only names the sanitiser leaves as they are: anything else is not copied.
            if (segments.any { sanitize(it) != it }) {
                Log.w(TAG, "library: ${d.name}: $ref has a name this app does not copy")
                continue
            }
            val dst = File(dir, segments.joinToString(File.separator))
            if (!inside(dir, dst)) continue
            val path = (if (baseDir.isEmpty()) "" else "$baseDir/") + segments.joinToString("/")
            val src = findInTree(tree, path)
            if (src == null) {
                Log.w(TAG, "library: ${d.name}: $ref not found")
                continue
            }
            copyDocument(src, dst)
        }
    }

    // The document at "/"-separated `path` below the tree's root, or null.
    private fun findInTree(tree: Uri, path: String): Uri? {
        var id = DocumentsContract.getTreeDocumentId(tree)
        for (seg in path.split('/')) {
            val children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id)
            var next: String? = null
            ctx.contentResolver.query(children, CHILD_COLUMNS, null, null, null)?.use { c ->
                while (c.moveToNext()) {
                    if (c.getString(1) == seg) {
                        next = c.getString(0)
                        break
                    }
                }
            }
            id = next ?: return null
        }
        return DocumentsContract.buildDocumentUriUsingTree(tree, id)
    }
}

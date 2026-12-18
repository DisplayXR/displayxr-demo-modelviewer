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
//  - Recent: every model opened from a folder or with "Other files...", newest first,
//    MAX_RECENT at most.
//  - Opening a document copies it into the app's cache (cacheDir/library/<id>/), and for a
//    .gltf the files it refers to as well (buffers, images: relative uris inside the glTF's
//    own folder). File names are sanitised by the native SanitizeDisplayName, and no path
//    can leave the copy's folder. The copy is what the native loader opens.
//  - The copies are limited (PlanCopyEviction, library_cache.h): 2 GB in all, and never
//    leaving the device with less than 1 GB free; the least recently used go first, never
//    the open model's. A removed copy is made again on the next open when the document can
//    still be read (its folder is still added, or a persisted permission on the document);
//    otherwise its Recent entry goes too.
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
        // The Library's limits: library_cache.h's kMaxFolders, kMaxFolderDepth,
        // kMaxFolderFiles and kMaxRecent, the same on every platform.
        const val MAX_FOLDERS = 16
        const val MAX_DEPTH = 4
        const val MAX_FOLDER_MODELS = 1000
        const val MAX_RECENT = 24
        private const val STATE_FILE = "library.json"
        private const val TAG = "model_viewer"
        private const val COMPLETE = ".complete"  // a copy's folder holds every file it needs
        // copyForThumbnail's answers (main.cpp's ThumbnailSourceSlot::done_status).
        const val THUMB_COPIED = 0
        const val THUMB_UNREADABLE = 1
        const val THUMB_NOT_NOW = 2
        private const val THUMB_MIN_FREE = 512L shl 20  // what a picture's copy leaves free at least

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

    // A Recent entry: the document, and whether its own read permission was persisted
    // ("Other files..."; a folder's document reads through the folder's permission).
    private class Recent(val doc: Doc, val persisted: Boolean)

    private val lock = Any()
    // Documents whose provider said they no longer exist (a copy failed with "not found"):
    // a permission of their own does not keep them in Recent.
    private val missing = HashSet<String>()
    private val folders = ArrayList<Folder>()
    private var scanned: List<Scanned> = emptyList()
    private val recent = ArrayList<Recent>()  // newest first
    val copyRoot = File(ctx.cacheDir, "library")

    // The open model's copy (never evicted), and the PlanCopyEviction call (native, JNI).
    @Volatile var openCopy: File? = null
    var planEviction: ((paths: Array<String>, bytes: LongArray, lastUsed: LongArray, incoming: Long,
                        free: Long, keep: String) -> IntArray)? = null

    // ── State ───────────────────────────────────────────────────────────────

    fun load() = synchronized(lock) {
        folders.clear()
        // The single copy the viewer used to keep (filesDir/picked) is not used any more.
        File(ctx.filesDir, "picked").deleteRecursively()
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

    private fun loadMore(j: JSONObject) {
        recent.clear()
        val ra = j.optJSONArray("recent") ?: JSONArray()
        for (i in 0 until ra.length()) {
            val o = ra.optJSONObject(i) ?: continue
            val d = Doc(
                o.optString("uri"), o.optString("tree"), o.optString("rel"), o.optString("name", "model"),
                o.optLong("size"), o.optLong("mtime"),
            )
            if (d.uri.isNotEmpty() && recent.size < MAX_RECENT && recent.none { it.doc.uri == d.uri }) {
                recent.add(Recent(d, o.optBoolean("persisted")))
            }
        }
    }

    private fun saveMore(j: JSONObject) {
        val ra = JSONArray()
        for (r in recent) {
            ra.put(
                JSONObject().put("uri", r.doc.uri).put("tree", r.doc.treeUri).put("rel", r.doc.relPath)
                    .put("name", r.doc.name).put("size", r.doc.size).put("mtime", r.doc.mtime)
                    .put("persisted", r.persisted),
            )
        }
        j.put("recent", ra)
    }

    // ── Recent ──────────────────────────────────────────────────────────────

    // A document was opened: the top of Recent.
    fun noteOpened(d: Doc, persisted: Boolean) = synchronized(lock) {
        missing.remove(d.uri)
        val was = recent.firstOrNull { it.doc.uri == d.uri }
        recent.removeAll { it.doc.uri == d.uri }
        recent.add(0, Recent(d, persisted || was?.persisted == true))
        val dropped = ArrayList<Recent>()
        while (recent.size > MAX_RECENT) dropped.add(recent.removeAt(recent.size - 1))
        save()
        releaseDropped(dropped)
    }

    // Recent entries that left: give back their own permission, and their folder's when no
    // folder or other entry uses it any more (a removed folder's permission stays while
    // Recent lists its documents). Holds the lock.
    private fun releaseDropped(dropped: List<Recent>) {
        for (r in dropped) if (r.persisted) releaseDocument(r.doc.uri)
        for (t in dropped.map { it.doc.treeUri }.filter { it.isNotEmpty() }.toSet()) releaseIfUnused(t)
    }

    // Whether a Recent entry can still be read: through its folder, or its own permission.
    private fun readable(r: Recent): Boolean =
        r.doc.uri !in missing &&
            ((r.doc.treeUri.isNotEmpty() && folders.any { it.treeUri == r.doc.treeUri } && hasPermission(r.doc.treeUri)) ||
                (r.persisted && hasPermission(r.doc.uri)))

    // Recent entries whose copy is gone and that cannot be read any more go. Holds the lock.
    private fun dropUnreachableRecent() {
        val gone = recent.filter { r ->
            val copy = copyFileFor(r.doc)
            !(copy != null && copy.isFile && isComplete(copy.parentFile)) && !readable(r)
        }
        if (gone.isEmpty()) return
        recent.removeAll(gone.toSet())
        save()
        for (r in gone) Log.i(TAG, "library: ${r.doc.name} left Recent (its copy is gone and it cannot be read)")
        releaseDropped(gone)
    }

    private fun releaseDocument(uri: String) {
        try {
            ctx.contentResolver.releasePersistableUriPermission(Uri.parse(uri), Intent.FLAG_GRANT_READ_URI_PERMISSION)
        } catch (_: Throwable) {
        }
    }

    // A document from "Other files...": what Recent and the thumbnail key need of it, with
    // its read permission persisted when the provider allows it.
    fun pickedDocument(uri: Uri): Pair<Doc, Boolean> {
        var persisted = false
        try {
            ctx.contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            persisted = true
        } catch (_: Throwable) {
            // Not offered by this provider: Recent keeps the copy while it lasts.
        }
        var name = ""
        var size = 0L
        var mtime = 0L
        try {
            ctx.contentResolver.query(uri, null, null, null, null)?.use { c ->
                if (c.moveToFirst()) {
                    c.getColumnIndex(android.provider.OpenableColumns.DISPLAY_NAME).takeIf { it >= 0 }
                        ?.let { name = c.getString(it) ?: "" }
                    c.getColumnIndex(android.provider.OpenableColumns.SIZE).takeIf { it >= 0 }
                        ?.let { if (!c.isNull(it)) size = c.getLong(it) }
                    c.getColumnIndex(DocumentsContract.Document.COLUMN_LAST_MODIFIED).takeIf { it >= 0 }
                        ?.let { if (!c.isNull(it)) mtime = c.getLong(it) }
                }
            }
        } catch (_: Throwable) {
        }
        if (name.isEmpty()) {
            name = (uri.lastPathSegment ?: "model.glb").substringAfterLast('/').substringAfterLast(':')
        }
        if (!isModel(name)) name += ".glb"  // the loader tells .gltf from .glb by the name
        return Pair(Doc(uri.toString(), "", "", name, size, mtime), persisted)
    }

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

    // Recent keeps using a removed folder's permission while it lists its documents.
    private fun usesPermission(treeUri: String): Boolean = synchronized(lock) {
        folders.any { it.treeUri == treeUri } || recent.any { it.doc.treeUri == treeUri }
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
        synchronized(lock) {
            scanned = out
            // A Recent entry follows its file as the scan found it (replaced: a new size or
            // modified time, so a new thumbnail key).
            var changed = false
            for (i in recent.indices) {
                val r = recent[i]
                val now = out.firstNotNullOfOrNull { s -> s.docs.firstOrNull { it.uri == r.doc.uri } } ?: continue
                if (now.size != r.doc.size || now.mtime != r.doc.mtime) {
                    recent[i] = Recent(r.doc.copy(size = now.size, mtime = now.mtime), r.persisted)
                    changed = true
                }
            }
            if (changed) save()
        }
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
        dropUnreachableRecent()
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

    private fun recentJson(): JSONArray {
        val a = JSONArray()
        for (r in recent) a.put(docJson(r.doc))
        return a
    }

    // The document a Library pick names: its uri, or the path of its copy. The last scan
    // comes first, and a Recent entry is read again from its provider: a file replaced under
    // the same name keeps its uri but not its size or modified time, and those decide both
    // the copy (ensureCopy) and the thumbnail key.
    fun findDoc(entry: String): Doc? {
        val found = synchronized(lock) {
            var hit: Doc? = null
            for (s in scanned) {
                for (d in s.docs) {
                    if (d.uri == entry || copyFileFor(d)?.path == entry) {
                        hit = d
                        break
                    }
                }
                if (hit != null) break
            }
            if (hit != null) return hit
            recent.firstOrNull { it.doc.uri == entry || copyFileFor(it.doc)?.path == entry }?.doc
        } ?: return null
        return current(found)
    }

    // The document as its provider describes it now (size, modified time); as it was when
    // that cannot be read (its copy is then all there is).
    private fun current(d: Doc): Doc {
        try {
            ctx.contentResolver.query(
                Uri.parse(d.uri),
                arrayOf(DocumentsContract.Document.COLUMN_SIZE, DocumentsContract.Document.COLUMN_LAST_MODIFIED),
                null, null, null,
            )?.use { c ->
                if (c.moveToFirst()) {
                    val size = if (c.isNull(0)) d.size else c.getLong(0)
                    val mtime = if (c.isNull(1)) d.mtime else c.getLong(1)
                    return d.copy(size = size, mtime = mtime)
                }
            }
        } catch (_: Throwable) {
        }
        return d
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

    // ── The Library's pictures without opening (thumbnail_backfill.h) ──────

    // A document's temporary copy for the native side to read once, in a folder of its own
    // (never among the copies above: it does not count against them, nor push any of them
    // out). One at a time; the native side removes it after the try, and each new one
    // clears whatever is left.
    val thumbnailSourceRoot = File(ctx.cacheDir, "thumbnail_source")

    fun clearThumbnailSource() {
        thumbnailSourceRoot.deleteRecursively()
    }

    // The copy of `entry` (a document uri), or why there is none: COPIED, UNREADABLE (not
    // there, or not a file on this device), NOT_NOW (no room, or `wanted` turned false).
    fun copyForThumbnail(entry: String, wanted: () -> Boolean): Pair<File?, Int> {
        clearThumbnailSource()
        val d = findDoc(entry) ?: return Pair(null, THUMB_UNREADABLE)
        if (isVirtual(d.uri)) return Pair(null, THUMB_UNREADABLE)  // made on demand, maybe from the cloud
        val free = try { android.os.StatFs(ctx.cacheDir.path).availableBytes } catch (_: Throwable) { 0L }
        if (d.size <= 0 || free < 2 * d.size + THUMB_MIN_FREE) return Pair(null, THUMB_NOT_NOW)
        val dir = File(thumbnailSourceRoot, "m")
        val main = File(dir, sanitize(d.name)).takeIf { inside(dir, it) } ?: return Pair(null, THUMB_UNREADABLE)
        if (!dir.mkdirs()) return Pair(null, THUMB_NOT_NOW)
        val copied = try {
            ctx.contentResolver.openInputStream(Uri.parse(d.uri))?.use { input ->
                main.outputStream().use { output ->
                    val buf = ByteArray(1 shl 20)
                    var stopped = false
                    while (true) {
                        if (!wanted()) {
                            stopped = true
                            break
                        }
                        val n = input.read(buf)
                        if (n < 0) break
                        output.write(buf, 0, n)
                    }
                    !stopped
                }
            }
        } catch (t: Throwable) {
            Log.w(TAG, "library: copy of ${d.name} for its picture failed", t)
            null
        }
        if (copied != true) {
            clearThumbnailSource()
            return Pair(null, if (copied == false) THUMB_NOT_NOW else THUMB_UNREADABLE)
        }
        if (d.name.endsWith(".gltf", true)) copyGltfFiles(d, main, dir)
        return Pair(main, THUMB_COPIED)
    }

    private fun isVirtual(uri: String): Boolean = try {
        ctx.contentResolver.query(Uri.parse(uri), arrayOf(DocumentsContract.Document.COLUMN_FLAGS), null, null, null)
            ?.use { c -> c.moveToFirst() && !c.isNull(0) && (c.getInt(0) and DocumentsContract.Document.FLAG_VIRTUAL_DOCUMENT) != 0 }
            ?: false
    } catch (_: Throwable) {
        false
    }

    // The document's copy in the cache, made now if there is none: the file the native
    // loader opens, or null when it cannot be read.
    fun ensureCopy(d: Doc): File? {
        val dir = copyDirFor(d.uri)
        val main = copyFileFor(d) ?: return null
        if (isComplete(dir) && main.isFile && (d.size <= 0 || main.length() == d.size) && copiedFrom(dir) == stamp(d)) {
            dir.setLastModified(System.currentTimeMillis())  // the newest copy is evicted last
            return main
        }
        dir.deleteRecursively()
        evict(d.size)  // room first
        if (!dir.mkdirs()) return null
        if (!copyDocument(Uri.parse(d.uri), main)) {
            dir.deleteRecursively()
            return null
        }
        if (d.name.endsWith(".gltf", true)) copyGltfFiles(d, main, dir)
        File(dir, COMPLETE).writeText(stamp(d))
        return main
    }

    // What a copy was made from: the document's size and modified time, kept in its marker,
    // so a file replaced by another of the same size is copied again.
    private fun stamp(d: Doc): String = "${d.size} ${d.mtime}"

    private fun copiedFrom(dir: File): String = try {
        File(dir, COMPLETE).readText()
    } catch (_: Throwable) {
        ""
    }

    // Keep the copies within their limits, `incoming` bytes about to be written: the least
    // recently used go first, never the open model's (PlanCopyEviction). Then Recent entries
    // that lost their copy and cannot be read any more go too.
    fun evict(incoming: Long = 0L) {
        val plan = planEviction ?: return
        val dirs = copyRoot.listFiles()?.filter { it.isDirectory } ?: return
        if (dirs.isEmpty()) return
        val keep = openCopy?.parentFile?.path ?: ""
        val free = try { android.os.StatFs(ctx.cacheDir.path).availableBytes } catch (_: Throwable) { Long.MAX_VALUE }
        val paths = dirs.map { it.path }.toTypedArray()
        val bytes = LongArray(dirs.size) { i -> dirs[i].walkBottomUp().filter { it.isFile }.sumOf { it.length() } }
        val used = LongArray(dirs.size) { i -> dirs[i].lastModified() }
        val out = try { plan(paths, bytes, used, incoming, free, keep) } catch (t: Throwable) {
            Log.w(TAG, "library: eviction not planned", t)
            return
        }
        for (i in out) {
            if (i < 0 || i >= dirs.size || dirs[i].path == keep) continue
            Log.i(TAG, "library: removing the copy ${dirs[i].name} (${bytes[i]} bytes)")
            dirs[i].deleteRecursively()
        }
        if (out.isNotEmpty()) synchronized(lock) { dropUnreachableRecent() }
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
        if (t is java.io.FileNotFoundException) synchronized(lock) { missing.add(src.toString()) }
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

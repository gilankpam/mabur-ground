package com.mabur.quest

import android.content.ContentUris
import android.content.ContentValues
import android.content.Context
import android.media.MediaScannerConnection
import android.net.Uri
import android.os.Environment
import android.os.ParcelFileDescriptor
import android.os.StatFs
import android.provider.MediaStore
import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream

class LocalDvrStore(private val context: Context) {
    companion object {
        const val PRIMARY_RELATIVE_DIR = "Download/MaburXR"
        const val LEGACY_VIDEOSHOTS_DIR = "Oculus/VideoShots/MaburXR"
        const val LEGACY_MOVIES_DIR = "Movies/MaburXR"
        private const val TAG = "mabur_dvr"
    }

    @Volatile
    private var activeRelativeDir: String = PRIMARY_RELATIVE_DIR

    private fun legacyVideoShotsDir(): File =
        File(Environment.getExternalStorageDirectory(), LEGACY_VIDEOSHOTS_DIR)

    private val stagingDir: File by lazy {
        val base = context.getExternalFilesDir(Environment.DIRECTORY_MOVIES) ?: context.filesDir
        File(base, "mabur").apply { mkdirs() }
    }

    fun fileFor(name: String): File {
        val safe = name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        return File(stagingDir, safe)
    }

    fun createMediaStoreEntry(name: String): Uri? {
        val safe = name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        insertMediaStore(MediaStore.Downloads.EXTERNAL_CONTENT_URI, safe, "video/mp4", PRIMARY_RELATIVE_DIR)?.let { uri ->
            activeRelativeDir = PRIMARY_RELATIVE_DIR
            return uri
        }
        insertMediaStore(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, safe, "video/mp4", LEGACY_MOVIES_DIR)?.let { uri ->
            activeRelativeDir = LEGACY_MOVIES_DIR
            Log.w(TAG, "Falling back to MediaStore $LEGACY_MOVIES_DIR for $safe")
            return uri
        }
        return null
    }

    private fun insertMediaStore(collection: Uri, safeName: String, mimeType: String, relDir: String): Uri? {
        val values = ContentValues().apply {
            put(MediaStore.MediaColumns.DISPLAY_NAME, safeName)
            put(MediaStore.MediaColumns.MIME_TYPE, mimeType)
            put(MediaStore.MediaColumns.RELATIVE_PATH, relDir)
            put(MediaStore.MediaColumns.IS_PENDING, 1)
        }
        return try {
            context.contentResolver.insert(collection, values)
        } catch (e: Exception) {
            Log.w(TAG, "MediaStore insert failed for $relDir/$safeName: ${e.message}")
            null
        }
    }

    fun openParcelFileDescriptor(uri: Uri): ParcelFileDescriptor? {
        if (uri.scheme == "file") {
            val path = uri.path ?: return null
            return ParcelFileDescriptor.open(
                File(path),
                ParcelFileDescriptor.MODE_CREATE or
                    ParcelFileDescriptor.MODE_READ_WRITE or
                    ParcelFileDescriptor.MODE_TRUNCATE
            )
        }
        return context.contentResolver.openFileDescriptor(uri, "rw")
    }

    fun finishMediaStoreEntry(uri: Uri, commit: Boolean) {
        if (uri.scheme == "file") {
            val path = uri.path ?: return
            val f = File(path)
            if (commit) {
                MediaScannerConnection.scanFile(context, arrayOf(f.absolutePath), arrayOf("video/mp4"), null)
            } else if (f.exists()) {
                f.delete()
            }
            return
        }
        try {
            if (commit) {
                val values = ContentValues().apply {
                    put(MediaStore.MediaColumns.IS_PENDING, 0)
                }
                context.contentResolver.update(uri, values, null, null)
            } else {
                context.contentResolver.delete(uri, null, null)
            }
        } catch (e: Exception) {
            Log.e(TAG, "finishMediaStoreEntry($commit) failed", e)
        }
    }

    fun companionNames(mp4Name: String): List<String> {
        val safe = mp4Name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        val base = if (safe.endsWith(".mp4")) safe.dropLast(4) else safe
        return listOf("$base.osd", "$base.srt")
    }

    fun publishToGallery(name: String): Uri? {
        val src = fileFor(name)
        if (!src.exists() || src.length() == 0L) return null
        val uri = createMediaStoreEntry(src.name) ?: return null
        return try {
            val out = if (uri.scheme == "file") {
                val path = uri.path ?: throw IllegalStateException("file URI missing path")
                FileOutputStream(File(path))
            } else {
                context.contentResolver.openOutputStream(uri)
                    ?: throw IllegalStateException("openOutputStream returned null")
            }
            out.use { dst ->
                src.inputStream().use { input -> input.copyTo(dst, 256 * 1024) }
            }
            finishMediaStoreEntry(uri, true)
            src.delete()
            Log.i(TAG, "Published ${src.name} to $activeRelativeDir")
            val companions = companionNames(src.name)
            publishSidecar(companions[0], "application/octet-stream")
            publishSidecar(companions[1], "application/x-subrip")
            uri
        } catch (e: Exception) {
            Log.e(TAG, "publishToGallery failed for ${src.name}", e)
            finishMediaStoreEntry(uri, false)
            null
        }
    }

    private fun publishSidecar(name: String, mimeType: String) {
        val safe = name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        val src = fileFor(safe)
        if (!src.exists() || src.length() == 0L) return

        val targets = listOf(
            MediaStore.Downloads.EXTERNAL_CONTENT_URI to PRIMARY_RELATIVE_DIR,
            MediaStore.Files.getContentUri("external") to PRIMARY_RELATIVE_DIR
        )
        for ((collection, relDir) in targets) {
            var inserted: Uri? = null
            try {
                inserted = insertMediaStore(collection, safe, mimeType, relDir) ?: continue
                val out = context.contentResolver.openOutputStream(inserted)
                    ?: throw IllegalStateException("openOutputStream returned null")
                out.use { dst ->
                    src.inputStream().use { input -> input.copyTo(dst, 64 * 1024) }
                }
                val commit = ContentValues().apply { put(MediaStore.MediaColumns.IS_PENDING, 0) }
                context.contentResolver.update(inserted, commit, null, null)
                src.delete()
                Log.i(TAG, "Published sidecar $safe to $relDir")
                return
            } catch (e: Exception) {
                Log.w(TAG, "MediaStore sidecar publish failed for $relDir/$safe: ${e.message}")
                if (inserted != null) {
                    try { context.contentResolver.delete(inserted, null, null) } catch (_: Exception) {}
                }
            }
        }
        Log.w(TAG, "Keeping sidecar $safe in staging at ${src.absolutePath}")
    }

    fun displayPath(name: String): String {
        val safe = name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        findMediaStoreMatch(safe)?.let { (_, relPath) ->
            val dir = relPath.trimEnd('/')
            return if (dir.isNotEmpty()) "$dir/$safe" else "$PRIMARY_RELATIVE_DIR/$safe"
        }
        val legacyDirect = File(legacyVideoShotsDir(), safe)
        if (legacyDirect.exists()) return legacyDirect.absolutePath
        return fileFor(safe).absolutePath
    }

    fun delete(name: String) {
        val safe = name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        val f = fileFor(safe)
        if (f.exists()) f.delete()
        val legacyDirect = File(legacyVideoShotsDir(), safe)
        if (legacyDirect.exists()) legacyDirect.delete()
        findMediaStoreMatch(safe)?.let { (uri, _) ->
            try {
                context.contentResolver.delete(uri, null, null)
            } catch (e: Exception) {
                Log.e(TAG, "delete MediaStore row failed for $safe", e)
            }
        }
        for (sidecar in companionNames(safe)) {
            val sf = fileFor(sidecar)
            if (sf.exists()) sf.delete()
            val sLegacy = File(legacyVideoShotsDir(), sidecar)
            if (sLegacy.exists()) sLegacy.delete()
            deleteMediaStoreFile(MediaStore.Downloads.EXTERNAL_CONTENT_URI, sidecar)
            deleteMediaStoreFile(MediaStore.Files.getContentUri("external"), sidecar)
        }
    }

    private fun deleteMediaStoreFile(collection: Uri, safeName: String) {
        try {
            val sel = "(${MediaStore.MediaColumns.RELATIVE_PATH} LIKE ? OR ${MediaStore.MediaColumns.RELATIVE_PATH} LIKE ? OR ${MediaStore.MediaColumns.RELATIVE_PATH} LIKE ?) AND ${MediaStore.MediaColumns.DISPLAY_NAME} = ?"
            val args = arrayOf("$PRIMARY_RELATIVE_DIR%", "$LEGACY_VIDEOSHOTS_DIR%", "$LEGACY_MOVIES_DIR%", safeName)
            context.contentResolver.delete(collection, sel, args)
        } catch (e: Exception) {
            Log.w(TAG, "deleteMediaStoreFile failed for $safeName: ${e.message}")
        }
    }

    private fun queryMp4Collection(
        collection: Uri,
        relPrefixes: Array<String>,
        byName: LinkedHashMap<String, Pair<Long, Long>>
    ) {
        try {
            val projection = arrayOf(
                MediaStore.MediaColumns._ID,
                MediaStore.MediaColumns.DISPLAY_NAME,
                MediaStore.MediaColumns.SIZE,
                MediaStore.MediaColumns.DATE_MODIFIED
            )
            val sel = relPrefixes.joinToString(" OR ") { "${MediaStore.MediaColumns.RELATIVE_PATH} LIKE ?" }
            val args = relPrefixes.map { "$it%" }.toTypedArray()
            context.contentResolver.query(
                collection,
                projection,
                sel,
                args,
                "${MediaStore.MediaColumns.DATE_MODIFIED} DESC"
            )?.use { c ->
                val nameCol = c.getColumnIndexOrThrow(MediaStore.MediaColumns.DISPLAY_NAME)
                val sizeCol = c.getColumnIndexOrThrow(MediaStore.MediaColumns.SIZE)
                val dateCol = c.getColumnIndexOrThrow(MediaStore.MediaColumns.DATE_MODIFIED)
                while (c.moveToNext()) {
                    val n = c.getString(nameCol) ?: continue
                    if (!n.endsWith(".mp4")) continue
                    val sz = c.getLong(sizeCol)
                    val dt = c.getLong(dateCol)
                    if (sz > 0L && !byName.containsKey(n)) byName[n] = Pair(sz, dt)
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "query MediaStore failed for $collection", e)
        }
    }

    fun listJson(): String {
        val byName = LinkedHashMap<String, Pair<Long, Long>>() // name -> (size, modifiedSec)

        queryMp4Collection(
            MediaStore.Downloads.EXTERNAL_CONTENT_URI,
            arrayOf(PRIMARY_RELATIVE_DIR),
            byName
        )
        queryMp4Collection(
            MediaStore.Video.Media.EXTERNAL_CONTENT_URI,
            arrayOf(LEGACY_VIDEOSHOTS_DIR, LEGACY_MOVIES_DIR),
            byName
        )

        stagingDir.listFiles { f -> f.isFile && f.name.endsWith(".mp4") }?.forEach { f ->
            if (!byName.containsKey(f.name)) {
                byName[f.name] = Pair(f.length(), f.lastModified() / 1000L)
            }
        }

        val sorted = byName.entries.sortedByDescending { it.key }
        val arr = JSONArray()
        var used = 0L
        for ((name, meta) in sorted) {
            used += meta.first
            arr.put(JSONObject().put("name", name).put("size", meta.first))
        }

        val statPath = Environment.getExternalStorageDirectory()?.absolutePath ?: stagingDir.absolutePath
        val stat = StatFs(statPath)
        val freeBytes = stat.availableBytes
        val storage = "${formatBytes(used)} used · ${formatBytes(freeBytes)} free · $activeRelativeDir"
        val warn = if (freeBytes < (1L shl 30)) {
            "Low device storage: ~${freeBytes / (1024 * 1024)} MB free"
        } else {
            JSONObject.NULL
        }
        return JSONObject()
            .put("available", true)
            .put("items", arr)
            .put("storage", storage)
            .put("warn", warn)
            .toString()
    }

    private fun queryFirstMatch(
        collection: Uri,
        relPrefixes: Array<String>,
        safeName: String,
        fallbackRel: String
    ): Pair<Uri, String>? {
        return try {
            val projection = arrayOf(
                MediaStore.MediaColumns._ID,
                MediaStore.MediaColumns.RELATIVE_PATH
            )
            val prefixClause = relPrefixes.joinToString(" OR ") { "${MediaStore.MediaColumns.RELATIVE_PATH} LIKE ?" }
            val sel = "($prefixClause) AND ${MediaStore.MediaColumns.DISPLAY_NAME} = ?"
            val args = (relPrefixes.map { "$it%" } + safeName).toTypedArray()
            context.contentResolver.query(
                collection,
                projection,
                sel,
                args,
                null
            )?.use { c ->
                if (c.moveToFirst()) {
                    val id = c.getLong(0)
                    val rel = c.getString(1) ?: fallbackRel
                    Pair(ContentUris.withAppendedId(collection, id), rel)
                } else {
                    null
                }
            }
        } catch (_: Exception) {
            null
        }
    }

    private fun findMediaStoreMatch(safeName: String): Pair<Uri, String>? {
        return queryFirstMatch(
            MediaStore.Downloads.EXTERNAL_CONTENT_URI,
            arrayOf(PRIMARY_RELATIVE_DIR),
            safeName,
            PRIMARY_RELATIVE_DIR
        ) ?: queryFirstMatch(
            MediaStore.Video.Media.EXTERNAL_CONTENT_URI,
            arrayOf(LEGACY_VIDEOSHOTS_DIR, LEGACY_MOVIES_DIR),
            safeName,
            LEGACY_MOVIES_DIR
        )
    }

    private fun formatBytes(b: Long): String {
        return when {
            b >= (1L shl 30) -> "%.1f GB".format(b.toDouble() / (1L shl 30))
            b >= (1L shl 20) -> "%.1f MB".format(b.toDouble() / (1L shl 20))
            b >= 1024 -> "%.0f KB".format(b.toDouble() / 1024.0)
            else -> "$b B"
        }
    }
}

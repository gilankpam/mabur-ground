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
        const val PRIMARY_RELATIVE_DIR = "Oculus/VideoShots/MaburXR"
        const val FALLBACK_RELATIVE_DIR = "Movies/MaburXR"
        private const val TAG = "mabur_dvr"
    }

    @Volatile
    private var activeRelativeDir: String = PRIMARY_RELATIVE_DIR

    private fun primaryPublicDir(): File =
        File(Environment.getExternalStorageDirectory(), PRIMARY_RELATIVE_DIR)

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
        insertMediaStore(safe, PRIMARY_RELATIVE_DIR)?.let { uri ->
            activeRelativeDir = PRIMARY_RELATIVE_DIR
            return uri
        }
        try {
            val dir = primaryPublicDir()
            if (dir.exists() || dir.mkdirs()) {
                val directFile = File(dir, safe)
                if (directFile.exists()) directFile.delete()
                if (directFile.createNewFile() && directFile.canWrite()) {
                    activeRelativeDir = PRIMARY_RELATIVE_DIR
                    Log.i(TAG, "Using direct output path ${directFile.absolutePath}")
                    return Uri.fromFile(directFile)
                }
            }
        } catch (e: Exception) {
            Log.w(TAG, "Direct file creation under $PRIMARY_RELATIVE_DIR failed for $safe: ${e.message}")
        }
        insertMediaStore(safe, FALLBACK_RELATIVE_DIR)?.let { uri ->
            activeRelativeDir = FALLBACK_RELATIVE_DIR
            Log.w(TAG, "Falling back to MediaStore $FALLBACK_RELATIVE_DIR for $safe")
            return uri
        }
        return null
    }

    private fun insertMediaStore(safeName: String, relDir: String): Uri? {
        val values = ContentValues().apply {
            put(MediaStore.Video.Media.DISPLAY_NAME, safeName)
            put(MediaStore.Video.Media.MIME_TYPE, "video/mp4")
            put(MediaStore.Video.Media.RELATIVE_PATH, relDir)
            put(MediaStore.Video.Media.IS_PENDING, 1)
        }
        return try {
            context.contentResolver.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, values)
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
                    put(MediaStore.Video.Media.IS_PENDING, 0)
                }
                context.contentResolver.update(uri, values, null, null)
            } else {
                context.contentResolver.delete(uri, null, null)
            }
        } catch (e: Exception) {
            Log.e(TAG, "finishMediaStoreEntry($commit) failed", e)
        }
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
            uri
        } catch (e: Exception) {
            Log.e(TAG, "publishToGallery failed for ${src.name}", e)
            finishMediaStoreEntry(uri, false)
            null
        }
    }

    fun displayPath(name: String): String {
        val safe = name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        findMediaStoreMatch(safe)?.let { (_, relPath) ->
            val dir = relPath.trimEnd('/')
            return if (dir.isNotEmpty()) "$dir/$safe" else "$PRIMARY_RELATIVE_DIR/$safe"
        }
        val direct = File(primaryPublicDir(), safe)
        if (direct.exists()) return direct.absolutePath
        return fileFor(safe).absolutePath
    }

    fun delete(name: String) {
        val safe = name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        val f = fileFor(safe)
        if (f.exists()) f.delete()
        val direct = File(primaryPublicDir(), safe)
        if (direct.exists()) direct.delete()
        findMediaStoreMatch(safe)?.let { (id, _) ->
            try {
                val uri = ContentUris.withAppendedId(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, id)
                context.contentResolver.delete(uri, null, null)
            } catch (e: Exception) {
                Log.e(TAG, "delete MediaStore row failed for $safe", e)
            }
        }
    }

    fun listJson(): String {
        val byName = LinkedHashMap<String, Pair<Long, Long>>() // name -> (size, modifiedSec)

        try {
            val projection = arrayOf(
                MediaStore.Video.Media._ID,
                MediaStore.Video.Media.DISPLAY_NAME,
                MediaStore.Video.Media.SIZE,
                MediaStore.Video.Media.DATE_MODIFIED
            )
            val sel = "${MediaStore.Video.Media.RELATIVE_PATH} LIKE ? OR ${MediaStore.Video.Media.RELATIVE_PATH} LIKE ?"
            val args = arrayOf("$PRIMARY_RELATIVE_DIR%", "$FALLBACK_RELATIVE_DIR%")
            context.contentResolver.query(
                MediaStore.Video.Media.EXTERNAL_CONTENT_URI,
                projection,
                sel,
                args,
                "${MediaStore.Video.Media.DATE_MODIFIED} DESC"
            )?.use { c ->
                val nameCol = c.getColumnIndexOrThrow(MediaStore.Video.Media.DISPLAY_NAME)
                val sizeCol = c.getColumnIndexOrThrow(MediaStore.Video.Media.SIZE)
                val dateCol = c.getColumnIndexOrThrow(MediaStore.Video.Media.DATE_MODIFIED)
                while (c.moveToNext()) {
                    val n = c.getString(nameCol) ?: continue
                    if (!n.endsWith(".mp4")) continue
                    val sz = c.getLong(sizeCol)
                    val dt = c.getLong(dateCol)
                    if (sz > 0L) byName[n] = Pair(sz, dt)
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "query MediaStore failed", e)
        }

        primaryPublicDir().listFiles { f -> f.isFile && f.name.endsWith(".mp4") }?.forEach { f ->
            if (!byName.containsKey(f.name) && f.length() > 0L) {
                byName[f.name] = Pair(f.length(), f.lastModified() / 1000L)
            }
        }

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

    private fun findMediaStoreMatch(safeName: String): Pair<Long, String>? {
        return try {
            val projection = arrayOf(
                MediaStore.Video.Media._ID,
                MediaStore.Video.Media.RELATIVE_PATH
            )
            val sel = "(${MediaStore.Video.Media.RELATIVE_PATH} LIKE ? OR ${MediaStore.Video.Media.RELATIVE_PATH} LIKE ?) AND ${MediaStore.Video.Media.DISPLAY_NAME} = ?"
            val args = arrayOf("$PRIMARY_RELATIVE_DIR%", "$FALLBACK_RELATIVE_DIR%", safeName)
            context.contentResolver.query(
                MediaStore.Video.Media.EXTERNAL_CONTENT_URI,
                projection,
                sel,
                args,
                null
            )?.use { c ->
                if (c.moveToFirst()) {
                    val id = c.getLong(0)
                    val rel = c.getString(1) ?: PRIMARY_RELATIVE_DIR
                    Pair(id, rel)
                } else {
                    null
                }
            }
        } catch (_: Exception) {
            null
        }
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

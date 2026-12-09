package com.mabur.quest

import android.content.Context
import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference

class DroneOtaManager(
    private val context: Context,
    private val onCheckState: (String) -> Unit,
    private val onDownloadState: (String) -> Unit,
    private val onReadyToFlash: (filePath: String, sha256Hex: String, targetVersion: String) -> Unit
) {
    companion object {
        private const val TAG = "mabur_ota"
        private const val DRONE_API = "https://api.github.com/repos/gilankpam/mabur"
        /** "v0.4" for "v0.4.0"; null when there is no paired release. */
        fun minorOf(tag: String): String? =
            Regex("^(v\\d+\\.\\d+)\\.\\d+$").find(tag)?.groupValues?.get(1)

        private val STABLE_MINOR = minorOf(BuildConfig.DRONE_PAIR)
        private val SEMVER_RE = Regex("^v(\\d+)\\.(\\d+)\\.(\\d+)$")
        private val SHA256_RE = Regex("\\b([0-9a-fA-F]{64})\\b")
    }

    private val executor = Executors.newCachedThreadPool()
    private val cancelRequested = AtomicBoolean(false)
    private val busy = AtomicBoolean(false)
    private val activeConn = AtomicReference<HttpURLConnection?>(null)

    fun checkRelease(channel: String, board: String, currentVersion: String) {
        val ch = if (channel == "snapshot") "snapshot" else "stable"
        val cleanBoard = board.trim()
        Log.i(TAG, "checkRelease(channel=$ch, board=$cleanBoard, cur=$currentVersion)")
        emitCheck(checking = true, channel = ch, release = null, error = null)
        executor.execute {
            if (cleanBoard.isEmpty()) {
                emitCheck(
                    checking = false,
                    channel = ch,
                    release = null,
                    error = "Drone board unknown — connect and wait for drone identity"
                )
                return@execute
            }
            try {
                if (ch == "snapshot") {
                    val relObj = fetchJsonObject("$DRONE_API/releases/tags/snapshot")
                    val assets = relObj.optJSONArray("assets") ?: JSONArray()
                    val found = findDroneAsset(assets, cleanBoard, expectedTag = null)
                    if (found == null) {
                        emitCheck(
                            checking = false,
                            channel = ch,
                            release = null,
                            error = "No drone snapshot build for $cleanBoard"
                        )
                        return@execute
                    }
                    Log.i(TAG, "checkRelease found snapshot ${found.version} (${found.size} bytes)")
                    val releaseJson = JSONObject()
                        .put("version", found.version)
                        .put("url", found.url)
                        .put("sha256Url", found.shaUrl)
                        .put("size", found.size)
                        .put("changelog", parseChangelog(relObj.optString("body", "")))
                    emitCheck(checking = false, channel = ch, release = releaseJson, error = null)
                } else {
                    val minor = STABLE_MINOR
                    if (minor == null) {
                        emitCheck(
                            checking = false,
                            channel = ch,
                            release = null,
                            error = "this build's contract has no drone release yet — use Snapshot"
                        )
                        return@execute
                    }
                    val cur = SEMVER_RE.matchEntire(currentVersion.trim())?.groupValues
                    val curMinor = cur?.let { "v${it[1]}.${it[2]}" }
                    if (curMinor != null && isSemverNewer("$minor.0", "$curMinor.0")) {
                        emitCheck(
                            checking = false,
                            channel = ch,
                            release = null,
                            error = "drone is newer than this app supports — update the app first"
                        )
                        return@execute
                    }
                    val listArr = fetchJsonArray("$DRONE_API/releases?per_page=100")
                    var bestTag: String? = null
                    for (i in 0 until listArr.length()) {
                        val rel = listArr.optJSONObject(i) ?: continue
                        if (rel.optBoolean("draft", false)) continue
                        val tag = rel.optString("tag_name", "")
                        if (!tag.startsWith("$minor.") || !SEMVER_RE.matches(tag)) continue
                        if (bestTag == null || isSemverNewer(bestTag, tag)) {
                            bestTag = tag
                        }
                    }
                    if (bestTag == null) {
                        emitCheck(
                            checking = false,
                            channel = ch,
                            release = null,
                            error = "No drone release found for $minor"
                        )
                        return@execute
                    }
                    val relObj = fetchJsonObject("$DRONE_API/releases/tags/$bestTag")
                    val assets = relObj.optJSONArray("assets") ?: JSONArray()
                    val found = findDroneAsset(assets, cleanBoard, expectedTag = bestTag)
                    if (found == null) {
                        emitCheck(
                            checking = false,
                            channel = ch,
                            release = null,
                            error = "No drone build for $cleanBoard in $bestTag"
                        )
                        return@execute
                    }
                    Log.i(TAG, "checkRelease found stable ${found.version} (${found.size} bytes)")
                    val releaseJson = JSONObject()
                        .put("version", found.version)
                        .put("url", found.url)
                        .put("sha256Url", found.shaUrl)
                        .put("size", found.size)
                        .put("changelog", parseChangelog(relObj.optString("body", "")))
                    emitCheck(checking = false, channel = ch, release = releaseJson, error = null)
                }
            } catch (t: Throwable) {
                Log.w(TAG, "checkRelease($ch, $cleanBoard, $currentVersion) failed", t)
                emitCheck(
                    checking = false,
                    channel = ch,
                    release = null,
                    error = mapThrowable(t)
                )
            }
        }
    }

    fun startDownloadAndVerify(binaryUrl: String, sha256Url: String, targetVersion: String) {
        Log.i(TAG, "startDownloadAndVerify(target=$targetVersion, url=$binaryUrl)")
        if (!busy.compareAndSet(false, true)) {
            Log.w(TAG, "startDownloadAndVerify rejected: already running")
            emitDownload(
                state = "error",
                done = 0L,
                total = 0L,
                targetVersion = targetVersion,
                message = "A firmware download is already running"
            )
            return
        }
        cancelRequested.set(false)
        emitDownload("downloading", 0L, 0L, targetVersion, "")
        executor.execute {
            val dir = File(context.cacheDir, "drone_ota").apply { mkdirs() }
            val binFile = File(dir, "maburd")
            try {
                downloadToFile(binaryUrl, binFile) { done, total ->
                    emitDownload("downloading", done, total, targetVersion, "")
                }
                checkCancelled()
                Log.i(TAG, "downloaded ${binFile.length()} bytes -> ${binFile.absolutePath}")

                emitDownload("verifying", binFile.length(), binFile.length(), targetVersion, "")
                val wantSha = if (sha256Url.isNotBlank()) {
                    parseSha256(fetchText(sha256Url))
                } else {
                    parseSha256(fetchText("$binaryUrl.sha256"))
                } ?: throw IllegalStateException("Invalid SHA-256 file from release")

                checkCancelled()
                val haveSha = sha256File(binFile)
                if (!haveSha.equals(wantSha, ignoreCase = true)) {
                    binFile.delete()
                    Log.w(TAG, "SHA-256 mismatch: want=$wantSha have=$haveSha")
                    emitDownload(
                        "error",
                        0L,
                        0L,
                        targetVersion,
                        "Checksum mismatch (downloaded file damaged)"
                    )
                    return@execute
                }

                Log.i(TAG, "verified SHA-256=$haveSha, handing off to native OTA")
                emitDownload("starting", binFile.length(), binFile.length(), targetVersion, "")
                onReadyToFlash(binFile.absolutePath, haveSha, targetVersion)
            } catch (_: CancelledException) {
                binFile.delete()
                Log.i(TAG, "download cancelled")
                emitDownload("idle", 0L, 0L, targetVersion, "")
            } catch (t: Throwable) {
                binFile.delete()
                Log.w(TAG, "startDownloadAndVerify failed", t)
                emitDownload("error", 0L, 0L, targetVersion, mapThrowable(t))
            } finally {
                busy.set(false)
            }
        }
    }

    fun cancel() {
        cancelRequested.set(true)
        activeConn.getAndSet(null)?.disconnect()
    }

    fun shutdown() {
        cancel()
        executor.shutdownNow()
    }

    private class CancelledException : RuntimeException("cancelled")

    private data class DroneAsset(
        val version: String,
        val url: String,
        val shaUrl: String,
        val size: Long
    )

    private fun checkCancelled() {
        if (cancelRequested.get()) throw CancelledException()
    }

    private fun findDroneAsset(
        assets: JSONArray,
        board: String,
        expectedTag: String?
    ): DroneAsset? {
        val prefixedSuffix = "-$board-maburd"
        val bareName = "$board-maburd"
        val shaUrls = HashMap<String, String>()
        for (i in 0 until assets.length()) {
            val a = assets.optJSONObject(i) ?: continue
            val name = a.optString("name", "")
            val url = a.optString("browser_download_url", "")
            if (name.endsWith(".sha256") && url.isNotEmpty()) {
                shaUrls[name.removeSuffix(".sha256")] = url
            }
        }

        for (i in 0 until assets.length()) {
            val a = assets.optJSONObject(i) ?: continue
            val name = a.optString("name", "")
            val url = a.optString("browser_download_url", "")
            if (name.startsWith("mabur-") && name.endsWith(prefixedSuffix) && url.isNotEmpty()) {
                val ver = name.removePrefix("mabur-").removeSuffix(prefixedSuffix)
                val sha = shaUrls[name] ?: "$url.sha256"
                return DroneAsset(ver, url, sha, a.optLong("size", 0L))
            }
        }
        if (expectedTag != null) {
            for (i in 0 until assets.length()) {
                val a = assets.optJSONObject(i) ?: continue
                val name = a.optString("name", "")
                val url = a.optString("browser_download_url", "")
                if (name == bareName && url.isNotEmpty()) {
                    val sha = shaUrls[name] ?: "$url.sha256"
                    return DroneAsset(expectedTag, url, sha, a.optLong("size", 0L))
                }
            }
        }
        return null
    }

    private fun parseChangelog(body: String): JSONArray {
        val out = JSONArray()
        for (raw in body.lines()) {
            val line = raw.trim()
            if (line.startsWith("- ")) {
                val clean = line.removePrefix("- ")
                    .replace("**", "")
                    .replace("`", "")
                    .trim()
                if (clean.isNotEmpty()) {
                    val clipped = if (clean.length > 110) clean.substring(0, 107).trimEnd() + "…" else clean
                    out.put(clipped)
                }
                if (out.length() >= 3) break
            }
        }
        return out
    }

    private fun isSemverNewer(cur: String, next: String): Boolean {
        val a = SEMVER_RE.matchEntire(cur)?.groupValues ?: return false
        val b = SEMVER_RE.matchEntire(next)?.groupValues ?: return false
        for (i in 1..3) {
            val av = a[i].toInt()
            val bv = b[i].toInt()
            if (av != bv) return bv > av
        }
        return false
    }

    private fun parseSha256(text: String): String? =
        SHA256_RE.find(text)?.groupValues?.get(1)?.lowercase()

    private fun sha256File(file: File): String {
        val md = MessageDigest.getInstance("SHA-256")
        file.inputStream().use { input ->
            val buf = ByteArray(16384)
            while (true) {
                checkCancelled()
                val n = input.read(buf)
                if (n <= 0) break
                md.update(buf, 0, n)
            }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    private fun openGet(urlStr: String, accept: String?): HttpURLConnection {
        var curUrl = urlStr
        for (hop in 0..5) {
            checkCancelled()
            val conn = (URL(curUrl).openConnection() as HttpURLConnection).apply {
                requestMethod = "GET"
                instanceFollowRedirects = false
                connectTimeout = 15000
                readTimeout = 30000
                setRequestProperty("User-Agent", "MaburXR-Quest")
                if (accept != null) setRequestProperty("Accept", accept)
            }
            activeConn.set(conn)
            val code = conn.responseCode
            if (code in 301..303 || code == 307 || code == 308) {
                val loc = conn.getHeaderField("Location")
                conn.disconnect()
                activeConn.compareAndSet(conn, null)
                if (loc.isNullOrBlank()) throw IllegalStateException("HTTP $code redirect missing Location")
                curUrl = URL(URL(curUrl), loc).toString()
                continue
            }
            if (code != 200) {
                conn.disconnect()
                activeConn.compareAndSet(conn, null)
                throw HttpCodeException(code)
            }
            return conn
        }
        throw IllegalStateException("Too many redirects")
    }

    private class HttpCodeException(val code: Int) : RuntimeException("HTTP $code")

    private fun fetchText(urlStr: String, accept: String? = null): String {
        val conn = openGet(urlStr, accept)
        try {
            return conn.inputStream.bufferedReader().use { it.readText() }
        } finally {
            conn.disconnect()
            activeConn.compareAndSet(conn, null)
        }
    }

    private fun fetchJsonObject(urlStr: String): JSONObject =
        JSONObject(fetchText(urlStr, "application/vnd.github+json"))

    private fun fetchJsonArray(urlStr: String): JSONArray =
        JSONArray(fetchText(urlStr, "application/vnd.github+json"))

    private fun downloadToFile(urlStr: String, outFile: File, onProgress: (Long, Long) -> Unit) {
        val conn = openGet(urlStr, "application/octet-stream")
        try {
            val total = conn.contentLengthLong.coerceAtLeast(0L)
            var done = 0L
            var lastEmit = 0L
            conn.inputStream.use { input ->
                FileOutputStream(outFile).use { output ->
                    val buf = ByteArray(16384)
                    while (true) {
                        checkCancelled()
                        val n = input.read(buf)
                        if (n <= 0) break
                        output.write(buf, 0, n)
                        done += n
                        val now = System.currentTimeMillis()
                        if (now - lastEmit >= 150L) {
                            lastEmit = now
                            onProgress(done, total)
                        }
                    }
                    output.flush()
                }
            }
            onProgress(done, if (total > 0L) total else done)
        } finally {
            conn.disconnect()
            activeConn.compareAndSet(conn, null)
        }
    }

    private fun mapThrowable(t: Throwable): String {
        if (t is HttpCodeException) {
            return when (t.code) {
                404 -> "Release not found (if snapshot changed, check again)"
                403 -> "GitHub API rate limit reached — try again later"
                else -> "Download failed (HTTP ${t.code})"
            }
        }
        val msg = t.message ?: t.javaClass.simpleName
        if (t is java.net.UnknownHostException || t is java.net.ConnectException) {
            return "No internet connection on Quest"
        }
        if (t is java.net.SocketTimeoutException) {
            return "Network request timed out"
        }
        return msg
    }

    private fun emitCheck(checking: Boolean, channel: String, release: JSONObject?, error: String?) {
        val obj = JSONObject()
            .put("checking", checking)
            .put("channel", channel)
            .put("release", release ?: JSONObject.NULL)
            .put("error", error ?: JSONObject.NULL)
        onCheckState(obj.toString())
    }

    private fun emitDownload(
        state: String,
        done: Long,
        total: Long,
        targetVersion: String,
        message: String
    ) {
        val obj = JSONObject()
            .put("state", state)
            .put("done", done)
            .put("total", total)
            .put("targetVersion", targetVersion)
            .put("message", message)
        onDownloadState(obj.toString())
    }
}

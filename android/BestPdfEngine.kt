package com.bestpdf.engine

import android.content.ComponentCallbacks2
import android.content.Context
import android.content.res.Configuration
import android.graphics.Bitmap
import android.util.LruCache
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.State
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.platform.LocalContext
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.json.JSONArray
import java.io.Closeable
import java.nio.ByteBuffer
import java.util.concurrent.locks.ReentrantReadWriteLock
import kotlin.concurrent.read
import kotlin.concurrent.write

data class PageBox(
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val userUnit: Double,
    val rotate: Int
) {
    val widthPoints: Double get() = kotlin.math.abs(x1 - x0) * userUnit
    val heightPoints: Double get() = kotlin.math.abs(y1 - y0) * userUnit
}

data class TextSpan(
    val text: String,
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val fontSize: Double
)

data class SearchHit(
    val pageIdx: Int,
    val snippet: String,
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double
)

data class OutlineItem(
    val title: String,
    val pageIdx: Int,
    val level: Int
)

data class Annotation(
    val subtype: String,
    val author: String,
    val contents: String,
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val r: Float,
    val g: Float,
    val b: Float
)

data class PdfTileKey(
    val pageIdx: Int,
    val width: Int,
    val height: Int,
    val useViewport: Boolean = false,
    val vx0: Double = 0.0,
    val vy0: Double = 0.0,
    val vx1: Double = 1.0,
    val vy1: Double = 1.0
)

/**
 * Thread-safe Kotlin wrapper around libbestpdf_jni.so.
 * Renders directly into caller-owned direct ByteBuffers without Java heap copies.
 */
class BestPdfEngine private constructor(private var handle: Long) : Closeable {

    private val lock = ReentrantReadWriteLock()

    val isClosed: Boolean
        get() = lock.read { handle == 0L }

    val pageCount: Int
        get() = lock.read {
            check(handle != 0L) { "BestPdfEngine is closed" }
            nativePageCount(handle)
        }

    fun pageBox(pageIdx: Int): PageBox = lock.read {
        check(handle != 0L) { "BestPdfEngine is closed" }
        val raw = nativePageBox(handle, pageIdx)
            ?: throw IllegalArgumentException("Failed to read pageBox for page $pageIdx")
        require(raw.size >= 6) { "Invalid pageBox array length ${raw.size}" }
        PageBox(
            x0 = raw[0],
            y0 = raw[1],
            x1 = raw[2],
            y1 = raw[3],
            userUnit = raw[4],
            rotate = raw[5].toInt()
        )
    }

    /**
     * Zero-copy render into a direct ByteBuffer (must have capacity >= width * height * 4 bytes,
     * RGBA8888 pixel order).
     */
    fun renderIntoBuffer(
        pageIdx: Int,
        width: Int,
        height: Int,
        rgbaOut: ByteBuffer,
        useViewport: Boolean = false,
        vx0: Double = 0.0,
        vy0: Double = 0.0,
        vx1: Double = 1.0,
        vy1: Double = 1.0
    ): Boolean = lock.read {
        check(handle != 0L) { "BestPdfEngine is closed" }
        require(width > 0 && height > 0) { "Tile dimensions must be positive: ${width}x${height}" }
        require(rgbaOut.isDirect) { "rgbaOut must be a direct ByteBuffer for zero-copy rendering" }
        val requiredBytes = width.toLong() * height.toLong() * 4L
        require(rgbaOut.capacity().toLong() >= requiredBytes) {
            "Direct ByteBuffer capacity ${rgbaOut.capacity()} < required $requiredBytes"
        }
        val rc = nativeRenderTile(
            handle, pageIdx, width, height,
            useViewport, vx0, vy0, vx1, vy1,
            rgbaOut
        )
        rc == 0
    }

    /**
     * Renders a page or viewport tile into an ARGB_8888 Android Bitmap via a direct ByteBuffer.
     */
    fun renderBitmap(
        pageIdx: Int,
        width: Int,
        height: Int,
        scratchBuffer: ByteBuffer? = null,
        reusableBitmap: Bitmap? = null,
        useViewport: Boolean = false,
        vx0: Double = 0.0,
        vy0: Double = 0.0,
        vx1: Double = 1.0,
        vy1: Double = 1.0
    ): Bitmap {
        val needed = width * height * 4
        val buf = if (scratchBuffer != null && scratchBuffer.isDirect && scratchBuffer.capacity() >= needed) {
            scratchBuffer
        } else {
            ByteBuffer.allocateDirect(needed)
        }
        buf.clear()
        buf.limit(needed)

        val ok = renderIntoBuffer(pageIdx, width, height, buf, useViewport, vx0, vy0, vx1, vy1)
        check(ok) { "nativeRenderTile failed for page $pageIdx (${width}x${height})" }

        val bitmap = if (
            reusableBitmap != null &&
            !reusableBitmap.isRecycled &&
            reusableBitmap.isMutable &&
            reusableBitmap.width == width &&
            reusableBitmap.height == height &&
            reusableBitmap.config == Bitmap.Config.ARGB_8888
        ) {
            reusableBitmap
        } else {
            Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        }

        buf.position(0)
        buf.limit(needed)
        bitmap.copyPixelsFromBuffer(buf)
        return bitmap
    }

    fun extractText(pageIdx: Int): List<TextSpan> {
        val json = lock.read {
            check(handle != 0L) { "BestPdfEngine is closed" }
            nativeExtractText(handle, pageIdx) ?: return emptyList()
        }
        val arr = JSONArray(json)
        val out = ArrayList<TextSpan>(arr.length())
        for (i in 0 until arr.length()) {
            val o = arr.getJSONObject(i)
            out.add(
                TextSpan(
                    text = o.optString("text", ""),
                    x0 = o.optDouble("x0", 0.0),
                    y0 = o.optDouble("y0", 0.0),
                    x1 = o.optDouble("x1", 0.0),
                    y1 = o.optDouble("y1", 0.0),
                    fontSize = o.optDouble("fontSize", 0.0)
                )
            )
        }
        return out
    }

    fun search(query: String, maxHits: Int = 200): List<SearchHit> {
        if (query.isEmpty() || maxHits <= 0) return emptyList()
        val json = lock.read {
            check(handle != 0L) { "BestPdfEngine is closed" }
            nativeSearch(handle, query, maxHits) ?: return emptyList()
        }
        val arr = JSONArray(json)
        val out = ArrayList<SearchHit>(arr.length())
        for (i in 0 until arr.length()) {
            val o = arr.getJSONObject(i)
            out.add(
                SearchHit(
                    pageIdx = o.optInt("pageIdx", -1),
                    snippet = o.optString("snippet", ""),
                    x0 = o.optDouble("x0", 0.0),
                    y0 = o.optDouble("y0", 0.0),
                    x1 = o.optDouble("x1", 0.0),
                    y1 = o.optDouble("y1", 0.0)
                )
            )
        }
        return out
    }

    fun getOutlines(maxItems: Int = 512): List<OutlineItem> {
        if (maxItems <= 0) return emptyList()
        val json = lock.read {
            check(handle != 0L) { "BestPdfEngine is closed" }
            nativeGetOutlines(handle, maxItems) ?: return emptyList()
        }
        val arr = JSONArray(json)
        val out = ArrayList<OutlineItem>(arr.length())
        for (i in 0 until arr.length()) {
            val o = arr.getJSONObject(i)
            out.add(
                OutlineItem(
                    title = o.optString("title", ""),
                    pageIdx = o.optInt("pageIdx", -1),
                    level = o.optInt("level", 0)
                )
            )
        }
        return out
    }

    fun getAnnotations(pageIdx: Int): List<Annotation> {
        val json = lock.read {
            check(handle != 0L) { "BestPdfEngine is closed" }
            nativeGetAnnotations(handle, pageIdx) ?: return emptyList()
        }
        val arr = JSONArray(json)
        val out = ArrayList<Annotation>(arr.length())
        for (i in 0 until arr.length()) {
            val o = arr.getJSONObject(i)
            val c = o.optJSONArray("color")
            out.add(
                Annotation(
                    subtype = o.optString("subtype", ""),
                    author = o.optString("author", ""),
                    contents = o.optString("contents", ""),
                    x0 = o.optDouble("x0", 0.0),
                    y0 = o.optDouble("y0", 0.0),
                    x1 = o.optDouble("x1", 0.0),
                    y1 = o.optDouble("y1", 0.0),
                    r = c?.optDouble(0, 1.0)?.toFloat() ?: 1.0f,
                    g = c?.optDouble(1, 1.0)?.toFloat() ?: 1.0f,
                    b = c?.optDouble(2, 0.0)?.toFloat() ?: 0.0f
                )
            )
        }
        return out
    }

    override fun close() {
        lock.write {
            val h = handle
            if (h != 0L) {
                handle = 0L
                nativeClose(h)
            }
        }
    }

    companion object {
        init {
            System.loadLibrary("bestpdf_jni")
        }

        fun open(path: String): BestPdfEngine {
            val h = nativeOpenFile(path)
            check(h != 0L) { "Failed to open PDF file: $path" }
            return BestPdfEngine(h)
        }

        @JvmStatic
        private external fun nativeOpenFile(path: String): Long

        @JvmStatic
        private external fun nativeClose(handle: Long)

        @JvmStatic
        private external fun nativePageCount(handle: Long): Int

        @JvmStatic
        private external fun nativePageBox(handle: Long, pageIdx: Int): DoubleArray?

        @JvmStatic
        private external fun nativeRenderTile(
            handle: Long,
            pageIdx: Int,
            w: Int,
            h: Int,
            useViewport: Boolean,
            vx0: Double,
            vy0: Double,
            vx1: Double,
            vy1: Double,
            rgbaOut: ByteBuffer
        ): Int

        @JvmStatic
        private external fun nativeExtractText(handle: Long, pageIdx: Int): String?

        @JvmStatic
        private external fun nativeSearch(handle: Long, query: String, maxHits: Int): String?

        @JvmStatic
        private external fun nativeGetOutlines(handle: Long, maxItems: Int): String?

        @JvmStatic
        private external fun nativeGetAnnotations(handle: Long, pageIdx: Int): String?
    }
}

/**
 * Bounded Bitmap tile cache with reusable direct ByteBuffer scratch pool and
 * aggressive background eviction to keep background PSS strictly < 99 MiB.
 */
class PdfTileCache(
    maxBytes: Int = DEFAULT_FOREGROUND_BUDGET_BYTES,
    private val maxScratchBuffers: Int = 4
) : ComponentCallbacks2 {

    private val lru = object : LruCache<PdfTileKey, Bitmap>(maxBytes) {
        override fun sizeOf(key: PdfTileKey, value: Bitmap): Int = value.allocationByteCount

        override fun entryRemoved(
            evicted: Boolean,
            key: PdfTileKey,
            oldValue: Bitmap,
            newValue: Bitmap?
        ) {
            if (evicted && oldValue != newValue && !oldValue.isRecycled) {
                oldValue.recycle()
            }
        }
    }

    private val poolLock = Any()
    private val scratchPool = ArrayList<ByteBuffer>(maxScratchBuffers)

    fun get(key: PdfTileKey): Bitmap? = lru.get(key)

    fun getOrRender(engine: BestPdfEngine, key: PdfTileKey): Bitmap {
        lru.get(key)?.let { cached ->
            if (!cached.isRecycled) return cached
            lru.remove(key)
        }

        val needed = key.width * key.height * 4
        val scratch = acquireScratchBuffer(needed)
        val bmp = try {
            engine.renderBitmap(
                pageIdx = key.pageIdx,
                width = key.width,
                height = key.height,
                scratchBuffer = scratch,
                useViewport = key.useViewport,
                vx0 = key.vx0,
                vy0 = key.vy0,
                vx1 = key.vx1,
                vy1 = key.vy1
            )
        } finally {
            releaseScratchBuffer(scratch)
        }

        lru.put(key, bmp)
        return bmp
    }

    /**
     * Evicts all cached tile Bitmaps and releases direct ByteBuffer scratch memory
     * when the app moves to background so RSS/PSS stays well under 99 MiB.
     */
    fun evictForBackground() {
        lru.evictAll()
        synchronized(poolLock) {
            scratchPool.clear()
        }
    }

    override fun onTrimMemory(level: Int) {
        when {
            level >= ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN -> evictForBackground()
            level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW -> {
                lru.trimToSize(lru.maxSize() / 4)
            }
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) = Unit

    @Deprecated("Deprecated in Java")
    override fun onLowMemory() {
        evictForBackground()
    }

    private fun acquireScratchBuffer(minBytes: Int): ByteBuffer {
        synchronized(poolLock) {
            for (i in scratchPool.indices.reversed()) {
                val b = scratchPool[i]
                if (b.capacity() >= minBytes) {
                    scratchPool.removeAt(i)
                    b.clear()
                    return b
                }
            }
            if (scratchPool.isNotEmpty()) {
                scratchPool.removeAt(0)
            }
        }
        return ByteBuffer.allocateDirect(minBytes)
    }

    private fun releaseScratchBuffer(buf: ByteBuffer) {
        synchronized(poolLock) {
            if (scratchPool.size < maxScratchBuffers) {
                buf.clear()
                scratchPool.add(buf)
            }
        }
    }

    companion object {
        const val DEFAULT_FOREGROUND_BUDGET_BYTES: Int = 24 * 1024 * 1024
    }
}

/**
 * Remembers a [PdfTileCache] wired into Application [ComponentCallbacks2] so
 * background memory trim events automatically evict cached page tiles.
 */
@Composable
fun rememberPdfTileCache(
    maxBytes: Int = PdfTileCache.DEFAULT_FOREGROUND_BUDGET_BYTES
): PdfTileCache {
    val context = LocalContext.current.applicationContext
    val cache = remember(maxBytes) { PdfTileCache(maxBytes = maxBytes) }
    DisposableEffect(context, cache) {
        context.registerComponentCallbacks(cache)
        onDispose {
            context.unregisterComponentCallbacks(cache)
            cache.evictForBackground()
        }
    }
    return cache
}

/**
 * Asynchronously renders a PDF tile off the main thread and exposes it as an [ImageBitmap]
 * for Jetpack Compose UIs.
 */
@Composable
fun rememberPdfTileImage(
    engine: BestPdfEngine,
    cache: PdfTileCache,
    key: PdfTileKey
): State<ImageBitmap?> {
    val imageState = remember(engine, key) {
        val cached = cache.get(key)?.takeIf { !it.isRecycled }?.asImageBitmap()
        mutableStateOf(cached)
    }

    LaunchedEffect(engine, cache, key) {
        if (imageState.value != null) return@LaunchedEffect
        val bitmap = withContext(Dispatchers.Default) {
            if (engine.isClosed) null else cache.getOrRender(engine, key)
        }
        if (bitmap != null && !bitmap.isRecycled) {
            imageState.value = bitmap.asImageBitmap()
        }
    }

    return imageState
}

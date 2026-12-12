package fr.fluxomt.android.send

import android.content.Context
import android.graphics.PixelFormat
import android.graphics.Point
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.ImageReader
import android.media.projection.MediaProjection
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.util.Log
import android.view.Display
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Capture de l'écran de l'appareil (MediaProjection). Android ne livre une image que quand l'écran
 * change : la dernière est gardée, et [onFrame] est appelé à cadence fixe (comme FluxOMT Windows,
 * un écran immobile reste un flux régulier). Suit la rotation de l'écran.
 */
class ScreenCapture(
    context: Context,
    private val projection: MediaProjection,
    private val targetShortSide: Int,
    private val fps: Int,
    private val onFrame: (rgba: ByteBuffer, rowStride: Int, width: Int, height: Int, bootNs: Long) -> Unit,
    private val onStopped: () -> Unit,
) {
    private val displays = context.getSystemService(DisplayManager::class.java)
    private val density = context.resources.displayMetrics.densityDpi
    private val thread = HandlerThread("Écran").apply { start(); priority = Thread.MAX_PRIORITY }
    private val handler = Handler(thread.looper)
    private var display: VirtualDisplay? = null
    private var reader: ImageReader? = null
    @Volatile private var running = false

    @Volatile var width = 0; private set
    @Volatile var height = 0; private set

    // dernière image reçue, copiée (l'Image d'Android est rendue tout de suite)
    private var frame: ByteBuffer? = null
    private var frameStride = 0
    private var hasFrame = false
    private var next = 0L
    private var frameIndex = 0L
    private var lastSizeCheck = 0L

    private val callback = object : MediaProjection.Callback() {
        override fun onStop() {
            Log.i(TAG, "capture arrêtée par Android")
            handler.post { release() }
            onStopped()
        }
    }

    fun start() {
        running = true
        projection.registerCallback(callback, handler)
        handler.post {
            val (w, h) = outputSize()
            val r = newReader(w, h)
            display = projection.createVirtualDisplay("FluxOMT", w, h, densityFor(w), DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                r.surface, null, handler)
            next = SystemClock.elapsedRealtimeNanos()
            handler.post(tick)
        }
    }

    /** Taille envoyée : celle de l'écran, côté court ramené à [targetShortSide], dimensions paires. */
    private fun outputSize(): Pair<Int, Int> {
        val p = Point()
        @Suppress("DEPRECATION")
        displays.getDisplay(Display.DEFAULT_DISPLAY).getRealSize(p)
        val short = minOf(p.x, p.y)
        val scale = minOf(1f, targetShortSide.toFloat() / short)
        return (((p.x * scale).toInt() + 1) and 1.inv()) to (((p.y * scale).toInt() + 1) and 1.inv())
    }

    private fun densityFor(w: Int): Int {
        val p = Point()
        @Suppress("DEPRECATION")
        displays.getDisplay(Display.DEFAULT_DISPLAY).getRealSize(p)
        return maxOf(1, density * w / maxOf(1, p.x))
    }

    private fun newReader(w: Int, h: Int): ImageReader {
        val r = ImageReader.newInstance(w, h, PixelFormat.RGBA_8888, 3)
        r.setOnImageAvailableListener({ rd ->
            val img = runCatching { rd.acquireLatestImage() }.getOrNull() ?: return@setOnImageAvailableListener
            try {
                val plane = img.planes[0]
                val src = plane.buffer
                val need = src.remaining()
                var f = frame
                if (f == null || f.capacity() < need) { f = ByteBuffer.allocateDirect(need).order(ByteOrder.nativeOrder()); frame = f }
                f.clear()
                f.put(src)
                f.flip()
                frameStride = plane.rowStride
                hasFrame = img.width == width && img.height == height
            } finally {
                img.close()
            }
        }, handler)
        reader = r
        width = w; height = h
        hasFrame = false
        return r
    }

    private val tick = object : Runnable {
        override fun run() {
            if (!running) return
            val now = SystemClock.elapsedRealtimeNanos()
            // rotation de l'écran : nouvelle taille
            if (now - lastSizeCheck > 500_000_000L) {
                lastSizeCheck = now
                val (w, h) = outputSize()
                if (w != width || h != height) {
                    val old = reader
                    val r = newReader(w, h)
                    display?.resize(w, h, densityFor(w))
                    display?.surface = r.surface
                    old?.close()
                }
            }
            val f = frame
            if (hasFrame && f != null) {
                try { onFrame(f, frameStride, width, height, next) } catch (e: Exception) { Log.w(TAG, "image", e) }
            }
            frameIndex++
            // cadence exacte, rattrapée si on a pris du retard
            next += 1_000_000_000L / fps
            val after = SystemClock.elapsedRealtimeNanos()
            if (next < after - 1_000_000_000L / fps) next = after
            handler.postDelayed(this, maxOf(0L, (next - after) / 1_000_000L))
        }
    }

    private fun release() {
        running = false
        handler.removeCallbacks(tick)
        runCatching { display?.release() }
        display = null
        runCatching { reader?.close() }
        reader = null
    }

    fun stop() {
        running = false
        handler.post {
            release()
            runCatching { projection.unregisterCallback(callback) }
            runCatching { projection.stop() }
            thread.quitSafely()
        }
    }

    companion object {
        private const val TAG = "ScreenCapture"
    }
}

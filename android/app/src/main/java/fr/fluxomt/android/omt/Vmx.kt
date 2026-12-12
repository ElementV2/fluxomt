package fr.fluxomt.android.omt

import android.graphics.Bitmap
import java.nio.ByteBuffer

/** Codec VMX (libvmx, compilée par le NDK). Une instance encode ou décode des images d'une seule taille. */
class Vmx(val width: Int, val height: Int, val profile: Int, colorSpace: Int = COLORSPACE_BT709) : AutoCloseable {
    private var handle: Long = nativeCreate(width, height, profile, colorSpace)

    init {
        require(handle != 0L) { "VMX_Create a échoué ($width × $height)" }
    }

    var quality: Int
        get() = nativeGetQuality(handle)
        set(value) = nativeSetQuality(handle, value)

    var threads: Int
        get() = nativeGetThreads(handle)
        set(value) = nativeSetThreads(handle, value)

    /** Encode une image de caméra ; renvoie la longueur écrite dans [out] (0 en cas d'échec). */
    fun encodeYuv(
        y: ByteBuffer, yRow: Int, u: ByteBuffer, v: ByteBuffer, uvRow: Int, uvPixel: Int,
        srcWidth: Int, srcHeight: Int, rotation: Int, out: ByteArray,
    ): Int = nativeEncodeYuv(handle, y, yRow, u, v, uvRow, uvPixel, srcWidth, srcHeight, rotation, out)

    /** Encode une image d'écran RGBA ; renvoie la longueur écrite dans [out] (0 en cas d'échec). */
    fun encodeRgba(rgba: ByteBuffer, rowStride: Int, width: Int, height: Int, out: ByteArray,
                   overlay: Overlay? = null, ox: Int = 0, oy: Int = 0): Int =
        nativeEncodeRgba(handle, rgba, rowStride, width, height, overlay?.handle ?: 0L, ox, oy, out)

    /** Caméra incrustée sur l'écran : la dernière image de la caméra, réduite, posée à l'encodage. */
    class Overlay : AutoCloseable {
        internal var handle = nativeOverlayCreate()
        @Volatile var width = 0; private set
        @Volatile var height = 0; private set

        fun update(y: ByteBuffer, yRow: Int, u: ByteBuffer, v: ByteBuffer, uvRow: Int, uvPixel: Int,
                   srcWidth: Int, srcHeight: Int, rotation: Int, dstWidth: Int, dstHeight: Int) {
            nativeOverlayUpdate(handle, y, yRow, u, v, uvRow, uvPixel, srcWidth, srcHeight, rotation, dstWidth, dstHeight)
            width = dstWidth; height = dstHeight
        }

        fun clear() { nativeOverlayClear(handle); width = 0; height = 0 }

        override fun close() { if (handle != 0L) { nativeOverlayDestroy(handle); handle = 0L } }
    }

    /** Longueur du début du dernier flux encodé qui suffit à l'aperçu au 1/8. */
    fun previewLength(): Int = nativePreviewLength(handle)

    fun decode(data: ByteArray, offset: Int, length: Int, preview: Boolean, into: Bitmap): Boolean =
        nativeDecodeToBitmap(handle, data, offset, length, preview, into)

    override fun close() {
        if (handle != 0L) {
            nativeDestroy(handle)
            handle = 0L
        }
    }

    companion object {
        const val PROFILE_OMT_LQ = 133
        const val PROFILE_OMT_SQ = 166
        const val PROFILE_OMT_HQ = 199
        const val COLORSPACE_BT601 = 601
        const val COLORSPACE_BT709 = 709

        init {
            System.loadLibrary("fluxomt")
        }

        /** Taille de l'aperçu intégré au flux (le 1/8, largeur paire), comme libomtnet. */
        fun previewSize(width: Int, height: Int, interlaced: Boolean = false): Pair<Int, Int> {
            var w = width shr 3
            var h = height shr 3
            if (w % 2 != 0) w++
            if (interlaced && h % 2 != 0) h--
            return w to h
        }

        @JvmStatic private external fun nativeCreate(width: Int, height: Int, profile: Int, colorSpace: Int): Long
        @JvmStatic private external fun nativeDestroy(handle: Long)
        @JvmStatic private external fun nativeSetQuality(handle: Long, q: Int)
        @JvmStatic private external fun nativeGetQuality(handle: Long): Int
        @JvmStatic private external fun nativeGetThreads(handle: Long): Int
        @JvmStatic private external fun nativeSetThreads(handle: Long, n: Int)
        @JvmStatic private external fun nativeEncodeYuv(
            handle: Long, y: ByteBuffer, yRow: Int, u: ByteBuffer, v: ByteBuffer, uvRow: Int, uvPixel: Int,
            srcWidth: Int, srcHeight: Int, rotation: Int, out: ByteArray,
        ): Int
        @JvmStatic private external fun nativeEncodeRgba(handle: Long, rgba: ByteBuffer, rowStride: Int, width: Int, height: Int,
                                                         overlay: Long, ox: Int, oy: Int, out: ByteArray): Int
        @JvmStatic private external fun nativeOverlayCreate(): Long
        @JvmStatic private external fun nativeOverlayDestroy(handle: Long)
        @JvmStatic private external fun nativeOverlayClear(handle: Long)
        @JvmStatic private external fun nativeOverlayUpdate(handle: Long, y: ByteBuffer, yRow: Int, u: ByteBuffer, v: ByteBuffer,
                                                            uvRow: Int, uvPixel: Int, srcWidth: Int, srcHeight: Int, rotation: Int,
                                                            dstWidth: Int, dstHeight: Int)
        @JvmStatic private external fun nativePreviewLength(handle: Long): Int
        @JvmStatic private external fun nativeDecodeToBitmap(
            handle: Long, data: ByteArray, offset: Int, length: Int, preview: Boolean, bitmap: Bitmap,
        ): Boolean
    }
}

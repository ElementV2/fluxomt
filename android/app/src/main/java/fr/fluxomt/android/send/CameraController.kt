package fr.fluxomt.android.send

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.ImageFormat
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.media.Image
import android.media.ImageReader
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.Surface

/** Une caméra de l'appareil, telle que proposée dans la liste « Caméra ». */
data class CameraInfo(val id: String, val label: String, val front: Boolean, val sensorOrientation: Int)

/**
 * Ouvre une caméra en Camera2 et livre ses images YUV_420_888 sur un fil d'encodage. Une surface
 * d'aperçu facultative reçoit les mêmes images (la session est refaite quand elle change).
 */
class CameraController(context: Context, private val onImage: (Image, Long) -> Unit) {
    private val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
    private val cameraThread = HandlerThread("Caméra").apply { start() }
    private val cameraHandler = Handler(cameraThread.looper)
    private val encodeThread = HandlerThread("Encodage").apply { start(); priority = Thread.MAX_PRIORITY }
    private val encodeHandler = Handler(encodeThread.looper)

    private var device: CameraDevice? = null
    private var session: CameraCaptureSession? = null
    private var reader: ImageReader? = null
    @Volatile private var previewSurface: Surface? = null
    val hasPreview: Boolean get() = previewSurface != null
    private var fpsRange: Range<Int>? = null
    private var realtimeTimestamps = false

    @Volatile var current: CameraInfo? = null; private set
    @Volatile var size: Size? = null; private set
    @Volatile var onError: ((String) -> Unit)? = null
    @Volatile var onOpened: (() -> Unit)? = null

    fun cameras(): List<CameraInfo> {
        val list = mutableListOf<CameraInfo>()
        var backs = 0
        var fronts = 0
        for (id in runCatching { manager.cameraIdList.toList() }.getOrDefault(emptyList())) {
            val ch = runCatching { manager.getCameraCharacteristics(id) }.getOrNull() ?: continue
            val facing = ch.get(CameraCharacteristics.LENS_FACING)
            val front = facing == CameraCharacteristics.LENS_FACING_FRONT
            val label = when (facing) {
                CameraCharacteristics.LENS_FACING_FRONT -> if (fronts++ == 0) "Caméra avant" else "Caméra avant $fronts"
                CameraCharacteristics.LENS_FACING_BACK -> if (backs++ == 0) "Caméra arrière" else "Caméra arrière $backs"
                else -> "Caméra externe $id"
            }
            list.add(CameraInfo(id, label, front, ch.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 90))
        }
        return list
    }

    /** Les cadences que la caméra tient (plage fixe [n, n]), parmi 24, 25, 30, 50, 60. */
    fun frameRates(id: String): List<Int> {
        val ch = runCatching { manager.getCameraCharacteristics(id) }.getOrNull() ?: return listOf(30)
        val ranges = ch.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES) ?: return listOf(30)
        return listOf(24, 25, 30, 50, 60).filter { f -> ranges.any { it.upper == f } }.ifEmpty { listOf(30) }
    }

    /** La meilleure taille YUV disponible pour une hauteur visée (16:9 si possible). */
    private fun chooseSize(ch: CameraCharacteristics, targetHeight: Int): Size {
        val map = ch.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)!!
        val sizes = map.getOutputSizes(ImageFormat.YUV_420_888).toList()
        val wide = sizes.filter { it.width * 9 == it.height * 16 }
        val pool = wide.ifEmpty { sizes }
        return pool.filter { it.height <= targetHeight }.maxByOrNull { it.width * it.height }
            ?: pool.minByOrNull { it.width * it.height }!!
    }

    /** Résolutions proposées (hauteurs 16:9) pour cette caméra. */
    fun heights(id: String): List<Int> {
        val ch = runCatching { manager.getCameraCharacteristics(id) }.getOrNull() ?: return listOf(720)
        val map = ch.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: return listOf(720)
        val sizes = map.getOutputSizes(ImageFormat.YUV_420_888)
        return listOf(720, 1080, 1440, 2160).filter { h -> sizes.any { it.height == h && it.width * 9 == h * 16 } }.ifEmpty { listOf(sizes.maxOf { it.height }) }
    }

    @SuppressLint("MissingPermission")
    fun open(camera: CameraInfo, targetHeight: Int, fps: Int) {
        cameraHandler.post {
            closeInternal()
            previewSurface = null       // l'aperçu se rattache quand sa taille suit la nouvelle
            try {
                val ch = manager.getCameraCharacteristics(camera.id)
                val s = chooseSize(ch, targetHeight)
                val ranges = ch.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES) ?: emptyArray()
                fpsRange = ranges.filter { it.upper == fps }.maxByOrNull { it.lower } ?: ranges.maxByOrNull { it.upper }
                realtimeTimestamps = ch.get(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE) ==
                    CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME
                size = s
                current = camera
                val r = ImageReader.newInstance(s.width, s.height, ImageFormat.YUV_420_888, 4)
                r.setOnImageAvailableListener({ rd ->
                    val img = runCatching { rd.acquireLatestImage() }.getOrNull() ?: return@setOnImageAvailableListener
                    try {
                        // Horodatage sur l'horloge « boot » (celle du micro) : les capteurs dont la
                        // source est inconnue datent sur l'horloge monotone, décalée ici.
                        val ts = if (realtimeTimestamps) img.timestamp
                        else img.timestamp + (SystemClock.elapsedRealtimeNanos() - System.nanoTime())
                        onImage(img, ts)
                    } catch (e: Exception) {
                        Log.w(TAG, "image", e)
                    } finally {
                        img.close()
                    }
                }, encodeHandler)
                reader = r
                manager.openCamera(camera.id, object : CameraDevice.StateCallback() {
                    override fun onOpened(d: CameraDevice) {
                        device = d
                        startSession()
                        onOpened?.invoke()
                    }
                    override fun onDisconnected(d: CameraDevice) {
                        d.close()
                        if (device == d) device = null
                        onError?.invoke("La caméra a été prise par une autre application.")
                    }
                    override fun onError(d: CameraDevice, error: Int) {
                        d.close()
                        if (device == d) device = null
                        onError?.invoke(
                            when (error) {
                                ERROR_CAMERA_IN_USE, ERROR_MAX_CAMERAS_IN_USE -> "Caméra déjà utilisée par une autre application."
                                ERROR_CAMERA_DISABLED -> "Caméra désactivée sur cet appareil."
                                else -> "Erreur de la caméra ($error)."
                            }
                        )
                    }
                }, cameraHandler)
            } catch (e: Exception) {
                Log.w(TAG, "ouverture", e)
                onError?.invoke("Impossible d'ouvrir la caméra : ${e.message}")
            }
        }
    }

    fun setPreviewSurface(surface: Surface?) {
        cameraHandler.post {
            if (previewSurface == surface) return@post
            previewSurface = surface
            if (device != null) startSession()
        }
    }

    private fun startSession() {
        val d = device ?: return
        val r = reader ?: return
        runCatching { session?.close() }
        session = null
        val targets = listOfNotNull(r.surface, previewSurface?.takeIf { it.isValid })
        try {
            @Suppress("DEPRECATION")
            d.createCaptureSession(targets, object : CameraCaptureSession.StateCallback() {
                override fun onConfigured(s: CameraCaptureSession) {
                    if (device != d) { s.close(); return }
                    session = s
                    try {
                        val req = d.createCaptureRequest(CameraDevice.TEMPLATE_RECORD)
                        targets.forEach { req.addTarget(it) }
                        fpsRange?.let { req.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, it) }
                        req.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
                        req.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO)
                        s.setRepeatingRequest(req.build(), null, cameraHandler)
                    } catch (e: Exception) {
                        Log.w(TAG, "requête", e)
                    }
                }
                override fun onConfigureFailed(s: CameraCaptureSession) {
                    onError?.invoke("La caméra refuse ce réglage.")
                }
            }, cameraHandler)
        } catch (e: Exception) {
            Log.w(TAG, "session", e)
        }
    }

    private fun closeInternal() {
        runCatching { session?.close() }
        session = null
        runCatching { device?.close() }
        device = null
        // fermé sur le fil d'encodage, une fois l'image en cours rendue
        val r = reader
        reader = null
        if (r != null) encodeHandler.post { runCatching { r.close() } }
        current = null
    }

    fun close() {
        cameraHandler.post { closeInternal() }
    }

    companion object {
        private const val TAG = "CameraController"
    }
}

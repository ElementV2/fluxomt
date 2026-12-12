package fr.fluxomt.android.send

import android.content.Context
import android.media.Image
import android.os.SystemClock
import android.util.Log
import fr.fluxomt.android.BuildConfig
import fr.fluxomt.android.Prefs
import fr.fluxomt.android.omt.Omt
import fr.fluxomt.android.omt.OmtDiscovery
import fr.fluxomt.android.omt.OmtSender
import fr.fluxomt.android.omt.Vmx

/**
 * Le flux envoyé par cet appareil : caméra + micro, encodés et envoyés en OMT. Vit à l'échelle du
 * processus (le service de premier plan le garde en vie quand l'écran s'éteint).
 * Sans récepteur, rien n'est encodé ni envoyé.
 */
object SendEngine {
    private const val TAG = "SendEngine"

    private lateinit var app: Context
    private lateinit var camera: CameraController
    private val mic = MicCapture { planar, samples, bootNs -> onAudio(planar, samples, bootNs) }

    @Volatile var sender: OmtSender? = null; private set
    @Volatile var streaming = false; private set
    @Volatile var startedAt = 0L; private set
    @Volatile var fullName = ""; private set
    @Volatile var tallyProgram = false; private set
    @Volatile var tallyPreview = false; private set
    @Volatile var lastError: String? = null
    /** L'onglet « Envoyer » est à l'écran (sinon la caméra se ferme à l'arrêt du flux). */
    @Volatile var uiActive = false

    // réglages en cours
    @Volatile var displayRotation = 0           // rotation de l'écran, en degrés
    @Volatile private var fpsN = 30
    @Volatile private var quality = 0           // 0 automatique, sinon Omt.QUALITY_*

    // statistiques
    @Volatile var encodeMicros = 0; private set
    @Volatile var outputWidth = 0; private set
    @Volatile var outputHeight = 0; private set
    private var framesSent = 0L
    @Volatile var fps = 0f; private set
    @Volatile var mbps = 0f; private set
    private var statsAt = 0L
    private var statsFrames = 0L
    private var statsBytes = 0L

    private var vmx: Vmx? = null
    private var encoded = ByteArray(0)
    private var originNs = 0L
    private var lastVideoTs = -1L
    private var lastAudioTs = -1L

    var listener: (() -> Unit)? = null

    fun init(context: Context) {
        if (::app.isInitialized) return
        app = context.applicationContext
        camera = CameraController(app) { img, ts -> onImage(img, ts) }
        camera.onError = { msg -> lastError = msg; listener?.invoke() }
        camera.onOpened = { lastError = null; listener?.invoke() }
    }

    val cameraController get() = camera
    val micCapture get() = mic

    fun cameras() = camera.cameras()

    /** Source « écran de l'appareil » dans la liste des sources (à la place d'une caméra). */
    const val SCREEN = "screen"
    fun screenSelected() = Prefs(app).cameraId == SCREEN

    private var screen: ScreenCapture? = null
    private val overlay by lazy { Vmx.Overlay() }
    @Volatile private var overlayCorner = 3
    @Volatile private var overlaySize = 30
    fun applyOverlayLayout(corner: Int, size: Int) { overlayCorner = corner; overlaySize = size }
    val screenActive get() = screen != null

    /** Démarre la capture de l'écran, une fois le service de premier plan lancé (exigence d'Android 14). */
    fun startScreen(projection: android.media.projection.MediaProjection) {
        stopScreen()
        val prefs = Prefs(app)
        fpsN = prefs.fps
        quality = prefs.quality
        val sc = ScreenCapture(app, projection, prefs.height, prefs.fps,
            onFrame = { buf, stride, w, h, ns -> onScreen(buf, stride, w, h, ns) },
            onStopped = { screen = null; lastError = "Le partage de l'écran a été arrêté."; stop(); listener?.invoke() })
        screen = sc
        sc.start()
        // son des applications, mélangé au micro
        mic.projection = projection
        mic.deviceAudio = prefs.deviceAudio
        mic.useMic = prefs.micEnabled
        mic.restart()
        listener?.invoke()
    }

    private fun stopScreen() {
        val had = screen != null
        screen?.stop()
        screen = null
        if (had) { mic.projection = null; mic.restart() }
        overlay.clear()
    }

    /** Ouvre (ou rouvre) la caméra choisie avec les réglages enregistrés. */
    fun openCamera() {
        val prefs = Prefs(app)
        val list = camera.cameras()
        if (prefs.cameraId == SCREEN) {
            // l'écran, avec éventuellement une caméra incrustée
            overlayCorner = prefs.overlayCorner
            overlaySize = prefs.overlaySize
            val over = list.firstOrNull { it.id == prefs.overlayCameraId }
            overlay.clear()
            if (over == null) { camera.close(); return }
            camera.open(over, 720, 30)
            return
        }
        val cam = list.firstOrNull { it.id == prefs.cameraId } ?: list.firstOrNull() ?: run {
            lastError = "Aucune caméra sur cet appareil."; listener?.invoke(); return
        }
        fpsN = prefs.fps
        quality = prefs.quality
        camera.open(cam, prefs.height, prefs.fps)
    }

    fun closeCamera() {
        if (!streaming) camera.close()
    }

    fun applyQuality(q: Int) { quality = q }

    fun startMic() { if (Prefs(app).micEnabled) mic.start() }
    fun stopMic() { if (!streaming) mic.stop() }

    fun start(name: String): Boolean {
        if (streaming) return true
        val machine = deviceName(app)
        fullName = "$machine ($name)"
        val s = try {
            OmtSender(Omt.infoXml("FluxOMT Android", "FluxOMT", BuildConfig.VERSION_NAME))
        } catch (e: Exception) {
            lastError = "Impossible d'ouvrir un port réseau : ${e.message}"
            return false
        }
        s.onTallyChanged = { preview, program -> tallyPreview = preview; tallyProgram = program; listener?.invoke() }
        sender = s
        originNs = SystemClock.elapsedRealtimeNanos() - 1_000_000_000L
        lastVideoTs = -1; lastAudioTs = -1
        framesSent = 0
        statsAt = SystemClock.elapsedRealtime(); statsFrames = 0; statsBytes = 0
        startedAt = SystemClock.elapsedRealtime()
        streaming = true
        OmtDiscovery.get(app).register(fullName, s.port)
        mic.useMic = Prefs(app).micEnabled
        if (mic.useMic) mic.start()
        lastError = null
        listener?.invoke()
        return true
    }

    fun stop() {
        if (!streaming) return
        streaming = false
        stopScreen()
        OmtDiscovery.get(app).unregister()
        sender?.close()
        sender = null
        tallyPreview = false; tallyProgram = false
        fps = 0f; mbps = 0f
        listener?.invoke()
    }

    /** Rotation à appliquer à l'image du capteur pour qu'elle soit droite à l'écran. */
    fun rotationFor(info: CameraInfo?): Int {
        val sensor = info?.sensorOrientation ?: 90
        return if (info?.front == true) (sensor + displayRotation) % 360 else (sensor - displayRotation + 360) % 360
    }

    private fun profileFor(s: OmtSender): Int {
        val q = if (quality != 0) quality else s.suggestedQuality()
        return when (q) {
            Omt.QUALITY_LOW -> Vmx.PROFILE_OMT_LQ
            Omt.QUALITY_HIGH -> Vmx.PROFILE_OMT_HQ
            else -> Vmx.PROFILE_OMT_SQ
        }
    }

    /** Codec à la bonne taille et au bon profil ; garde la qualité atteinte au changement de profil. */
    private fun codecFor(s: OmtSender, w: Int, h: Int): Vmx? {
        val profile = profileFor(s)
        var codec = vmx
        if (codec == null || codec.width != w || codec.height != h || codec.profile != profile) {
            val lastQuality = codec?.quality
            codec?.close()
            vmx = null
            codec = try { Vmx(w, h, profile, Vmx.COLORSPACE_BT709) } catch (e: Exception) { Log.w(TAG, "codec", e); return null }
            if (lastQuality != null && lastQuality > 0) codec.quality = lastQuality
            vmx = codec
            encoded = ByteArray(maxOf(w * h * 2, 1 shl 20))
        }
        return codec
    }

    private fun sendEncoded(s: OmtSender, codec: Vmx, len: Int, t0: Long, w: Int, h: Int, bootNs: Long) {
        if (len <= 0) return
        val previewLen = codec.previewLength()
        val us = ((System.nanoTime() - t0) / 1000).toInt()
        encodeMicros = if (encodeMicros == 0) us else (encodeMicros * 7 + us) / 8
        var ts = (bootNs - originNs) / 100
        if (ts <= lastVideoTs) ts = lastVideoTs + 1
        lastVideoTs = ts
        outputWidth = w; outputHeight = h
        if (s.sendVideo(encoded, len, previewLen, w, h, fpsN, 1, Vmx.COLORSPACE_BT709, ts) > 0) framesSent++
    }

    private fun onImage(img: Image, bootNs: Long) {
        val sc = screen
        if (sc != null || screenSelected()) {
            // caméra incrustée : seulement pendant le partage de l'écran
            if (sc == null || !streaming || sc.width <= 0) return
            val info = camera.current ?: return
            val rotation = rotationFor(info)
            val turned = rotation == 90 || rotation == 270
            val rw = if (turned) img.height else img.width
            val rh = if (turned) img.width else img.height
            val base = minOf(sc.width, sc.height)
            val dw = (base * overlaySize / 100) and 1.inv()
            val dh = (dw.toLong() * rh / rw).toInt() and 1.inv()
            if (dw < 16 || dh < 16) return
            val planes = img.planes
            overlay.update(planes[0].buffer, planes[0].rowStride, planes[1].buffer, planes[2].buffer,
                planes[1].rowStride, planes[1].pixelStride, img.width, img.height, rotation, dw, dh)
            return
        }
        val s = sender ?: return
        if (!streaming) return
        updateStats(s)
        if (!s.hasVideoSubscribers()) return
        val info = camera.current ?: return
        val rotation = rotationFor(info)
        val turned = rotation == 90 || rotation == 270
        val w = if (turned) img.height else img.width
        val h = if (turned) img.width else img.height
        val codec = codecFor(s, w, h) ?: return
        val planes = img.planes
        val t0 = System.nanoTime()
        val len = codec.encodeYuv(
            planes[0].buffer, planes[0].rowStride, planes[1].buffer, planes[2].buffer,
            planes[1].rowStride, planes[1].pixelStride, img.width, img.height, rotation, encoded,
        )
        sendEncoded(s, codec, len, t0, w, h, bootNs)
    }

    private fun onScreen(buf: java.nio.ByteBuffer, rowStride: Int, w: Int, h: Int, bootNs: Long) {
        val s = sender ?: return
        if (!streaming) return
        updateStats(s)
        if (!s.hasVideoSubscribers()) return
        val codec = codecFor(s, w, h) ?: return
        val t0 = System.nanoTime()
        val ow = overlay.width
        val oh = overlay.height
        val len = if (ow > 0 && oh > 0) {
            val margin = minOf(w, h) * 3 / 100
            val ox = if (overlayCorner % 2 == 1) w - ow - margin else margin
            val oy = if (overlayCorner >= 2) h - oh - margin else margin
            codec.encodeRgba(buf, rowStride, w, h, encoded, overlay, ox, oy)
        } else codec.encodeRgba(buf, rowStride, w, h, encoded)
        sendEncoded(s, codec, len, t0, w, h, bootNs)
    }

    private fun onAudio(planar: FloatArray, samples: Int, bootNs: Long) {
        val s = sender ?: return
        if (!streaming || !s.hasAudioSubscribers()) return
        var ts = (bootNs - originNs) / 100
        if (ts <= lastAudioTs) ts = lastAudioTs + 1
        lastAudioTs = ts
        s.sendAudio(planar, 2, samples, MicCapture.RATE, ts)
    }

    private fun updateStats(s: OmtSender) {
        val now = SystemClock.elapsedRealtime()
        if (now - statsAt < 1000) return
        val dt = (now - statsAt) / 1000f
        val bytes = s.bytesSent.get()
        fps = (framesSent - statsFrames) / dt
        mbps = (bytes - statsBytes) * 8 / dt / 1_000_000f
        statsFrames = framesSent; statsBytes = bytes; statsAt = now
    }

    /** Nom de l'appareil (réglé dans Android), sans parenthèses : la partie « MACHINE » du nom OMT. */
    fun deviceName(context: Context): String {
        val n = runCatching {
            android.provider.Settings.Global.getString(context.contentResolver, android.provider.Settings.Global.DEVICE_NAME)
        }.getOrNull()?.takeIf { it.isNotBlank() } ?: android.os.Build.MODEL
        return n.replace("(", "").replace(")", "").trim().ifEmpty { "ANDROID" }
    }
}

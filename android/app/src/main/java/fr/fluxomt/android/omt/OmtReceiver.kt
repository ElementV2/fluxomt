package fr.fluxomt.android.omt

import android.graphics.Bitmap
import android.os.SystemClock
import java.io.BufferedInputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Trois Bitmaps tournants : le fil de réception écrit dans un Bitmap que personne ne montre ni ne
 * dessine, puis le publie ; l'affichage dessine le dernier publié.
 */
class PictureBuffer {
    private val bitmaps = arrayOfNulls<Bitmap>(3)
    private var front = -1
    private var drawing = -1
    @Volatile var sequence = 0L
        private set

    @Synchronized fun back(width: Int, height: Int): Int {
        for (i in bitmaps.indices) {
            if (i == front || i == drawing) continue
            val b = bitmaps[i]
            if (b == null || b.width != width || b.height != height) {
                bitmaps[i] = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
            }
            return i
        }
        return -1
    }

    @Synchronized fun bitmap(i: Int): Bitmap = bitmaps[i]!!

    @Synchronized fun publish(i: Int) { front = i; sequence++ }

    /** Le dernier Bitmap publié, réservé jusqu'à [endDraw]. */
    @Synchronized fun beginDraw(): Bitmap? {
        if (front < 0) return null
        drawing = front
        return bitmaps[front]
    }

    @Synchronized fun endDraw() { drawing = -1 }

    @Synchronized fun clear() { front = -1 }
}

/**
 * Reçoit une source OMT : une connexion vidéo (images VMX décodées dans un [PictureBuffer]) et une
 * connexion audio (FPA1, remis à [audioSink]). Se reconnecte toutes les deux secondes en cas de
 * coupure. [preview] demande l'aperçu intégré au flux (1/8 de la taille, environ dix fois moins de débit).
 */
class OmtReceiver(val source: OmtSource, preview: Boolean) : AutoCloseable {
    enum class State { CONNECTING, LIVE, NO_SIGNAL }

    val picture = PictureBuffer()
    @Volatile var state = State.CONNECTING; private set
    @Volatile var onPicture: (() -> Unit)? = null
    @Volatile var onInfo: (() -> Unit)? = null
    @Volatile var audioSink: ((planar: FloatArray, channels: Int, samples: Int, sampleRate: Int, timestamp: Long) -> Unit)? = null

    // Informations, mises à jour une fois par seconde
    @Volatile var fps = 0f; private set
    @Volatile var mbps = 0f; private set
    @Volatile var sourceWidth = 0; private set
    @Volatile var sourceHeight = 0; private set
    @Volatile var receivingPreview = false; private set
    @Volatile var peakLeft = 0f; private set
    @Volatile var peakRight = 0f; private set
    @Volatile var hasAudio = false; private set

    @Volatile private var closed = false
    @Volatile private var previewWanted = preview
    @Volatile private var videoSocket: Socket? = null
    @Volatile private var audioSocket: Socket? = null
    private val videoThread = Thread({ loop(true) }, "OMT réception vidéo ${source.name}")
    private val audioThread = Thread({ loop(false) }, "OMT réception audio ${source.name}")

    init {
        videoThread.isDaemon = true
        audioThread.isDaemon = true
        videoThread.start()
        audioThread.start()
    }

    var preview: Boolean
        get() = previewWanted
        set(value) {
            if (previewWanted == value) return
            previewWanted = value
            val s = videoSocket ?: return
            Thread {
                runCatching {
                    synchronized(s) { s.getOutputStream().write(Omt.metadataPacket(if (value) Omt.PREVIEW_ON else Omt.PREVIEW_OFF)) }
                }
            }.start()
        }

    private fun connect(): Socket? {
        for (a in source.addresses) {
            if (closed) return null
            val s = Socket()
            try {
                s.tcpNoDelay = true
                s.receiveBufferSize = 8 shl 20
                s.connect(InetSocketAddress(a, source.port), 2000)
                return s
            } catch (_: Exception) {
                runCatching { s.close() }
            }
        }
        return null
    }

    private fun loop(video: Boolean) {
        while (!closed) {
            val s = connect()
            if (s == null) {
                if (video) { state = State.NO_SIGNAL; onInfo?.invoke() }
                sleep(2000)
                continue
            }
            try {
                if (video) {
                    videoSocket = s
                    synchronized(s) {
                        val out = s.getOutputStream()
                        out.write(Omt.metadataPacket(Omt.SUBSCRIBE_METADATA))
                        if (previewWanted) out.write(Omt.metadataPacket(Omt.PREVIEW_ON))
                        out.write(Omt.metadataPacket(Omt.SUBSCRIBE_VIDEO))
                        out.write(Omt.metadataPacket(Omt.qualityXml(Omt.QUALITY_DEFAULT)))
                        out.write(Omt.metadataPacket(Omt.TALLY_NONE))
                    }
                    receiveVideo(s)
                } else {
                    audioSocket = s
                    s.getOutputStream().write(Omt.metadataPacket(Omt.SUBSCRIBE_AUDIO))
                    receiveAudio(s)
                }
            } catch (_: Exception) {
            } finally {
                runCatching { s.close() }
                if (video) videoSocket = null else audioSocket = null
            }
            if (video && !closed) { state = State.NO_SIGNAL; fps = 0f; mbps = 0f; onInfo?.invoke() }
            if (!closed) sleep(1000)
        }
    }

    private fun receiveVideo(s: Socket) {
        val input = BufferedInputStream(s.getInputStream(), 256 * 1024)
        val header = ByteArray(Omt.HEADER)
        var buf: ByteArray? = null
        var codec: Vmx? = null
        var windowStart = SystemClock.elapsedRealtime()
        var frames = 0
        var bytes = 0L
        try {
            while (!closed) {
                val f = Omt.readFrame(input, header, buf)
                buf = f.data
                bytes += Omt.HEADER + f.length
                if (f.type == Omt.TYPE_VIDEO && f.length > Omt.VIDEO_EXT && f.codec == Omt.CODEC_VMX1) {
                    val w = f.width
                    val h = f.height
                    if (w in 16..16384 && h in 16..16384) {
                        val isPreview = f.flags and Omt.FLAG_PREVIEW != 0
                        val interlaced = f.flags and Omt.FLAG_INTERLACED != 0
                        if (codec == null || codec.width != w || codec.height != h) {
                            codec?.close()
                            codec = Vmx(w, h, Vmx.PROFILE_OMT_SQ, if (f.colorSpace == 601) Vmx.COLORSPACE_BT601 else Vmx.COLORSPACE_BT709)
                        }
                        val (dw, dh) = if (isPreview) Vmx.previewSize(w, h, interlaced) else (w to h)
                        val i = picture.back(dw, dh)
                        if (i >= 0) {
                            val payload = f.length - Omt.VIDEO_EXT - f.metadataLength
                            // les données VMX suivent l'en-tête étendu
                            if (payload > 0 && codec.decode(f.data, Omt.VIDEO_EXT, payload, isPreview, picture.bitmap(i))) {
                                picture.publish(i)
                                frames++
                                sourceWidth = w
                                sourceHeight = h
                                receivingPreview = isPreview
                                if (state != State.LIVE) { state = State.LIVE; onInfo?.invoke() }
                                onPicture?.invoke()
                            }
                        }
                    }
                }
                val now = SystemClock.elapsedRealtime()
                if (now - windowStart >= 1000) {
                    val dt = (now - windowStart) / 1000f
                    fps = frames / dt
                    mbps = bytes * 8 / dt / 1_000_000f
                    frames = 0; bytes = 0; windowStart = now
                    onInfo?.invoke()
                }
            }
        } finally {
            codec?.close()
        }
    }

    private fun receiveAudio(s: Socket) {
        val input = BufferedInputStream(s.getInputStream(), 64 * 1024)
        val header = ByteArray(Omt.HEADER)
        var buf: ByteArray? = null
        var planar = FloatArray(0)
        var lastAudio = SystemClock.elapsedRealtime()
        while (!closed) {
            val f = Omt.readFrame(input, header, buf)
            buf = f.data
            if (f.type != Omt.TYPE_AUDIO || f.length < Omt.AUDIO_EXT || f.codec != Omt.CODEC_FPA1) continue
            val channels = f.channels
            val samples = f.samplesPerChannel
            val rate = f.sampleRate
            if (channels !in 1..32 || samples <= 0 || rate <= 0) continue
            val active = f.activeChannels
            if (planar.size < channels * samples) planar = FloatArray(channels * samples)
            val fb = ByteBuffer.wrap(f.data, Omt.AUDIO_EXT, f.length - Omt.AUDIO_EXT).order(ByteOrder.LITTLE_ENDIAN).asFloatBuffer()
            for (c in 0 until channels) {
                if (active and (1 shl c) != 0 && fb.remaining() >= samples) fb.get(planar, c * samples, samples)
                else java.util.Arrays.fill(planar, c * samples, (c + 1) * samples, 0f)
            }
            var pl = 0f
            var pr = 0f
            for (i in 0 until samples) pl = maxOf(pl, kotlin.math.abs(planar[i]))
            if (channels > 1) for (i in samples until 2 * samples) pr = maxOf(pr, kotlin.math.abs(planar[i])) else pr = pl
            val now = SystemClock.elapsedRealtime()
            val fall = Math.pow(10.0, -(now - lastAudio) / 1000.0).toFloat()      // −20 dB par seconde
            lastAudio = now
            peakLeft = maxOf(pl, peakLeft * fall)
            peakRight = maxOf(pr, peakRight * fall)
            hasAudio = true
            audioSink?.invoke(planar, channels, samples, rate, f.timestamp)
        }
    }

    private fun sleep(ms: Long) {
        var left = ms
        while (left > 0 && !closed) { SystemClock.sleep(minOf(left, 100)); left -= 100 }
    }

    override fun close() {
        closed = true
        onPicture = null
        onInfo = null
        audioSink = null
        runCatching { videoSocket?.close() }
        runCatching { audioSocket?.close() }
    }
}

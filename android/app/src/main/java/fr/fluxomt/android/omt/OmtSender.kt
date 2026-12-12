package fr.fluxomt.android.omt

import android.util.Log
import java.io.BufferedInputStream
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong

/**
 * Émetteur OMT : écoute sur le premier port libre de 6400 à 6600. Chaque récepteur ouvre une connexion
 * par média (vidéo, audio) et s'abonne par des métadonnées ; rien n'est envoyé à une connexion avant
 * son abonnement. Une connexion qui demande l'aperçu ne reçoit que le début de chaque image VMX.
 * L'envoi ne bloque jamais : une image qui ne trouve pas de place dans la file d'une connexion est
 * perdue pour elle (le réseau, ou ce récepteur, ne suit pas).
 */
class OmtSender(private val senderInfoXml: String) : AutoCloseable {
    private val server = ServerSocket()
    private val connections = CopyOnWriteArrayList<Connection>()
    @Volatile private var closed = false

    val port: Int

    val bytesSent = AtomicLong()
    val framesDropped = AtomicLong()

    /** Appelé (sur un fil réseau) quand le tally combiné des récepteurs change. */
    @Volatile var onTallyChanged: ((preview: Boolean, program: Boolean) -> Unit)? = null
    private var lastTally = Pair(false, false)

    init {
        server.reuseAddress = false
        var bound = -1
        for (p in Omt.PORT_START..Omt.PORT_END) {
            try {
                server.bind(InetSocketAddress(p), 5)
                bound = p
                break
            } catch (_: java.io.IOException) {
            }
        }
        if (bound < 0) throw java.io.IOException("Aucun port libre entre ${Omt.PORT_START} et ${Omt.PORT_END}")
        port = bound
        Thread({ acceptLoop() }, "OMT accept").apply { isDaemon = true; start() }
    }

    private fun acceptLoop() {
        while (!closed) {
            val socket = try { server.accept() } catch (_: Exception) { break }
            try {
                socket.tcpNoDelay = true
                socket.keepAlive = true
                socket.sendBufferSize = 1 shl 20
                val c = Connection(socket)
                connections.add(c)
                c.queue.offer(Omt.metadataPacket(senderInfoXml))
                val t = lastTally
                c.queue.offer(Omt.metadataPacket(Omt.tallyXml(t.first, t.second)))
                c.start()
            } catch (e: Exception) {
                Log.w(TAG, "connexion refusée", e)
                runCatching { socket.close() }
            }
        }
    }

    /** Récepteurs connectés en vidéo, et combien d'entre eux en aperçu seul. */
    fun videoReceivers(): Pair<Int, Int> {
        var all = 0
        var preview = 0
        for (c in connections) if (c.video) { all++; if (c.preview) preview++ }
        return all to preview
    }

    fun hasVideoSubscribers() = connections.any { it.video }
    fun hasAudioSubscribers() = connections.any { it.audio }
    fun anyFullQuality() = connections.any { it.video && !it.preview }

    /** La meilleure qualité demandée par les récepteurs vidéo (Omt.QUALITY_*). */
    fun suggestedQuality(): Int = connections.filter { it.video }.maxOfOrNull { it.quality } ?: Omt.QUALITY_DEFAULT

    /** Envoie une image VMX déjà encodée ; renvoie le nombre de récepteurs qui l'ont prise en file. */
    fun sendVideo(
        data: ByteArray, length: Int, previewLength: Int, width: Int, height: Int,
        frameRateN: Int, frameRateD: Int, colorSpace: Int, timestamp: Long,
    ): Int {
        var full: ByteArray? = null
        var small: ByteArray? = null
        var sent = 0
        for (c in connections) {
            if (!c.video) continue
            val packet = if (c.preview && previewLength in 1 until length) {
                small ?: Omt.videoPacket(data, previewLength, width, height, frameRateN, frameRateD,
                    Omt.FLAG_PREVIEW, colorSpace, timestamp).also { small = it }
            } else {
                full ?: Omt.videoPacket(data, length, width, height, frameRateN, frameRateD,
                    0, colorSpace, timestamp).also { full = it }
            }
            if (c.offerMedia(packet)) sent++
        }
        return sent
    }

    fun sendAudio(planar: FloatArray, channels: Int, samples: Int, sampleRate: Int, timestamp: Long) {
        var packet: ByteArray? = null
        for (c in connections) {
            if (!c.audio) continue
            val p = packet ?: Omt.audioPacket(planar, channels, samples, sampleRate, timestamp).also { packet = it }
            c.offerMedia(p)
        }
    }

    private fun updateTally() {
        var preview = false
        var program = false
        for (c in connections) { preview = preview || c.tallyPreview; program = program || c.tallyProgram }
        val t = Pair(preview, program)
        if (t != lastTally) {
            lastTally = t
            val xml = Omt.metadataPacket(Omt.tallyXml(preview, program))
            for (c in connections) if (c.metadata) c.queue.offer(xml)
            onTallyChanged?.invoke(preview, program)
        }
    }

    private fun remove(c: Connection) {
        if (connections.remove(c)) updateTally()
    }

    override fun close() {
        closed = true
        runCatching { server.close() }
        for (c in connections) c.close()
        connections.clear()
    }

    private inner class Connection(val socket: Socket) {
        val queue = ArrayBlockingQueue<ByteArray>(6)
        @Volatile var video = false
        @Volatile var audio = false
        @Volatile var metadata = false
        @Volatile var preview = false
        @Volatile var quality = Omt.QUALITY_DEFAULT
        @Volatile var tallyPreview = false
        @Volatile var tallyProgram = false
        @Volatile private var open = true

        fun start() {
            val remote = socket.remoteSocketAddress.toString()
            Thread({ readLoop() }, "OMT lecture $remote").apply { isDaemon = true; start() }
            Thread({ writeLoop() }, "OMT envoi $remote").apply { isDaemon = true; start() }
        }

        fun offerMedia(packet: ByteArray): Boolean {
            if (queue.offer(packet)) return true
            framesDropped.incrementAndGet()
            return false
        }

        private fun readLoop() {
            try {
                val input = BufferedInputStream(socket.getInputStream(), 65536)
                val header = ByteArray(Omt.HEADER)
                var buf: ByteArray? = null
                while (open) {
                    val f = Omt.readFrame(input, header, buf)
                    buf = f.data
                    if (f.type != Omt.TYPE_METADATA) continue
                    val xml = f.text()
                    when {
                        xml == Omt.SUBSCRIBE_VIDEO -> video = true
                        xml == Omt.SUBSCRIBE_AUDIO -> audio = true
                        xml == Omt.SUBSCRIBE_METADATA -> metadata = true
                        xml == Omt.PREVIEW_ON -> preview = true
                        xml == Omt.PREVIEW_OFF -> preview = false
                        xml.startsWith(Omt.QUALITY_PREFIX) -> quality = Omt.parseQuality(xml)
                        xml.startsWith("<OMTTally") -> {
                            tallyPreview = xml.startsWith("<OMTTally Preview=\"true\"")
                            tallyProgram = xml.contains("Program==\"true\"") || xml.contains("Program=\"true\"")
                            updateTally()
                        }
                    }
                }
            } catch (_: Exception) {
            }
            close()
        }

        private fun writeLoop() {
            try {
                val out = socket.getOutputStream()
                while (open) {
                    val p = queue.poll(500, TimeUnit.MILLISECONDS) ?: continue
                    out.write(p)
                    bytesSent.addAndGet(p.size.toLong())
                }
            } catch (_: Exception) {
            }
            close()
        }

        fun close() {
            if (!open) return
            open = false
            runCatching { socket.close() }
            remove(this)
        }
    }

    companion object {
        private const val TAG = "OmtSender"
    }
}

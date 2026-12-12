package fr.fluxomt.android.omt

import java.io.EOFException
import java.io.InputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Protocole Open Media Transport 1.0 (voir PROTOCOL.md de libomtnet) : des trames sur TCP, toutes en
 * petit-boutiste. En-tête de 16 octets, puis un en-tête étendu (vidéo 32 octets, audio 24), puis les
 * données et les métadonnées de la trame.
 */
object Omt {
    const val TYPE_METADATA = 1
    const val TYPE_VIDEO = 2
    const val TYPE_AUDIO = 4

    const val HEADER = 16
    const val VIDEO_EXT = 32
    const val AUDIO_EXT = 24

    const val CODEC_VMX1 = 0x31584D56
    const val CODEC_FPA1 = 0x31415046

    const val FLAG_INTERLACED = 1
    const val FLAG_ALPHA = 2
    const val FLAG_PREVIEW = 8

    const val QUALITY_DEFAULT = 0
    const val QUALITY_LOW = 1
    const val QUALITY_MEDIUM = 50
    const val QUALITY_HIGH = 100

    const val PORT_START = 6400
    const val PORT_END = 6600
    const val MAX_FRAME = 10_485_760
    const val SERVICE_TYPE = "_omt._tcp"

    /** Une seconde en unités d'horodatage OMT (100 ns). */
    const val TICKS_PER_SECOND = 10_000_000L

    // Commandes de connexion : chaînes fixes, comparées telles quelles (envoyées sans le caractère nul,
    // comme libomtnet). « Program== » est la coquille d'origine de libomtnet, reprise à l'identique.
    const val SUBSCRIBE_VIDEO = "<OMTSubscribe Video=\"true\" />"
    const val SUBSCRIBE_AUDIO = "<OMTSubscribe Audio=\"true\" />"
    const val SUBSCRIBE_METADATA = "<OMTSubscribe Metadata=\"true\" />"
    const val PREVIEW_ON = "<OMTSettings Preview=\"true\" />"
    const val PREVIEW_OFF = "<OMTSettings Preview=\"false\" />"
    const val TALLY_PREVIEW = "<OMTTally Preview=\"true\" Program==\"false\" />"
    const val TALLY_PROGRAM = "<OMTTally Preview=\"false\" Program==\"true\" />"
    const val TALLY_BOTH = "<OMTTally Preview=\"true\" Program==\"true\" />"
    const val TALLY_NONE = "<OMTTally Preview=\"false\" Program==\"false\" />"
    const val QUALITY_PREFIX = "<OMTSettings Quality="
    const val INFO_PREFIX = "<OMTInfo"

    fun tallyXml(preview: Boolean, program: Boolean) = when {
        preview && program -> TALLY_BOTH
        program -> TALLY_PROGRAM
        preview -> TALLY_PREVIEW
        else -> TALLY_NONE
    }

    fun qualityXml(quality: Int) = "<OMTSettings Quality=\"" + when (quality) {
        QUALITY_LOW -> "Low"
        QUALITY_MEDIUM -> "Medium"
        QUALITY_HIGH -> "High"
        else -> "Default"
    } + "\" />"

    fun parseQuality(xml: String): Int = when {
        xml.contains("\"Low\"") -> QUALITY_LOW
        xml.contains("\"Medium\"") -> QUALITY_MEDIUM
        xml.contains("\"High\"") -> QUALITY_HIGH
        else -> QUALITY_DEFAULT
    }

    fun infoXml(product: String, manufacturer: String, version: String) =
        "<OMTInfo ProductName=\"${escape(product)}\" Manufacturer=\"${escape(manufacturer)}\" Version=\"${escape(version)}\" />"

    private fun escape(s: String) = s.replace("&", "&amp;").replace("\"", "&quot;").replace("<", "&lt;").replace(">", "&gt;")

    private fun header(buf: ByteBuffer, type: Int, timestamp: Long, metadataLength: Int, dataLength: Int) {
        buf.put(1).put(type.toByte()).putLong(timestamp).putShort(metadataLength.toShort()).putInt(dataLength)
    }

    /** Une trame de métadonnées complète (en-tête compris). */
    fun metadataPacket(xml: String, timestamp: Long = 0): ByteArray {
        val text = xml.toByteArray(Charsets.UTF_8)
        val out = ByteArray(HEADER + text.size)
        val b = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)
        header(b, TYPE_METADATA, timestamp, 0, text.size)
        b.put(text)
        return out
    }

    /**
     * Une trame vidéo VMX1. [dataLength] octets de [data] sont envoyés (le flux entier, ou seulement
     * son début pour l'aperçu, alors marqué [FLAG_PREVIEW]).
     */
    fun videoPacket(
        data: ByteArray, dataLength: Int, width: Int, height: Int, frameRateN: Int, frameRateD: Int,
        flags: Int, colorSpace: Int, timestamp: Long,
    ): ByteArray {
        val out = ByteArray(HEADER + VIDEO_EXT + dataLength)
        val b = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)
        header(b, TYPE_VIDEO, timestamp, 0, VIDEO_EXT + dataLength)
        b.putInt(CODEC_VMX1).putInt(width).putInt(height).putInt(frameRateN).putInt(frameRateD)
            .putFloat(width.toFloat() / height.toFloat()).putInt(flags).putInt(colorSpace)
        System.arraycopy(data, 0, out, HEADER + VIDEO_EXT, dataLength)
        return out
    }

    /**
     * Une trame audio FPA1 : flottants 32 bits plans, un bloc de [samples] par canal. Les canaux tout
     * à fait silencieux ne sont pas envoyés (bit à 0 dans ActiveChannels), comme libomtnet.
     */
    fun audioPacket(planar: FloatArray, channels: Int, samples: Int, sampleRate: Int, timestamp: Long): ByteArray {
        var active = 0
        for (c in 0 until channels) {
            val base = c * samples
            for (i in 0 until samples) if (planar[base + i] != 0f) { active = active or (1 shl c); break }
        }
        val sent = Integer.bitCount(active)
        val dataLength = AUDIO_EXT + sent * samples * 4
        val out = ByteArray(HEADER + dataLength)
        val b = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)
        header(b, TYPE_AUDIO, timestamp, 0, dataLength)
        b.putInt(CODEC_FPA1).putInt(sampleRate).putInt(samples).putInt(channels).putInt(active).putInt(0)
        val fb = b.asFloatBuffer()
        for (c in 0 until channels) if (active and (1 shl c) != 0) fb.put(planar, c * samples, samples)
        return out
    }

    /** Une trame lue sur le réseau. [data] contient l'en-tête étendu, puis les données. */
    class Frame(
        val type: Int,
        val timestamp: Long,
        val metadataLength: Int,
        val data: ByteArray,
        val length: Int,
    ) {
        private val view: ByteBuffer get() = ByteBuffer.wrap(data, 0, length).order(ByteOrder.LITTLE_ENDIAN)

        fun text(): String {
            var n = length
            while (n > 0 && data[n - 1] == 0.toByte()) n--
            return String(data, 0, n, Charsets.UTF_8)
        }

        val codec get() = view.getInt(0)
        // vidéo
        val width get() = view.getInt(4)
        val height get() = view.getInt(8)
        val frameRateN get() = view.getInt(12)
        val frameRateD get() = view.getInt(16)
        val flags get() = view.getInt(24)
        val colorSpace get() = view.getInt(28)
        // audio
        val sampleRate get() = view.getInt(4)
        val samplesPerChannel get() = view.getInt(8)
        val channels get() = view.getInt(12)
        val activeChannels get() = view.getInt(16)
    }

    /**
     * Lit une trame complète. [reuse] sert de tampon si assez grand (il est alors réutilisé par
     * la trame renvoyée). Lève une exception à la fin du flux ou sur une trame invalide.
     */
    fun readFrame(input: InputStream, headerBuf: ByteArray, reuse: ByteArray?): Frame {
        readFully(input, headerBuf, HEADER)
        val h = ByteBuffer.wrap(headerBuf).order(ByteOrder.LITTLE_ENDIAN)
        val version = h.get(0).toInt()
        val type = h.get(1).toInt()
        val timestamp = h.getLong(2)
        val metadataLength = h.getShort(10).toInt() and 0xFFFF
        val dataLength = h.getInt(12)
        if (version != 1) throw IllegalStateException("version OMT inconnue : $version")
        if (type != TYPE_METADATA && type != TYPE_VIDEO && type != TYPE_AUDIO) throw IllegalStateException("type de trame inconnu : $type")
        if (dataLength < 0 || dataLength > MAX_FRAME) throw IllegalStateException("trame trop grande : $dataLength")
        val data = if (reuse != null && reuse.size >= dataLength) reuse else ByteArray(maxOf(dataLength, 65536))
        readFully(input, data, dataLength)
        return Frame(type, timestamp, metadataLength, data, dataLength)
    }

    private fun readFully(input: InputStream, into: ByteArray, count: Int) {
        var done = 0
        while (done < count) {
            val n = input.read(into, done, count - done)
            if (n < 0) throw EOFException()
            done += n
        }
    }
}

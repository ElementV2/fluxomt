package fr.fluxomt.android.send

import android.annotation.SuppressLint
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.AudioTimestamp
import android.media.MediaRecorder
import android.media.projection.MediaProjection
import android.os.Build
import android.os.Process
import android.os.SystemClock
import android.util.Log
import kotlin.math.abs
import kotlin.math.pow

/**
 * Le son envoyé, en 48 kHz flottant : le micro de l'appareil et, pendant le partage de l'écran, le
 * son des applications (Android 10 et plus), mélangés. Livre des blocs de 20 ms en plans (gauche
 * puis droite), datés sur l'horloge « boot » en nanosecondes.
 */
class MicCapture(private val onBlock: (planar: FloatArray, samples: Int, bootNs: Long) -> Unit) {
    @Volatile var gainDb = 0f
    @Volatile var muted = false
    @Volatile var peakLeft = 0f; private set
    @Volatile var peakRight = 0f; private set
    @Volatile var stereo = false; private set
    @Volatile var error: String? = null; private set

    /** Prendre le micro (sinon seulement le son de l'appareil, s'il est capté). */
    @Volatile var useMic = true
    /** Partage de l'écran en cours : sert à capter le son des applications. */
    @Volatile var projection: MediaProjection? = null
    @Volatile var deviceAudio = true
    @Volatile var deviceAudioActive = false; private set

    @Volatile private var running = false
    private var thread: Thread? = null

    fun start() {
        if (running) return
        running = true
        error = null
        thread = Thread({ loop() }, "Son").apply { start() }
    }

    fun stop() {
        running = false
        thread?.join(500)
        thread = null
        peakLeft = 0f; peakRight = 0f
        deviceAudioActive = false
    }

    /** Reprend avec les réglages actuels (micro, son de l'appareil). */
    fun restart() {
        val was = running
        stop()
        if (was || useMic || (deviceAudio && projection != null)) start()
    }

    private fun bufferBytes(mask: Int): Int {
        val min = AudioRecord.getMinBufferSize(RATE, mask, AudioFormat.ENCODING_PCM_FLOAT)
        return maxOf(min * 2, BLOCK * 8 * 4 * 2)
    }

    @SuppressLint("MissingPermission")
    private fun openMic(): AudioRecord? {
        for (source in intArrayOf(MediaRecorder.AudioSource.CAMCORDER, MediaRecorder.AudioSource.MIC)) {
            for (mask in intArrayOf(AudioFormat.CHANNEL_IN_STEREO, AudioFormat.CHANNEL_IN_MONO)) {
                if (AudioRecord.getMinBufferSize(RATE, mask, AudioFormat.ENCODING_PCM_FLOAT) <= 0) continue
                val r = runCatching {
                    AudioRecord(source, RATE, mask, AudioFormat.ENCODING_PCM_FLOAT, bufferBytes(mask))
                }.getOrNull() ?: continue
                if (r.state == AudioRecord.STATE_INITIALIZED) return r
                r.release()
            }
        }
        return null
    }

    /** Son des applications (médias, jeux…) : celles qui le refusent (certaines vidéos protégées) restent muettes. */
    @SuppressLint("MissingPermission")
    private fun openDevice(p: MediaProjection): AudioRecord? {
        if (Build.VERSION.SDK_INT < 29) return null
        return runCatching {
            val config = AudioPlaybackCaptureConfiguration.Builder(p)
                .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                .addMatchingUsage(AudioAttributes.USAGE_GAME)
                .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
                .build()
            AudioRecord.Builder()
                .setAudioPlaybackCaptureConfig(config)
                .setAudioFormat(AudioFormat.Builder().setSampleRate(RATE).setEncoding(AudioFormat.ENCODING_PCM_FLOAT)
                    .setChannelMask(AudioFormat.CHANNEL_IN_STEREO).build())
                .setBufferSizeInBytes(bufferBytes(AudioFormat.CHANNEL_IN_STEREO))
                .build()
                .takeIf { it.state == AudioRecord.STATE_INITIALIZED }
        }.onFailure { Log.w(TAG, "son de l'appareil", it) }.getOrNull()
    }

    private fun loop() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO)
        val mic = if (useMic) openMic() else null
        val p = projection
        val dev = if (deviceAudio && p != null) openDevice(p) else null
        deviceAudioActive = dev != null
        if (mic == null && dev == null) {
            if (useMic) error = "Micro indisponible."
            running = false
            return
        }
        // l'horloge du bloc : le micro s'il y en a un, sinon le son de l'appareil
        val master = mic ?: dev!!
        val other = if (mic != null) dev else null
        val mch = master.channelCount
        stereo = mch == 2 || dev != null
        val masterBuf = FloatArray(BLOCK * mch)
        val otherBuf = FloatArray(BLOCK * 2 * 4)
        val fifo = FloatArray(BLOCK * 2 * 8)        // son de l'appareil en attente (entrelacé, stéréo)
        var fifoLen = 0                             // en échantillons stéréo
        val planar = FloatArray(BLOCK * 2)
        val ts = AudioTimestamp()
        var framesRead = 0L
        var lastPeak = SystemClock.elapsedRealtime()
        try {
            master.startRecording()
            other?.startRecording()
            while (running) {
                var got = 0
                while (got < masterBuf.size && running) {
                    val n = master.read(masterBuf, got, masterBuf.size - got, AudioRecord.READ_BLOCKING)
                    if (n < 0) throw IllegalStateException("lecture du son : $n")
                    got += n
                }
                if (!running) break
                // l'autre source : ce qui est prêt, sans attendre
                if (other != null) {
                    val n = other.read(otherBuf, 0, otherBuf.size, AudioRecord.READ_NON_BLOCKING)
                    if (n > 0) {
                        val frames = n / 2
                        if (fifoLen + frames > fifo.size / 2) fifoLen = 0          // trop de retard : on repart
                        System.arraycopy(otherBuf, 0, fifo, fifoLen * 2, frames * 2)
                        fifoLen += frames
                    }
                }
                val firstFrame = framesRead
                framesRead += BLOCK
                val bootNs = if (master.getTimestamp(ts, AudioTimestamp.TIMEBASE_BOOTTIME) == AudioRecord.SUCCESS) {
                    ts.nanoTime + (firstFrame - ts.framePosition) * 1_000_000_000L / RATE
                } else {
                    SystemClock.elapsedRealtimeNanos() - BLOCK * 1_000_000_000L / RATE
                }
                val micGain = if (muted || mic == null) 0f else 10f.pow(gainDb / 20f)
                var pl = 0f
                var pr = 0f
                val take = minOf(fifoLen, BLOCK)
                for (i in 0 until BLOCK) {
                    var l: Float
                    var r: Float
                    if (mic != null) {
                        l = masterBuf[i * mch] * micGain
                        r = if (mch == 2) masterBuf[i * 2 + 1] * micGain else l
                        if (i < take) { l += fifo[i * 2]; r += fifo[i * 2 + 1] }
                    } else {
                        l = masterBuf[i * 2]; r = masterBuf[i * 2 + 1]
                    }
                    l = clip(l); r = clip(r)
                    planar[i] = l
                    planar[BLOCK + i] = r
                    pl = maxOf(pl, abs(l)); pr = maxOf(pr, abs(r))
                }
                if (take > 0) {
                    System.arraycopy(fifo, take * 2, fifo, 0, (fifoLen - take) * 2)
                    fifoLen -= take
                }
                val now = SystemClock.elapsedRealtime()
                val fall = 10.0.pow(-(now - lastPeak) / 1000.0).toFloat()
                lastPeak = now
                peakLeft = maxOf(pl, peakLeft * fall)
                peakRight = maxOf(pr, peakRight * fall)
                onBlock(planar, BLOCK, bootNs)
            }
        } catch (e: Exception) {
            Log.w(TAG, "son", e)
            error = "Le son s'est arrêté."
        } finally {
            for (r in listOfNotNull(mic, dev)) { runCatching { r.stop() }; r.release() }
            deviceAudioActive = false
        }
    }

    /** Limite douce à −1 dBFS au-delà de −6 dBFS, pour ne jamais écrêter durement. */
    private fun clip(x: Float): Float {
        val a = abs(x)
        if (a <= 0.5f) return x
        val ceiling = 0.891f
        val y = 0.5f + (ceiling - 0.5f) * kotlin.math.tanh((a - 0.5f) / (ceiling - 0.5f))
        return if (x < 0) -y else y
    }

    companion object {
        private const val TAG = "MicCapture"
        const val RATE = 48000
        const val BLOCK = 960        // 20 ms
    }
}

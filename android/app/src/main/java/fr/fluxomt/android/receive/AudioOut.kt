package fr.fluxomt.android.receive

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack

/**
 * Joue le son d'une source reçue (FPA1 : flottants en plans) en stéréo. File courte : au-delà de
 * [MAX_LATENCY_MS] de son en attente, les blocs qui arrivent sont jetés pour revenir près du direct.
 */
class AudioOut {
    private var track: AudioTrack? = null
    private var rate = 0
    private var written = 0L
    private var interleaved = FloatArray(0)

    @Synchronized fun play(planar: FloatArray, channels: Int, samples: Int, sampleRate: Int) {
        if (track == null || rate != sampleRate) open(sampleRate)
        val t = track ?: return
        val queued = written - (t.playbackHeadPosition.toLong() and 0xFFFFFFFFL)
        if (queued > sampleRate.toLong() * MAX_LATENCY_MS / 1000) return
        if (interleaved.size < samples * 2) interleaved = FloatArray(samples * 2)
        val right = if (channels > 1) samples else 0
        for (i in 0 until samples) {
            interleaved[2 * i] = planar[i]
            interleaved[2 * i + 1] = planar[right + i]
        }
        val n = t.write(interleaved, 0, samples * 2, AudioTrack.WRITE_NON_BLOCKING)
        if (n > 0) written += n / 2
        if (t.playState != AudioTrack.PLAYSTATE_PLAYING && written >= sampleRate / 25) t.play()       // 40 ms d'avance
    }

    private fun open(sampleRate: Int) {
        close()
        val min = AudioTrack.getMinBufferSize(sampleRate, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_FLOAT)
        track = runCatching {
            AudioTrack.Builder()
                .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
                .setAudioFormat(AudioFormat.Builder().setSampleRate(sampleRate).setEncoding(AudioFormat.ENCODING_PCM_FLOAT)
                    .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).build())
                .setBufferSizeInBytes(maxOf(min, sampleRate * 2 * 4 * MAX_LATENCY_MS * 2 / 1000))
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                .build()
        }.getOrNull()
        rate = sampleRate
        written = 0
    }

    @Synchronized fun close() {
        track?.let { runCatching { it.stop() }; it.release() }
        track = null
        rate = 0
        written = 0
    }

    companion object {
        const val MAX_LATENCY_MS = 150
    }
}

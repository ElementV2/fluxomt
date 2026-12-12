package fr.fluxomt.android.ui

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.util.AttributeSet
import android.view.View
import android.widget.FrameLayout
import kotlin.math.log10

/** Cadre aux proportions fixes (celles de l'image envoyée), centré dans la place disponible. */
class AspectFrameLayout @JvmOverloads constructor(context: Context, attrs: AttributeSet? = null) : FrameLayout(context, attrs) {
    var ratio = 16f / 9f
        set(value) { if (field != value) { field = value; requestLayout() } }
    /** Hauteur maximale en pixels (0 : aucune), pour laisser la place aux réglages en portrait. */
    var maxHeight = 0
        set(value) { if (field != value) { field = value; requestLayout() } }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val w = MeasureSpec.getSize(widthMeasureSpec)
        val h = MeasureSpec.getSize(heightMeasureSpec)
        val hMode = MeasureSpec.getMode(heightMeasureSpec)
        var cw = w
        var ch = (w / ratio).toInt()
        if (hMode != MeasureSpec.UNSPECIFIED && ch > h) { ch = h; cw = (h * ratio).toInt() }
        if (maxHeight in 1 until ch) { ch = maxHeight; cw = (ch * ratio).toInt() }
        super.onMeasure(MeasureSpec.makeMeasureSpec(cw, MeasureSpec.EXACTLY), MeasureSpec.makeMeasureSpec(ch, MeasureSpec.EXACTLY))
    }
}

/** Vumètre stéréo horizontal, de −48 à 0 dBFS (vert, puis jaune à −12, rouge à −3). */
class LevelMeter @JvmOverloads constructor(context: Context, attrs: AttributeSet? = null) : View(context, attrs) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rect = RectF()
    var left = 0f
    var right = 0f

    fun set(l: Float, r: Float) { left = l; right = r; invalidate() }

    private fun pos(peak: Float): Float {
        if (peak <= 0f) return 0f
        val db = 20 * log10(peak)
        return ((db + 48f) / 48f).coerceIn(0f, 1f)
    }

    override fun onDraw(canvas: Canvas) {
        val w = width.toFloat()
        val gap = height * 0.2f
        val bar = (height - gap) / 2
        for ((i, p) in listOf(left, right).withIndex()) {
            val top = i * (bar + gap)
            paint.color = 0xFF2A323C.toInt()
            rect.set(0f, top, w, top + bar)
            canvas.drawRoundRect(rect, bar / 2, bar / 2, paint)
            val x = pos(p) * w
            if (x > 0) {
                paint.color = when {
                    p > 0.708f -> 0xFFE5484D.toInt()      // −3 dB
                    p > 0.251f -> 0xFFF5C542.toInt()      // −12 dB
                    else -> 0xFF3FB950.toInt()
                }
                rect.set(0f, top, x, top + bar)
                canvas.drawRoundRect(rect, bar / 2, bar / 2, paint)
            }
        }
    }
}

object Ui {
    const val BACKGROUND = 0xFF101418.toInt()
    const val PANEL = 0xFF1A2027.toInt()
    const val ACCENT = 0xFF2F80ED.toInt()
    const val LIVE = 0xFFE5484D.toInt()
    const val OK = 0xFF3FB950.toInt()
    const val WARN = 0xFFF5C542.toInt()
    const val TEXT = 0xFFE6E9EE.toInt()
    const val TEXT2 = 0xFF9AA4B2.toInt()
    val TRANSPARENT = Color.TRANSPARENT

    fun dp(context: Context, v: Float) = v * context.resources.displayMetrics.density

    fun duration(ms: Long): String {
        val s = ms / 1000
        val h = s / 3600
        val m = (s / 60) % 60
        val sec = s % 60
        return if (h > 0) "%d:%02d:%02d".format(h, m, sec) else "%d:%02d".format(m, sec)
    }

    fun frac(v: Float, digits: Int = 1): String = String.format(java.util.Locale.FRANCE, "%.${digits}f", v)
}

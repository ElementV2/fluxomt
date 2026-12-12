package fr.fluxomt.android.receive

import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.RectF
import android.view.GestureDetector
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import fr.fluxomt.android.omt.OmtReceiver
import fr.fluxomt.android.ui.Ui

/**
 * Une vignette du Multiviewer : l'image de la source (proportions gardées), son nom, son état.
 * Appui : sélection (son) ; double appui : plein écran ; appui long : choix de la source.
 */
class TileView(context: Context, val index: Int, private val host: Host) : View(context) {
    interface Host {
        fun onTileTap(tile: TileView)
        fun onTileDoubleTap(tile: TileView)
        fun onTileLongPress(tile: TileView)
    }

    var sourceName: String? = null
        set(value) { field = value; invalidate() }
    var receiver: OmtReceiver? = null
        set(value) { field = value; invalidate() }      // le contrôleur redessine à chaque image
    var chosen = false
        set(value) { field = value; invalidate() }
    /** Sans surcouche (plein écran). */
    var bare = false
        set(value) { field = value; invalidate() }

    private val bitmapPaint = Paint(Paint.FILTER_BITMAP_FLAG)
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Ui.TEXT; textSize = Ui.dp(context, 13f) }
    private val small = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Ui.TEXT2; textSize = Ui.dp(context, 11f) }
    private val dst = RectF()
    private val src = Rect()

    private val gestures = GestureDetector(context, object : GestureDetector.SimpleOnGestureListener() {
        override fun onDown(e: MotionEvent) = true
        override fun onSingleTapConfirmed(e: MotionEvent): Boolean { host.onTileTap(this@TileView); return true }
        override fun onDoubleTap(e: MotionEvent): Boolean { host.onTileDoubleTap(this@TileView); return true }
        override fun onLongPress(e: MotionEvent) { performHapticFeedback(android.view.HapticFeedbackConstants.LONG_PRESS); host.onTileLongPress(this@TileView) }
    })

    init {
        isClickable = true
        isFocusable = true
        layoutParams = ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
    }

    override fun onTouchEvent(event: MotionEvent): Boolean = gestures.onTouchEvent(event) || super.onTouchEvent(event)

    override fun onDraw(canvas: Canvas) {
        val w = width.toFloat()
        val h = height.toFloat()
        canvas.drawColor(0xFF000000.toInt())
        val r = receiver
        var drew = false
        if (r != null) {
            val bmp = r.picture.beginDraw()
            try {
                if (bmp != null) {
                    // proportions de la source (l'aperçu au 1/8 arrondit la largeur)
                    val sw = if (r.sourceWidth > 0) r.sourceWidth.toFloat() else bmp.width.toFloat()
                    val sh = if (r.sourceHeight > 0) r.sourceHeight.toFloat() else bmp.height.toFloat()
                    val scale = minOf(w / sw, h / sh)
                    val dw = sw * scale
                    val dh = sh * scale
                    dst.set((w - dw) / 2, (h - dh) / 2, (w + dw) / 2, (h + dh) / 2)
                    src.set(0, 0, bmp.width, bmp.height)
                    canvas.drawBitmap(bmp, src, dst, bitmapPaint)
                    drew = true
                }
            } finally {
                r.picture.endDraw()
            }
        }
        if (!bare) drawOverlay(canvas, w, h, r, drew)
        if (chosen) {
            paint.style = Paint.Style.STROKE
            paint.strokeWidth = Ui.dp(context, 3f)
            paint.color = Ui.ACCENT
            val i = paint.strokeWidth / 2
            canvas.drawRect(i, i, w - i, h - i, paint)
            paint.style = Paint.Style.FILL
        }
    }

    private fun drawOverlay(canvas: Canvas, w: Float, h: Float, r: OmtReceiver?, drew: Boolean) {
        val pad = Ui.dp(context, 8f)
        val name = sourceName
        if (name == null) {
            val msg = "Vignette libre"
            canvas.drawText(msg, (w - text.measureText(msg)) / 2, h / 2, text)
            val hint = "Appui long : choisir une source"
            canvas.drawText(hint, (w - small.measureText(hint)) / 2, h / 2 + small.textSize * 1.6f, small)
            return
        }
        // bandeau du bas : point d'état, nom, informations
        val band = text.textSize + small.textSize + pad * 2
        paint.color = 0x99000000.toInt()
        canvas.drawRect(0f, h - band, w, h, paint)
        val state = r?.state
        paint.color = when {
            r == null -> Ui.TEXT2
            state == OmtReceiver.State.LIVE -> Ui.OK
            state == OmtReceiver.State.NO_SIGNAL -> Ui.LIVE
            else -> Ui.WARN
        }
        val dot = Ui.dp(context, 4f)
        canvas.drawCircle(pad + dot, h - band + pad + text.textSize / 2 - dot / 2, dot, paint)
        canvas.drawText(ellipsize(name, text, w - pad * 3 - dot * 2), pad * 2 + dot * 2, h - band + pad + text.textSize - Ui.dp(context, 2f), text)
        val info = when {
            r == null -> "Source absente du réseau"
            state == OmtReceiver.State.NO_SIGNAL -> "Pas de signal"
            state == OmtReceiver.State.CONNECTING || !drew -> "Connexion…"
            else -> buildString {
                append("${r.sourceWidth} × ${r.sourceHeight}")
                append(" · ${Ui.frac(r.fps, 0)} i/s")
                append(" · ${Ui.frac(r.mbps, 0)} Mb/s")
                if (r.receivingPreview) append(" · aperçu")
            }
        }
        canvas.drawText(ellipsize(info, small, w - pad * 2), pad, h - pad, small)
        if (r != null && r.hasAudio) {
            // petit vumètre vertical à droite
            val mw = Ui.dp(context, 4f)
            val mh = h - band - pad * 2
            for ((i, p) in listOf(r.peakLeft, r.peakRight).withIndex()) {
                val x = w - pad - (2 - i) * (mw + Ui.dp(context, 2f))
                paint.color = 0x66000000
                canvas.drawRect(x, pad, x + mw, pad + mh, paint)
                val level = if (p <= 0f) 0f else ((20 * kotlin.math.log10(p) + 48f) / 48f).coerceIn(0f, 1f)
                paint.color = if (p > 0.708f) Ui.LIVE else if (p > 0.251f) Ui.WARN else Ui.OK
                canvas.drawRect(x, pad + mh * (1 - level), x + mw, pad + mh, paint)
            }
        }
    }

    private fun ellipsize(s: String, p: Paint, max: Float): String {
        if (p.measureText(s) <= max) return s
        var n = s.length
        while (n > 1 && p.measureText(s, 0, n) + p.measureText("…") > max) n--
        return s.substring(0, n) + "…"
    }
}

/** La mosaïque : 1, 2, 2 × 2, 3 × 3 ou 4 × 4 vignettes, ou une seule en plein écran. */
class MosaicLayout(context: Context) : ViewGroup(context) {
    var fullscreen = -1
        set(value) { field = value; requestLayout() }
    private val gap = Ui.dp(context, 2f).toInt()

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        setMeasuredDimension(MeasureSpec.getSize(widthMeasureSpec), MeasureSpec.getSize(heightMeasureSpec))
    }

    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        val w = r - l
        val h = b - t
        val n = childCount
        if (fullscreen in 0 until n) {
            for (i in 0 until n) {
                val c = getChildAt(i)
                if (i == fullscreen) {
                    c.measure(MeasureSpec.makeMeasureSpec(w, MeasureSpec.EXACTLY), MeasureSpec.makeMeasureSpec(h, MeasureSpec.EXACTLY))
                    c.layout(0, 0, w, h)
                    c.visibility = VISIBLE
                } else c.visibility = GONE
            }
            return
        }
        val (cols, rows) = when (n) {
            1 -> 1 to 1
            2 -> if (w >= h) 2 to 1 else 1 to 2
            4 -> 2 to 2
            9 -> 3 to 3
            else -> 4 to 4
        }
        val cw = (w - gap * (cols - 1)) / cols
        val ch = (h - gap * (rows - 1)) / rows
        for (i in 0 until n) {
            val c = getChildAt(i)
            c.visibility = VISIBLE
            val x = (i % cols) * (cw + gap)
            val y = (i / cols) * (ch + gap)
            c.measure(MeasureSpec.makeMeasureSpec(cw, MeasureSpec.EXACTLY), MeasureSpec.makeMeasureSpec(ch, MeasureSpec.EXACTLY))
            c.layout(x, y, x + cw, y + ch)
        }
    }
}

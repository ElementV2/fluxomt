package fr.fluxomt.android.send

import android.app.Activity
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.text.Editable
import android.text.TextWatcher
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.Spinner
import android.widget.Switch
import android.widget.TextView
import fr.fluxomt.android.Prefs
import fr.fluxomt.android.R
import fr.fluxomt.android.omt.Omt
import fr.fluxomt.android.ui.AspectFrameLayout
import fr.fluxomt.android.ui.LevelMeter
import fr.fluxomt.android.ui.Ui

/** Onglet « Envoyer » : caméra et micro de l'appareil, en OMT. */
class SendController(private val activity: Activity, private val root: View, private val onStartStop: (Boolean) -> Unit) {
    private val prefs = Prefs(activity)
    private val main = Handler(Looper.getMainLooper())
    private val layout: LinearLayout = root as LinearLayout      // <include> lui donne l'id sendPanel
    private val previewBox: AspectFrameLayout = root.findViewById(R.id.previewBox)
    private val surface: SurfaceView = root.findViewById(R.id.previewSurface)
    private val tally: TextView = root.findViewById(R.id.tally)
    private val screenNote: TextView = root.findViewById(R.id.screenNote)
    private val overlayGroup: View = root.findViewById(R.id.overlayGroup)
    private val overlaySpinner: Spinner = root.findViewById(R.id.overlaySpinner)
    private val overlayPlacement: View = root.findViewById(R.id.overlayPlacement)
    private val overlayCornerSpinner: Spinner = root.findViewById(R.id.overlayCorner)
    private val overlaySizeSpinner: Spinner = root.findViewById(R.id.overlaySize)
    private var overlayChoices = emptyList<CameraInfo?>()
    private val overlaySizes = listOf(20, 25, 30, 40, 50)
    private val nameEdit: EditText = root.findViewById(R.id.streamName)
    private val cameraSpinner: Spinner = root.findViewById(R.id.cameraSpinner)
    private val resolutionSpinner: Spinner = root.findViewById(R.id.resolutionSpinner)
    private val fpsSpinner: Spinner = root.findViewById(R.id.fpsSpinner)
    private val qualitySpinner: Spinner = root.findViewById(R.id.qualitySpinner)
    private val micSwitch: Switch = root.findViewById(R.id.micSwitch)
    private val deviceAudioSwitch: Switch = root.findViewById(R.id.deviceAudioSwitch)
    private val micGain: SeekBar = root.findViewById(R.id.micGain)
    private val micGainText: TextView = root.findViewById(R.id.micGainText)
    private val meter: LevelMeter = root.findViewById(R.id.micMeter)
    private val startButton: Button = root.findViewById(R.id.startButton)
    private val status: TextView = root.findViewById(R.id.status)
    private val fullNameText: TextView = root.findViewById(R.id.fullName)

    private var cameras = emptyList<CameraInfo>()
    private var heights = emptyList<Int>()
    private var rates = emptyList<Int>()
    private var active = false
    private var binding = false

    private val qualities = listOf(0, Omt.QUALITY_LOW, Omt.QUALITY_MEDIUM, Omt.QUALITY_HIGH)

    private val tick = object : Runnable {
        override fun run() { refresh(); main.postDelayed(this, 250) }
    }

    init {
        SendEngine.listener = { main.post { refresh() } }
        nameEdit.setText(prefs.streamName)
        nameEdit.addTextChangedListener(object : TextWatcher {
            override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
            override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
            override fun afterTextChanged(s: Editable?) {
                val v = s.toString().replace("(", "").replace(")", "").trim()
                prefs.streamName = v.ifEmpty { "FluxOMT" }
                refresh()
            }
        })
        qualitySpinner.adapter = adapter(listOf("Automatique (suit les récepteurs)", "Économique", "Standard", "Haute"))
        qualitySpinner.setSelection(qualities.indexOf(prefs.quality).coerceAtLeast(0))
        qualitySpinner.onItemSelectedListener = Select { pos ->
            prefs.quality = qualities[pos]
            SendEngine.applyQuality(qualities[pos])
        }
        overlayCornerSpinner.adapter = adapter(listOf("En haut à gauche", "En haut à droite", "En bas à gauche", "En bas à droite"))
        overlayCornerSpinner.setSelection(prefs.overlayCorner.coerceIn(0, 3))
        overlayCornerSpinner.onItemSelectedListener = Select { pos ->
            prefs.overlayCorner = pos
            SendEngine.applyOverlayLayout(prefs.overlayCorner, prefs.overlaySize)
        }
        overlaySizeSpinner.adapter = adapter(overlaySizes.map { "Taille $it %" })
        overlaySizeSpinner.setSelection(overlaySizes.indexOf(prefs.overlaySize).coerceAtLeast(0))
        overlaySizeSpinner.onItemSelectedListener = Select { pos ->
            prefs.overlaySize = overlaySizes[pos]
            SendEngine.applyOverlayLayout(prefs.overlayCorner, prefs.overlaySize)
        }
        overlaySpinner.onItemSelectedListener = Select { pos ->
            if (binding) return@Select
            val id = overlayChoices.getOrNull(pos)?.id
            if (id != prefs.overlayCameraId) {
                prefs.overlayCameraId = id
                overlayPlacement.visibility = if (id != null) View.VISIBLE else View.GONE
                SendEngine.openCamera()
            }
        }
        cameraSpinner.onItemSelectedListener = Select { pos ->
            if (binding) return@Select
            val c = cameras.getOrNull(pos) ?: return@Select
            if (c.id != prefs.cameraId) { prefs.cameraId = c.id; bindCameraOptions(); reopen() }
        }
        resolutionSpinner.onItemSelectedListener = Select { pos ->
            if (binding) return@Select
            val h = heights.getOrNull(pos) ?: return@Select
            if (h != prefs.height) { prefs.height = h; reopen() }
        }
        fpsSpinner.onItemSelectedListener = Select { pos ->
            if (binding) return@Select
            val f = rates.getOrNull(pos) ?: return@Select
            if (f != prefs.fps) { prefs.fps = f; reopen() }
        }
        micSwitch.isChecked = prefs.micEnabled
        micSwitch.setOnCheckedChangeListener { _, on ->
            prefs.micEnabled = on
            SendEngine.micCapture.useMic = on
            SendEngine.micCapture.restart()
        }
        deviceAudioSwitch.isChecked = prefs.deviceAudio
        deviceAudioSwitch.setOnCheckedChangeListener { _, on ->
            prefs.deviceAudio = on
            SendEngine.micCapture.deviceAudio = on
            if (SendEngine.screenActive) SendEngine.micCapture.restart()
        }
        micGain.max = 48
        micGain.progress = prefs.micGainDb + 24
        micGain.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                prefs.micGainDb = progress - 24
                SendEngine.micCapture.gainDb = (progress - 24).toFloat()
                micGainText.text = gainText(progress - 24)
            }
            override fun onStartTrackingTouch(seekBar: SeekBar?) {}
            override fun onStopTrackingTouch(seekBar: SeekBar?) {}
        })
        SendEngine.micCapture.gainDb = prefs.micGainDb.toFloat()
        micGainText.text = gainText(prefs.micGainDb)
        startButton.setOnClickListener {
            if (SendEngine.streaming) onStartStop(false) else onStartStop(true)
        }
        surface.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {}
            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = attachPreview()
            override fun surfaceDestroyed(holder: SurfaceHolder) {
                SendEngine.cameraController.setPreviewSurface(null)
            }
        })
    }

    private fun gainText(db: Int) = when {
        db > 0 -> "+$db dB"
        db < 0 -> "−${-db} dB"
        else -> "0 dB"
    }

    private fun adapter(items: List<String>) =
        ArrayAdapter(activity, R.layout.spinner_item, items).apply { setDropDownViewResource(R.layout.spinner_dropdown) }

    /** Remplit Caméra, Résolution et Images par seconde selon la caméra choisie. */
    private fun bindCameraOptions() {
        binding = true
        cameras = SendEngine.cameras() + CameraInfo(SendEngine.SCREEN, "Écran de l'appareil", false, 0)
        cameraSpinner.adapter = adapter(cameras.map { it.label })
        val cam = cameras.firstOrNull { it.id == prefs.cameraId } ?: cameras.first()
        val screen = cam.id == SendEngine.SCREEN
        surface.visibility = if (screen) View.GONE else View.VISIBLE
        screenNote.visibility = if (screen) View.VISIBLE else View.GONE
        overlayGroup.visibility = if (screen) View.VISIBLE else View.GONE
        deviceAudioSwitch.visibility = if (screen && android.os.Build.VERSION.SDK_INT >= 29) View.VISIBLE else View.GONE
        overlayChoices = listOf<CameraInfo?>(null) + cameras.filter { it.id != SendEngine.SCREEN }
        overlaySpinner.adapter = adapter(overlayChoices.map { it?.label ?: "Aucune" })
        val over = overlayChoices.indexOfFirst { it?.id == prefs.overlayCameraId }.coerceAtLeast(0)
        if (over == 0) prefs.overlayCameraId = null
        overlaySpinner.setSelection(over)
        overlayPlacement.visibility = if (over > 0) View.VISIBLE else View.GONE
        run {
            prefs.cameraId = cam.id
            cameraSpinner.setSelection(cameras.indexOf(cam))
            heights = if (screen) screenHeights() else SendEngine.cameraController.heights(cam.id)
            if (prefs.height !in heights) prefs.height = heights.filter { it <= 1080 }.maxOrNull() ?: heights.first()
            resolutionSpinner.adapter = adapter(heights.map { label(it) })
            resolutionSpinner.setSelection(heights.indexOf(prefs.height))
            rates = if (screen) listOf(24, 25, 30, 50, 60) else SendEngine.cameraController.frameRates(cam.id)
            if (prefs.fps !in rates) prefs.fps = if (30 in rates) 30 else rates.last()
            fpsSpinner.adapter = adapter(rates.map { "$it images/s" })
            fpsSpinner.setSelection(rates.indexOf(prefs.fps))
        }
        // les listes se recréent : laisser passer leur premier « choix » automatique
        main.post { binding = false }
    }

    private fun realSize(): android.graphics.Point {
        val p = android.graphics.Point()
        @Suppress("DEPRECATION")
        activity.windowManager.defaultDisplay.getRealSize(p)
        return p
    }

    /** Écran : le côté court de l'image envoyée, jusqu'à celui de l'écran. */
    private fun screenHeights(): List<Int> {
        val p = realSize()
        val short = minOf(p.x, p.y)
        return (listOf(720, 1080, 1440).filter { it < short } + short).distinct()
    }

    private fun label(h: Int) = if (SendEngine.screenSelected()) {
        val p = realSize()
        val short = minOf(p.x, p.y)
        val w = p.x * h / short and 1.inv()
        val hh = p.y * h / short and 1.inv()
        if (h == short) "$w × $hh (native)" else "$w × $hh"
    } else when (h) {
        720 -> "1280 × 720 (720p)"
        1080 -> "1920 × 1080 (1080p)"
        1440 -> "2560 × 1440 (1440p)"
        2160 -> "3840 × 2160 (4K)"
        else -> "${h * 16 / 9} × $h"
    }

    private fun reopen() {
        SendEngine.openCamera()
        main.postDelayed({ updateAspect() }, 300)
    }

    /** Appelé quand l'onglet devient visible (permissions accordées). */
    fun start(hasCamera: Boolean, hasMic: Boolean) {
        if (active) return
        active = true
        SendEngine.uiActive = true
        bindCameraOptions()
        if (SendEngine.screenSelected()) SendEngine.lastError = null
        else if (hasCamera) SendEngine.openCamera()
        else SendEngine.lastError = "Autorisez l'accès à la caméra pour envoyer son image."
        updateAspect()
        SendEngine.micCapture.useMic = prefs.micEnabled
        SendEngine.micCapture.deviceAudio = prefs.deviceAudio
        if (hasMic && prefs.micEnabled) SendEngine.micCapture.start()
        micSwitch.isEnabled = hasMic
        main.post(tick)
    }

    fun stop() {
        if (!active) return
        active = false
        SendEngine.uiActive = false
        main.removeCallbacks(tick)
        if (!SendEngine.streaming) {
            SendEngine.closeCamera()
            SendEngine.micCapture.stop()
        }
    }

    /** Aperçu dans le sens de l'image envoyée ; panneau en deux colonnes sur un écran large. */
    fun onLayoutChanged(wide: Boolean) {
        layout.orientation = if (wide) LinearLayout.HORIZONTAL else LinearLayout.VERTICAL
        val p = previewBox.layoutParams as LinearLayout.LayoutParams
        val controls = root.findViewById<View>(R.id.sendControls)
        val c = controls.layoutParams as LinearLayout.LayoutParams
        if (wide) {
            p.width = 0; p.height = LinearLayout.LayoutParams.MATCH_PARENT; p.weight = 3f
            c.width = 0; c.height = LinearLayout.LayoutParams.MATCH_PARENT; c.weight = 2f
        } else {
            p.width = LinearLayout.LayoutParams.MATCH_PARENT; p.height = LinearLayout.LayoutParams.WRAP_CONTENT; p.weight = 0f
            c.width = LinearLayout.LayoutParams.MATCH_PARENT; c.height = 0; c.weight = 1f
        }
        previewBox.maxHeight = if (wide) 0 else (activity.resources.displayMetrics.heightPixels * 0.42f).toInt()
        previewBox.layoutParams = p
        controls.layoutParams = c
        updateAspect()
    }

    private fun updateAspect() {
        if (SendEngine.screenSelected()) {
            val p = realSize()
            previewBox.ratio = p.x.toFloat() / p.y
            return
        }
        val s = SendEngine.cameraController.size ?: return
        val rot = SendEngine.rotationFor(SendEngine.cameraController.current)
        val turned = rot == 90 || rot == 270
        previewBox.ratio = if (turned) s.height.toFloat() / s.width else s.width.toFloat() / s.height
        attachPreview()
    }

    /** La surface d'aperçu doit avoir la taille exacte des images de la caméra avant d'entrer dans la session. */
    private fun attachPreview() {
        val s = SendEngine.cameraController.size ?: return
        val h = surface.holder
        if (!h.surface.isValid) return
        val frame = h.surfaceFrame
        if (frame.width() == s.width && frame.height() == s.height) {
            SendEngine.cameraController.setPreviewSurface(h.surface)
        } else {
            SendEngine.cameraController.setPreviewSurface(null)
            h.setFixedSize(s.width, s.height)
        }
    }

    private var lastSize: android.util.Size? = null
    private var lastRotation = -1
    private var lastCamera: CameraInfo? = null

    private fun refresh() {
        val e = SendEngine
        val s = e.cameraController.size
        if (SendEngine.screenSelected()) {
            updateAspect()
            val withCam = prefs.overlayCameraId != null
            screenNote.text = if (live0()) "L'écran de l'appareil est envoyé" + (if (withCam) ", avec la caméra incrustée." else ".")
                else "L'écran de l'appareil sera envoyé" + (if (withCam) ", avec la caméra incrustée" else "") +
                    ".\nAndroid demandera votre accord au démarrage du flux."
        }
        val rot = e.rotationFor(e.cameraController.current)
        if (s != lastSize || rot != lastRotation || e.cameraController.current != lastCamera) {
            lastSize = s; lastRotation = rot; lastCamera = e.cameraController.current; updateAspect()
        } else if (!e.cameraController.hasPreview && active) attachPreview()
        val mic = e.micCapture
        meter.set(mic.peakLeft, mic.peakRight)
        val live = e.streaming
        startButton.text = if (live) "Arrêter le flux" else "Démarrer le flux"
        startButton.setBackgroundResource(if (live) R.drawable.button_stop else R.drawable.button_start)
        for (v in listOf(cameraSpinner, resolutionSpinner, fpsSpinner, nameEdit)) v.isEnabled = !live
        val name = "${SendEngine.deviceName(activity)} (${prefs.streamName})"
        fullNameText.text = "Nom sur le réseau : " + if (live) e.fullName else name
        tally.visibility = if (live && (e.tallyProgram || e.tallyPreview)) View.VISIBLE else View.GONE
        if (e.tallyProgram) { tally.text = "À L'ANTENNE"; tally.setBackgroundColor(Ui.LIVE) }
        else if (e.tallyPreview) { tally.text = "EN PRÉPARATION"; tally.setBackgroundColor(Ui.OK) }
        val err = e.lastError ?: mic.error
        status.text = when {
            live -> {
                val (rx, pv) = e.sender?.videoReceivers() ?: (0 to 0)
                buildString {
                    append("En direct · ").append(Ui.duration(SystemClock.elapsedRealtime() - e.startedAt))
                    e.sender?.let { snd -> localAddresses().takeIf { it.isNotEmpty() }?.let { append(" · ").append(it.joinToString(", ") { a -> "$a:${snd.port}" }) } }
                    if (rx == 0) append(" · en attente d'un récepteur")
                    else {
                        append(" · ").append(if (rx == 1) "1 récepteur" else "$rx récepteurs")
                        if (pv > 0) append(" (").append(if (pv == rx) "en aperçu" else "$pv en aperçu").append(")")
                        append("\n").append("${e.outputWidth} × ${e.outputHeight} · ${Ui.frac(e.fps, 0)} i/s · ${Ui.frac(e.mbps, 0)} Mb/s")
                        append(" · encodage ${Ui.frac(e.encodeMicros / 1000f)} ms")
                    }
                    if (err != null) append("\n").append(err)
                }
            }
            err != null -> "Hors ligne · $err"
            else -> "Hors ligne"
        }
        status.setTextColor(if (live) Ui.TEXT else Ui.TEXT2)
    }

    private fun live0() = SendEngine.streaming

    /** Adresses IPv4 de l'appareil sur le réseau local (Wi-Fi, Ethernet), pour les récepteurs. */
    private fun localAddresses(): List<String> = runCatching {
        java.net.NetworkInterface.getNetworkInterfaces().toList()
            .filter { it.isUp && !it.isLoopback && !it.name.startsWith("rmnet") && !it.name.startsWith("dummy") }
            .flatMap { it.inetAddresses.toList() }
            .filterIsInstance<java.net.Inet4Address>()
            .map { it.hostAddress ?: "" }.filter { it.isNotEmpty() }
    }.getOrDefault(emptyList())

    private class Select(val onPick: (Int) -> Unit) : AdapterView.OnItemSelectedListener {
        override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, id: Long) = onPick(position)
        override fun onNothingSelected(parent: AdapterView<*>?) {}
    }
}

package fr.fluxomt.android.receive

import android.app.Activity
import android.os.Handler
import android.os.Looper
import android.view.View
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.FrameLayout
import android.widget.PopupMenu
import android.widget.Spinner
import android.widget.TextView
import fr.fluxomt.android.Prefs
import fr.fluxomt.android.R
import fr.fluxomt.android.omt.OmtDiscovery
import fr.fluxomt.android.omt.OmtReceiver
import fr.fluxomt.android.omt.OmtSource

/**
 * Onglet « Recevoir » : le Multiviewer. Les sources trouvées remplissent les vignettes libres ; une
 * source affichée sur plusieurs vignettes n'est reçue qu'une fois. On entend la vignette sélectionnée.
 */
class ReceiveController(private val activity: Activity, root: View) : TileView.Host {
    private val prefs = Prefs(activity)
    private val discovery = OmtDiscovery.get(activity)
    private val main = Handler(Looper.getMainLooper())
    private val mosaic = MosaicLayout(activity)
    private val layoutSpinner: Spinner = root.findViewById(R.id.mosaicLayout)
    private val qualitySpinner: Spinner = root.findViewById(R.id.tileQuality)
    private val soundButton: Button = root.findViewById(R.id.soundButton)
    private val countText: TextView = root.findViewById(R.id.sourceCount)
    private val toolbar: View = root.findViewById(R.id.receiveToolbar)
    private val audio = AudioOut()

    private val tiles = mutableListOf<TileView>()
    private var assignments = MutableList<String?>(16) { null }
    private val receivers = mutableMapOf<String, OmtReceiver>()
    private var sources: List<OmtSource> = emptyList()
    private var selected = prefs.selected
    private var active = false
    private var fullscreen = -1

    private var discovered: List<OmtSource> = emptyList()
    /** Sources ajoutées à la main (« hôte:port »), quand la découverte mDNS ne passe pas. */
    private val manual = mutableMapOf<String, OmtSource>()
    private val sourcesListener: (List<OmtSource>) -> Unit = { list -> discovered = list; mergeSources() }

    private fun mergeSources() {
        sources = discovered + manual.values.filter { m -> discovered.none { it.name == m.name } }
        onSources()
    }

    private fun find(name: String) = sources.firstOrNull { it.name == name }
    private val tick = object : Runnable {
        override fun run() {
            tiles.forEach { it.invalidate() }
            main.postDelayed(this, 500)
        }
    }

    private val tileCounts = listOf(1, 2, 4, 9, 16)

    init {
        root.findViewById<FrameLayout>(R.id.mosaicHost).addView(mosaic, FrameLayout.LayoutParams(-1, -1))
        prefs.assignments.forEachIndexed { i, s -> if (i < 16) assignments[i] = s.ifEmpty { null } }
        layoutSpinner.adapter = ArrayAdapter(activity, R.layout.spinner_item, listOf("1 source", "2 sources", "2 × 2", "3 × 3", "4 × 4"))
            .apply { setDropDownViewResource(R.layout.spinner_dropdown) }
        layoutSpinner.setSelection(tileCounts.indexOf(prefs.tiles).coerceAtLeast(0))
        layoutSpinner.onItemSelectedListener = SimpleSelect { pos ->
            if (tileCounts[pos] != prefs.tiles) { prefs.tiles = tileCounts[pos]; buildTiles() }
        }
        qualitySpinner.adapter = ArrayAdapter(activity, R.layout.spinner_item, listOf("Vignettes en aperçu", "Vignettes en pleine qualité"))
            .apply { setDropDownViewResource(R.layout.spinner_dropdown) }
        qualitySpinner.setSelection(if (prefs.tilePreview) 0 else 1)
        qualitySpinner.onItemSelectedListener = SimpleSelect { pos ->
            val p = pos == 0
            if (p != prefs.tilePreview) { prefs.tilePreview = p; updateReceivers() }
        }
        for (entry in prefs.manualSources) {
            val host = entry.substringBeforeLast(':')
            val port = entry.substringAfterLast(':').toIntOrNull() ?: continue
            resolveManual(host, port) { ok -> if (ok) mergeSources() }
        }
        soundButton.setOnClickListener { prefs.soundOn = !prefs.soundOn; updateSound() }
        buildTiles()
    }

    fun start() {
        if (active) return
        active = true
        discovery.addListener(sourcesListener)
        discovery.start()
        updateReceivers()
        main.post(tick)
    }

    fun stop() {
        if (!active) return
        active = false
        main.removeCallbacks(tick)
        discovery.removeListener(sourcesListener)
        discovery.stop()
        receivers.values.forEach { it.close() }
        receivers.clear()
        tiles.forEach { it.receiver = null }
        audio.close()
    }

    /** Retour arrière : quitte le plein écran. Renvoie vrai si c'était le cas. */
    fun onBack(): Boolean {
        if (fullscreen < 0) return false
        setFullscreen(-1)
        return true
    }

    private fun buildTiles() {
        val n = prefs.tiles
        mosaic.removeAllViews()
        tiles.clear()
        for (i in 0 until n) {
            val t = TileView(activity, i, this)
            tiles.add(t)
            mosaic.addView(t)
        }
        if (selected >= n) selected = 0
        fullscreen = -1
        mosaic.fullscreen = -1
        toolbar.visibility = View.VISIBLE
        fillFreeTiles()
        refreshTiles()
        updateReceivers()
    }

    private fun onSources() {
        countText.text = when (sources.size) {
            0 -> "Recherche des sources…"
            1 -> "1 source sur le réseau"
            else -> "${sources.size} sources sur le réseau"
        }
        fillFreeTiles()
        refreshTiles()
        updateReceivers()
    }

    /** Les sources pas encore affichées prennent les vignettes libres, dans l'ordre. */
    private fun fillFreeTiles() {
        val shown = assignments.take(tiles.size).filterNotNull().toSet()
        val waiting = sources.map { it.name }.filter { it !in shown }.toMutableList()
        for (i in tiles.indices) if (assignments[i] == null && waiting.isNotEmpty()) assignments[i] = waiting.removeAt(0)
        save()
    }

    private fun save() {
        prefs.assignments = assignments.map { it ?: "" }
        prefs.selected = selected
    }

    private fun refreshTiles() {
        for ((i, t) in tiles.withIndex()) {
            t.sourceName = assignments[i]
            t.chosen = i == selected && tiles.size > 1
            t.bare = fullscreen == i
        }
    }

    /** Une réception par source affichée ; pleine qualité si une de ses vignettes le demande. */
    private fun updateReceivers() {
        if (!active) return
        val wanted = mutableMapOf<String, Boolean>()      // source -> aperçu suffisant
        for (i in tiles.indices) {
            val name = assignments[i] ?: continue
            if (fullscreen >= 0 && i != fullscreen) continue
            val full = fullscreen == i || tiles.size == 1 || !prefs.tilePreview
            wanted[name] = (wanted[name] ?: true) && !full
        }
        val it = receivers.entries.iterator()
        while (it.hasNext()) {
            val (name, r) = it.next()
            val src = find(name)
            if (name !in wanted || (src != null && (src.port != r.source.port || src.addresses != r.source.addresses))) {
                r.close(); it.remove()
            }
        }
        for ((name, preview) in wanted) {
            val existing = receivers[name]
            if (existing != null) { existing.preview = preview; continue }
            val src = find(name) ?: continue
            val r = OmtReceiver(src, preview)
            r.onPicture = { main.post { tiles.forEachIndexed { i, t -> if (assignments[i] == name) t.postInvalidateOnAnimation() } } }
            receivers[name] = r
        }
        for ((i, t) in tiles.withIndex()) t.receiver = assignments[i]?.let { receivers[it] }
        updateSound()
    }

    private fun updateSound() {
        soundButton.text = if (prefs.soundOn) "Son" else "Muet"
        soundButton.alpha = if (prefs.soundOn) 1f else 0.6f
        val name = assignments.getOrNull(if (fullscreen >= 0) fullscreen else selected)
        for ((n, r) in receivers) {
            r.audioSink = if (prefs.soundOn && n == name) { p, ch, s, rate, _ -> audio.play(p, ch, s, rate) } else null
        }
        if (!prefs.soundOn || name == null || receivers[name] == null) audio.close()
    }

    private fun setFullscreen(i: Int) {
        fullscreen = i
        mosaic.fullscreen = i
        toolbar.visibility = if (i >= 0) View.GONE else View.VISIBLE
        refreshTiles()
        updateReceivers()
    }

    override fun onTileTap(tile: TileView) {
        if (fullscreen >= 0) return
        if (selected != tile.index) {
            selected = tile.index
            save()
            refreshTiles()
            audio.close()
            updateSound()
        }
    }

    override fun onTileDoubleTap(tile: TileView) {
        if (fullscreen >= 0) setFullscreen(-1)
        else if (tile.sourceName != null) { selected = tile.index; save(); setFullscreen(tile.index) }
    }

    override fun onTileLongPress(tile: TileView) {
        val menu = PopupMenu(activity, tile)
        if (sources.isEmpty()) menu.menu.add(0, 0, 0, "Aucune source trouvée").isEnabled = false
        sources.forEachIndexed { i, s -> menu.menu.add(0, i + 1, i, s.name).apply { isCheckable = true; isChecked = s.name == tile.sourceName } }
        menu.menu.add(1, 1001, 1001, "Ajouter une adresse…")
        if (tile.sourceName != null) menu.menu.add(1, 1000, 1000, "Libérer la vignette")
        menu.setOnMenuItemClickListener { item ->
            when {
                item.itemId == 1001 -> { askAddress(tile.index); return@setOnMenuItemClickListener true }
                item.itemId == 1000 -> {
                    val name = assignments[tile.index]
                    assignments[tile.index] = null
                    if (name != null && name in manual && assignments.none { it == name }) {
                        manual.remove(name)
                        prefs.manualSources = prefs.manualSources - name
                        mergeSources()
                    }
                }
                item.itemId in 1..sources.size -> assignments[tile.index] = sources[item.itemId - 1].name
            }
            save()
            refreshTiles()
            updateReceivers()
            true
        }
        menu.show()
    }

    /** Une source par son adresse : « 192.168.1.20:6400 » ou « nom-du-pc:6400 ». */
    private fun askAddress(tileIndex: Int) {
        val edit = android.widget.EditText(activity).apply {
            hint = "192.168.1.20:6400"
            setSingleLine()
            inputType = android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_VARIATION_URI
        }
        val box = FrameLayout(activity).apply {
            val pad = fr.fluxomt.android.ui.Ui.dp(activity, 20f).toInt()
            setPadding(pad, pad / 2, pad, 0)
            addView(edit)
        }
        android.app.AlertDialog.Builder(activity)
            .setTitle("Ajouter une source par son adresse")
            .setMessage("Adresse IP ou nom de l'ordinateur, suivi du port de la source (6400 pour la première d'un ordinateur).")
            .setView(box)
            .setPositiveButton("Ajouter") { _, _ ->
                val text = edit.text.toString().trim().removePrefix("omt://")
                val host = text.substringBeforeLast(':', text).trim()
                val port = text.substringAfterLast(':', "6400").trim().toIntOrNull() ?: 6400
                if (host.isEmpty()) return@setPositiveButton
                resolveManual(host, port) { ok ->
                    if (!ok) {
                        android.widget.Toast.makeText(activity, "Adresse introuvable : $host", android.widget.Toast.LENGTH_LONG).show()
                    } else {
                        prefs.manualSources = prefs.manualSources + "$host:$port"
                        assignments[tileIndex] = "$host:$port"
                        save()
                        mergeSources()
                    }
                }
            }
            .setNegativeButton("Annuler", null)
            .show()
    }

    private fun resolveManual(host: String, port: Int, done: (Boolean) -> Unit) {
        Thread {
            val addresses = runCatching { java.net.InetAddress.getAllByName(host).toList() }.getOrNull()
            main.post {
                if (!addresses.isNullOrEmpty()) manual["$host:$port"] = OmtSource("$host:$port", addresses, port)
                done(!addresses.isNullOrEmpty())
            }
        }.start()
    }

    private class SimpleSelect(val onPick: (Int) -> Unit) : AdapterView.OnItemSelectedListener {
        override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, id: Long) = onPick(position)
        override fun onNothingSelected(parent: AdapterView<*>?) {}
    }
}

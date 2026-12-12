package fr.fluxomt.android

import android.content.Context

/** Réglages retenus d'un lancement à l'autre. */
class Prefs(context: Context) {
    private val p = context.applicationContext.getSharedPreferences("fluxomt", Context.MODE_PRIVATE)

    var streamName: String
        get() = p.getString("streamName", "FluxOMT") ?: "FluxOMT"
        set(v) = p.edit().putString("streamName", v).apply()
    var cameraId: String?
        get() = p.getString("cameraId", null)
        set(v) = p.edit().putString("cameraId", v).apply()
    var height: Int
        get() = p.getInt("height", 1080)
        set(v) = p.edit().putInt("height", v).apply()
    var fps: Int
        get() = p.getInt("fps", 30)
        set(v) = p.edit().putInt("fps", v).apply()
    /** 0 automatique (suit les récepteurs), sinon Omt.QUALITY_LOW / MEDIUM / HIGH. */
    var quality: Int
        get() = p.getInt("quality", 0)
        set(v) = p.edit().putInt("quality", v).apply()
    /** Caméra incrustée sur l'écran (null : aucune). */
    var overlayCameraId: String?
        get() = p.getString("overlayCameraId", null)
        set(v) = p.edit().putString("overlayCameraId", v).apply()
    /** Coin de l'incrustation : 0 haut gauche, 1 haut droite, 2 bas gauche, 3 bas droite. */
    var overlayCorner: Int
        get() = p.getInt("overlayCorner", 3)
        set(v) = p.edit().putInt("overlayCorner", v).apply()
    /** Largeur de l'incrustation, en % du petit côté de l'écran. */
    var overlaySize: Int
        get() = p.getInt("overlaySize", 30)
        set(v) = p.edit().putInt("overlaySize", v).apply()
    var micEnabled: Boolean
        get() = p.getBoolean("micEnabled", true)
        set(v) = p.edit().putBoolean("micEnabled", v).apply()
    /** Pendant le partage de l'écran : envoyer aussi le son des applications. */
    var deviceAudio: Boolean
        get() = p.getBoolean("deviceAudio", true)
        set(v) = p.edit().putBoolean("deviceAudio", v).apply()
    var micGainDb: Int
        get() = p.getInt("micGainDb", 0)
        set(v) = p.edit().putInt("micGainDb", v).apply()

    var tab: Int
        get() = p.getInt("tab", 0)
        set(v) = p.edit().putInt("tab", v).apply()
    /** Mosaïque : nombre de vignettes (1, 2, 4, 9, 16). */
    var tiles: Int
        get() = p.getInt("tiles", 4)
        set(v) = p.edit().putInt("tiles", v).apply()
    /** Vignettes en aperçu (léger) plutôt qu'en pleine qualité. */
    var tilePreview: Boolean
        get() = p.getBoolean("tilePreview", true)
        set(v) = p.edit().putBoolean("tilePreview", v).apply()
    var soundOn: Boolean
        get() = p.getBoolean("soundOn", true)
        set(v) = p.edit().putBoolean("soundOn", v).apply()
    /** Source de chaque vignette, séparées par un saut de ligne (vide : vignette libre). */
    var assignments: List<String>
        get() = (p.getString("assignments", "") ?: "").split('\n')
        set(v) = p.edit().putString("assignments", v.joinToString("\n")).apply()
    /** Sources ajoutées par leur adresse (« hôte:port »). */
    var manualSources: Set<String>
        get() = p.getStringSet("manualSources", emptySet()) ?: emptySet()
        set(v) = p.edit().putStringSet("manualSources", v).apply()
    var selected: Int
        get() = p.getInt("selected", 0)
        set(v) = p.edit().putInt("selected", v).apply()
}

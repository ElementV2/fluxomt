package fr.fluxomt.android

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.util.Log
import org.json.JSONArray
import java.net.HttpURLConnection
import java.net.URL

/**
 * Une fois par jour au plus, demande à GitHub la dernière version Android publiée et propose de la
 * télécharger. L'APK est joint aux versions de FluxOMT (à côté de l'installateur Windows), sous le nom
 * « FluxOMT-Android-X.Y.Z.apk » : la version vient de ce nom. Rien d'autre n'est envoyé. Jamais pendant un direct.
 */
object UpdateChecker {
    private const val RELEASES = "https://api.github.com/repos/ElementV2/fluxomt/releases?per_page=40"
    private val APK_NAME = Regex("""^FluxOMT-Android-(\d+(?:\.\d+)*)\.apk$""", RegexOption.IGNORE_CASE)
    private const val DAY_MS = 24L * 3600 * 1000

    data class Release(val version: String, val apkUrl: String, val pageUrl: String, val notes: String)

    fun checkDaily(activity: Activity, busy: () -> Boolean) {
        val prefs = activity.getSharedPreferences("fluxomt", Context.MODE_PRIVATE)
        val now = System.currentTimeMillis()
        if (now - prefs.getLong("updateCheckedAt", 0) < DAY_MS) return
        Thread {
            val result = runCatching { latest() }.onFailure { Log.i("UpdateChecker", "pas de réponse : ${it.message}") }
            // sans réponse (pas encore de réseau…), on redemandera à la prochaine ouverture
            if (result.isFailure) return@Thread
            prefs.edit().putLong("updateCheckedAt", now).apply()
            val r = result.getOrNull()
            if (r == null || compare(r.version, BuildConfig.VERSION_NAME) <= 0) return@Thread
            if (prefs.getString("updateDismissed", null) == r.version) return@Thread
            Handler(Looper.getMainLooper()).post {
                if (activity.isFinishing || activity.isDestroyed || busy()) return@post
                AlertDialog.Builder(activity)
                    .setTitle("FluxOMT ${r.version} est disponible")
                    .setMessage(buildString {
                        append("Vous avez la version ${BuildConfig.VERSION_NAME}.")
                        // le début des notes, jusqu'au premier titre, sans la mise en forme Markdown
                        val first = r.notes.substringBefore("\n## ").substringBefore("\n### ").replace("**", "").replace("`", "")
                            .lines().joinToString("\n") { if (it.startsWith("- ")) "• " + it.substring(2) else it }.trim()
                        if (first.isNotEmpty()) append("\n\n").append(first.take(600))
                    })
                    .setPositiveButton("Télécharger") { _, _ ->
                        runCatching { activity.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(r.apkUrl))) }
                    }
                    .setNeutralButton("Plus tard", null)
                    .setNegativeButton("Ignorer cette version") { _, _ -> prefs.edit().putString("updateDismissed", r.version).apply() }
                    .show()
            }
        }.apply { isDaemon = true }.start()
    }

    private fun latest(): Release? {
        val c = URL(RELEASES).openConnection() as HttpURLConnection
        c.connectTimeout = 8000
        c.readTimeout = 8000
        c.setRequestProperty("Accept", "application/vnd.github+json")
        c.setRequestProperty("User-Agent", "FluxOMT-Android")
        try {
            if (c.responseCode != 200) throw java.io.IOException("GitHub : ${c.responseCode}")
            val list = JSONArray(c.inputStream.bufferedReader().readText())
            var best: Release? = null
            for (i in 0 until list.length()) {
                val o = list.getJSONObject(i)
                if (o.optBoolean("draft") || o.optBoolean("prerelease")) continue
                val assets = o.optJSONArray("assets") ?: continue
                for (j in 0 until assets.length()) {
                    val a = assets.getJSONObject(j)
                    val v = APK_NAME.matchEntire(a.optString("name"))?.groupValues?.get(1) ?: continue
                    val url = a.optString("browser_download_url")
                    // seulement depuis ce dépôt
                    if (!url.startsWith("https://github.com/ElementV2/fluxomt/releases/download/")) continue
                    if (best == null || compare(v, best.version) > 0) best = Release(v, url, o.optString("html_url"), androidNotes(o.optString("body")))
                }
            }
            return best
        } finally {
            c.disconnect()
        }
    }

    /** Dans les notes d'une version, la partie « ## Android » si elle existe (le reste parle de Windows). */
    private fun androidNotes(body: String): String {
        val i = body.indexOf("## Android")
        if (i < 0) return body
        return body.substring(i).substringAfter('\n').substringBefore("\n## ").trim()
    }

    /** Compare « 1.2.10 » et « 1.2.9 » nombre par nombre. */
    fun compare(a: String, b: String): Int {
        val x = a.split('.').map { it.toIntOrNull() ?: 0 }
        val y = b.split('.').map { it.toIntOrNull() ?: 0 }
        for (i in 0 until maxOf(x.size, y.size)) {
            val d = x.getOrElse(i) { 0 }.compareTo(y.getOrElse(i) { 0 })
            if (d != 0) return d
        }
        return 0
    }
}

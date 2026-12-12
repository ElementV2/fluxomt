package fr.fluxomt.android.omt

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import java.net.Inet4Address
import java.net.InetAddress

/** Une source OMT trouvée sur le réseau : « MACHINE (Nom) », ses adresses et son port. */
data class OmtSource(val name: String, val addresses: List<InetAddress>, val port: Int) {
    val machine: String get() = name.substringBefore(" (").trim()
    val streamName: String get() = name.substringAfter(" (", name).removeSuffix(")")
}

/**
 * Découverte DNS-SD (mDNS) des sources OMT (`_omt._tcp`) par NsdManager, et annonce de l'émetteur de
 * cet appareil. Les résolutions se font une à une (NsdManager refuse les résolutions simultanées
 * avant Android 14). Tout est rapporté sur le fil principal.
 */
class OmtDiscovery(context: Context) {
    private val app = context.applicationContext
    private val nsd = app.getSystemService(Context.NSD_SERVICE) as NsdManager
    private val main = Handler(Looper.getMainLooper())
    private val multicastLock = (app.getSystemService(Context.WIFI_SERVICE) as WifiManager)
        .createMulticastLock("FluxOMT découverte").apply { setReferenceCounted(false) }

    private val sources = linkedMapOf<String, OmtSource>()
    private val pending = ArrayDeque<NsdServiceInfo>()
    private var resolving = false
    private var discovering: NsdManager.DiscoveryListener? = null
    private val listeners = mutableListOf<(List<OmtSource>) -> Unit>()

    fun addListener(l: (List<OmtSource>) -> Unit) { listeners.add(l); l(current()) }
    fun removeListener(l: (List<OmtSource>) -> Unit) { listeners.remove(l) }
    fun current(): List<OmtSource> = sources.values.sortedBy { it.name.lowercase() }
    fun find(name: String): OmtSource? = sources[name]

    private fun publish() { val list = current(); listeners.toList().forEach { it(list) } }

    fun start() {
        if (discovering != null) return
        multicastLock.acquire()
        val l = object : NsdManager.DiscoveryListener {
            override fun onStartDiscoveryFailed(serviceType: String, errorCode: Int) { Log.w(TAG, "découverte impossible : $errorCode") }
            override fun onStopDiscoveryFailed(serviceType: String, errorCode: Int) {}
            override fun onDiscoveryStarted(serviceType: String) {}
            override fun onDiscoveryStopped(serviceType: String) {}
            override fun onServiceFound(info: NsdServiceInfo) {
                main.post { pending.addLast(info); resolveNext() }
            }
            override fun onServiceLost(info: NsdServiceInfo) {
                main.post {
                    val name = unescape(info.serviceName)
                    if (sources.remove(name) != null) publish()
                }
            }
        }
        discovering = l
        nsd.discoverServices(Omt.SERVICE_TYPE, NsdManager.PROTOCOL_DNS_SD, l)
    }

    fun stop() {
        discovering?.let { runCatching { nsd.stopServiceDiscovery(it) } }
        discovering = null
        pending.clear()
        sources.clear()
        if (registration == null && multicastLock.isHeld) multicastLock.release()
        publish()
    }

    private fun resolveNext() {
        if (resolving || discovering == null) return
        val info = pending.removeFirstOrNull() ?: return
        resolving = true
        @Suppress("DEPRECATION")
        nsd.resolveService(info, object : NsdManager.ResolveListener {
            override fun onResolveFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {
                main.post {
                    resolving = false
                    if (errorCode == NsdManager.FAILURE_ALREADY_ACTIVE) pending.addLast(info)
                    main.postDelayed({ resolveNext() }, 50)
                }
            }
            override fun onServiceResolved(serviceInfo: NsdServiceInfo) {
                val addresses: List<InetAddress> = if (Build.VERSION.SDK_INT >= 34) serviceInfo.hostAddresses
                    else listOfNotNull(@Suppress("DEPRECATION") serviceInfo.host)
                main.post {
                    resolving = false
                    val name = unescape(serviceInfo.serviceName)
                    if (addresses.isNotEmpty() && discovering != null) {
                        // IPv4 d'abord : c'est ce que les émetteurs OMT acceptent partout
                        sources[name] = OmtSource(name, addresses.sortedBy { if (it is Inet4Address) 0 else 1 }, serviceInfo.port)
                        publish()
                    }
                    resolveNext()
                }
            }
        })
    }

    // --- annonce de l'émetteur de cet appareil ---

    private var registration: NsdManager.RegistrationListener? = null

    /** Annonce « [fullName] » sur [port]. NsdManager peut renommer en cas de conflit. */
    fun register(fullName: String, port: Int) {
        unregister()
        val info = NsdServiceInfo().apply {
            serviceName = fullName
            serviceType = Omt.SERVICE_TYPE
            setPort(port)
        }
        val l = object : NsdManager.RegistrationListener {
            override fun onRegistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) { Log.w(TAG, "annonce impossible : $errorCode") }
            override fun onUnregistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {}
            override fun onServiceRegistered(serviceInfo: NsdServiceInfo) { Log.i(TAG, "annoncé : ${serviceInfo.serviceName}") }
            override fun onServiceUnregistered(serviceInfo: NsdServiceInfo) {}
        }
        registration = l
        multicastLock.acquire()
        nsd.registerService(info, NsdManager.PROTOCOL_DNS_SD, l)
    }

    fun unregister() {
        registration?.let { runCatching { nsd.unregisterService(it) } }
        registration = null
        if (discovering == null && multicastLock.isHeld) multicastLock.release()
    }

    companion object {
        private const val TAG = "OmtDiscovery"

        @Volatile private var instance: OmtDiscovery? = null
        fun get(context: Context): OmtDiscovery =
            instance ?: synchronized(this) { instance ?: OmtDiscovery(context).also { instance = it } }

        /** Les noms DNS-SD peuvent arriver échappés (« \032 » pour une espace, « \. »). */
        fun unescape(s: String): String {
            if (!s.contains('\\')) return s
            val sb = StringBuilder()
            var i = 0
            while (i < s.length) {
                val c = s[i]
                if (c == '\\' && i + 1 < s.length) {
                    if (i + 3 < s.length && s.substring(i + 1, i + 4).all { it.isDigit() }) {
                        sb.append(s.substring(i + 1, i + 4).toInt().toChar()); i += 4; continue
                    }
                    sb.append(s[i + 1]); i += 2; continue
                }
                sb.append(c); i++
            }
            return sb.toString()
        }
    }
}

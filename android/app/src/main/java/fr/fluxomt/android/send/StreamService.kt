package fr.fluxomt.android.send

import android.Manifest
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.media.projection.MediaProjectionManager
import android.net.wifi.WifiManager
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import fr.fluxomt.android.MainActivity
import fr.fluxomt.android.R

/**
 * Service de premier plan pendant un direct : garde caméra, micro et réseau actifs écran éteint ou
 * application en arrière-plan, et tient le Wi-Fi en mode faible latence (sans économie d'énergie).
 */
class StreamService : Service() {
    private var wifiLock: WifiManager.WifiLock? = null
    private var wakeLock: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            SendEngine.stop()
            if (!SendEngine.uiActive) { SendEngine.closeCamera(); SendEngine.micCapture.stop() }
            stopSelf()
            return START_NOT_STICKY
        }
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel(CHANNEL, "Direct en cours", NotificationManager.IMPORTANCE_LOW))
        val open = PendingIntent.getActivity(this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE)
        val stop = PendingIntent.getService(this, 1, Intent(this, StreamService::class.java).setAction(ACTION_STOP), PendingIntent.FLAG_IMMUTABLE)
        val n = Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_stat_live)
            .setContentTitle("FluxOMT en direct")
            .setContentText(SendEngine.fullName)
            .setContentIntent(open)
            .setOngoing(true)
            .addAction(Notification.Action.Builder(null, "Arrêter le flux", stop).build())
            .build()
        val projectionData: Intent? = if (Build.VERSION.SDK_INT >= 33) intent?.getParcelableExtra(EXTRA_DATA, Intent::class.java)
            else @Suppress("DEPRECATION") intent?.getParcelableExtra(EXTRA_DATA)
        val projectionCode = intent?.getIntExtra(EXTRA_CODE, 0) ?: 0
        if (Build.VERSION.SDK_INT >= 29) {
            val camOk = checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
            var types = if (projectionData != null) ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
                else ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA
            // caméra incrustée sur l'écran
            if (projectionData != null && camOk && fr.fluxomt.android.Prefs(this).overlayCameraId != null)
                types = types or ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA
            if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED)
                types = types or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE
            startForeground(ID, n, types)
        } else {
            startForeground(ID, n)
        }
        // partage de l'écran : le jeton ne s'obtient qu'une fois le service au premier plan
        if (projectionData != null) {
            val pm = getSystemService(MediaProjectionManager::class.java)
            val projection = runCatching { pm.getMediaProjection(projectionCode, projectionData) }.getOrNull()
            if (projection == null) {
                SendEngine.lastError = "Android a refusé le partage de l'écran."
                SendEngine.stop()
                stopSelf()
                return START_NOT_STICKY
            }
            SendEngine.startScreen(projection)
        }
        if (wifiLock == null) {
            val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
            @Suppress("DEPRECATION")
            val mode = if (Build.VERSION.SDK_INT >= 29) WifiManager.WIFI_MODE_FULL_LOW_LATENCY else WifiManager.WIFI_MODE_FULL_HIGH_PERF
            wifiLock = wm.createWifiLock(mode, "FluxOMT direct").apply { setReferenceCounted(false); acquire() }
            wakeLock = getSystemService(PowerManager::class.java)
                .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "FluxOMT:direct").apply { setReferenceCounted(false); acquire() }
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        wifiLock?.release(); wifiLock = null
        wakeLock?.release(); wakeLock = null
        super.onDestroy()
    }

    companion object {
        private const val CHANNEL = "direct"
        private const val ID = 1
        private const val ACTION_STOP = "fr.fluxomt.android.STOP"
        private const val EXTRA_CODE = "projectionCode"
        private const val EXTRA_DATA = "projectionData"

        /** [projectionData] : la réponse d'Android au partage de l'écran (null pour une caméra). */
        fun start(context: Context, projectionCode: Int = 0, projectionData: Intent? = null) {
            val i = Intent(context, StreamService::class.java)
            if (projectionData != null) i.putExtra(EXTRA_CODE, projectionCode).putExtra(EXTRA_DATA, projectionData)
            context.startForegroundService(i)
        }

        fun stop(context: Context) {
            context.stopService(Intent(context, StreamService::class.java))
        }
    }
}

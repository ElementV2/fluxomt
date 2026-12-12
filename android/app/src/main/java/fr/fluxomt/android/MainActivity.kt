package fr.fluxomt.android

import android.Manifest
import android.app.Activity
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.os.Build
import android.os.Bundle
import android.view.Surface
import android.view.View
import android.view.WindowManager
import android.widget.TextView
import fr.fluxomt.android.receive.ReceiveController
import fr.fluxomt.android.send.SendController
import fr.fluxomt.android.send.SendEngine
import fr.fluxomt.android.send.StreamService
import fr.fluxomt.android.ui.Ui

class MainActivity : Activity() {
    private lateinit var prefs: Prefs
    private lateinit var send: SendController
    private lateinit var receive: ReceiveController
    private lateinit var sendPanel: View
    private lateinit var receivePanel: View
    private lateinit var tabSend: TextView
    private lateinit var tabReceive: TextView
    private var started = false
    private var pendingStart = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        SendEngine.init(this)
        prefs = Prefs(this)
        setContentView(R.layout.activity_main)
        sendPanel = findViewById(R.id.sendPanel)
        receivePanel = findViewById(R.id.receivePanel)
        tabSend = findViewById(R.id.tabSend)
        tabReceive = findViewById(R.id.tabReceive)
        findViewById<TextView>(R.id.version).text = "Android · version ${BuildConfig.VERSION_NAME}"
        send = SendController(this, sendPanel) { start -> if (start) startStream() else stopStream() }
        receive = ReceiveController(this, receivePanel)
        tabSend.setOnClickListener { selectTab(0) }
        tabReceive.setOnClickListener { selectTab(1) }
        updateRotation()
        send.onLayoutChanged(isWide())
    }

    private fun isWide(): Boolean {
        val c = resources.configuration
        return c.orientation == Configuration.ORIENTATION_LANDSCAPE || c.smallestScreenWidthDp >= 600 && c.screenWidthDp > c.screenHeightDp
    }

    private fun updateRotation() {
        @Suppress("DEPRECATION")
        val r = (if (Build.VERSION.SDK_INT >= 30) display else windowManager.defaultDisplay)?.rotation ?: Surface.ROTATION_0
        SendEngine.displayRotation = when (r) {
            Surface.ROTATION_90 -> 90
            Surface.ROTATION_180 -> 180
            Surface.ROTATION_270 -> 270
            else -> 0
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        updateRotation()
        send.onLayoutChanged(isWide())
    }

    override fun onStart() {
        super.onStart()
        started = true
        selectTab(prefs.tab)
        UpdateChecker.checkDaily(this) { SendEngine.streaming }
    }

    override fun onStop() {
        started = false
        send.stop()
        receive.stop()
        super.onStop()
    }

    override fun onDestroy() {
        if (!SendEngine.streaming) SendEngine.listener = null
        super.onDestroy()
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        if (prefs.tab == 1 && receive.onBack()) return
        @Suppress("DEPRECATION")
        super.onBackPressed()
    }

    private fun granted(p: String) = checkSelfPermission(p) == PackageManager.PERMISSION_GRANTED

    private fun selectTab(tab: Int) {
        prefs.tab = tab
        tabSend.isSelected = tab == 0
        tabReceive.isSelected = tab == 1
        tabSend.setTextColor(if (tab == 0) Ui.TEXT else Ui.TEXT2)
        tabReceive.setTextColor(if (tab == 1) Ui.TEXT else Ui.TEXT2)
        sendPanel.visibility = if (tab == 0) View.VISIBLE else View.GONE
        receivePanel.visibility = if (tab == 1) View.VISIBLE else View.GONE
        if (!started) return
        if (tab == 0) {
            receive.stop()
            val missing = listOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO).filter { !granted(it) }
            if (missing.isNotEmpty() && !askedThisRun) {
                askedThisRun = true
                requestPermissions(missing.toTypedArray(), REQUEST_MEDIA)
            } else {
                send.start(granted(Manifest.permission.CAMERA), granted(Manifest.permission.RECORD_AUDIO))
            }
        } else {
            send.stop()
            receive.start()
        }
        updateKeepScreenOn()
    }

    private var askedThisRun = false

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQUEST_MEDIA && started && prefs.tab == 0) {
            send.start(granted(Manifest.permission.CAMERA), granted(Manifest.permission.RECORD_AUDIO))
        }
        if (requestCode == REQUEST_NOTIFY && pendingStart) {
            pendingStart = false
            startStream()
        }
    }

    private fun startStream() {
        val screen = SendEngine.screenSelected()
        if (!screen && !granted(Manifest.permission.CAMERA)) {
            requestPermissions(arrayOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO), REQUEST_MEDIA)
            return
        }
        // la notification du direct (Android 13 et plus) : demandée une fois, le flux part de toute façon
        if (Build.VERSION.SDK_INT >= 33 && !granted(Manifest.permission.POST_NOTIFICATIONS) && !askedNotify) {
            askedNotify = true
            pendingStart = true
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), REQUEST_NOTIFY)
            return
        }
        if (screen) {
            // Android demande l'accord à chaque partage de l'écran
            val pm = getSystemService(android.media.projection.MediaProjectionManager::class.java)
            @Suppress("DEPRECATION")
            startActivityForResult(pm.createScreenCaptureIntent(), REQUEST_SCREEN)
            return
        }
        if (SendEngine.start(prefs.streamName)) StreamService.start(this)
        updateKeepScreenOn()
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: android.content.Intent?) {
        @Suppress("DEPRECATION")
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != REQUEST_SCREEN) return
        if (resultCode != RESULT_OK || data == null) {
            SendEngine.lastError = "Partage de l'écran refusé."
            return
        }
        if (SendEngine.start(prefs.streamName)) StreamService.start(this, resultCode, data)
        updateKeepScreenOn()
    }

    private var askedNotify = false

    private fun stopStream() {
        SendEngine.stop()
        StreamService.stop(this)
        updateKeepScreenOn()
    }

    private fun updateKeepScreenOn() {
        if (SendEngine.streaming || prefs.tab == 1) window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        else window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    }

    companion object {
        private const val REQUEST_MEDIA = 1
        private const val REQUEST_NOTIFY = 2
        private const val REQUEST_SCREEN = 3
    }
}

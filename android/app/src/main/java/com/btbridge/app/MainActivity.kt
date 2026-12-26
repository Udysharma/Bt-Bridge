package com.btbridge.app

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.view.Gravity
import android.view.ViewGroup
import android.webkit.WebChromeClient
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.TextView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import org.json.JSONObject
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress

class MainActivity : AppCompatActivity() {

    private lateinit var ipInput: EditText
    private lateinit var findBtn: Button
    private lateinit var connectBtn: Button
    private lateinit var streamBtn: Button
    private lateinit var statusText: TextView
    private lateinit var webView: WebView

    private val handler = Handler(Looper.getMainLooper())
    private val prefs by lazy { getSharedPreferences("bt_bridge", Context.MODE_PRIVATE) }

    private val requestAudioPerm = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { grants ->
        val micOk = grants[Manifest.permission.RECORD_AUDIO] == true ||
            ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED
        if (micOk) {
            launchMediaProjectionPrompt()
        } else {
            statusText.text = "Microphone permission is required for Android playback capture."
        }
    }

    private val projectionLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        if (result.resultCode == Activity.RESULT_OK && result.data != null) {
            val ip = saveAndGetIp()
            val intent = Intent(this, AudioStreamService::class.java).apply {
                action = AudioStreamService.ACTION_START
                putExtra(AudioStreamService.EXTRA_RESULT_CODE, result.resultCode)
                putExtra(AudioStreamService.EXTRA_RESULT_DATA, result.data)
                putExtra(AudioStreamService.EXTRA_TARGET_IP, ip)
                putExtra(AudioStreamService.EXTRA_UDP_PORT, 8766)
                putExtra(AudioStreamService.EXTRA_HTTP_PORT, 8765)
            }
            ContextCompat.startForegroundService(this, intent)
            statusText.text = "Streaming live audio to $ip:8766 over Wi-Fi…"
            updateStreamButton()
        } else {
            statusText.text = "Capture permission cancelled."
        }
    }

    private val statusTick = object : Runnable {
        override fun run() {
            updateStreamButton()
            handler.postDelayed(this, 600)
        }
    }

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.parseColor("#0c0f16"))
            layoutParams = ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }

        val topBar = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.parseColor("#141925"))
            val pad = dp(12)
            setPadding(pad, dp(10), pad, dp(10))
        }

        val titleRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }

        val title = TextView(this).apply {
            text = "Bt-Bridge"
            setTextColor(Color.parseColor("#eef2ff"))
            textSize = 18f
            typeface = Typeface.DEFAULT_BOLD
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }

        streamBtn = Button(this).apply {
            text = "Stream Audio (Wi-Fi)"
            isAllCaps = false
            setTextColor(Color.parseColor("#071022"))
            textSize = 12.5f
            typeface = Typeface.DEFAULT_BOLD
            background = pillDrawable("#2dd4a0")
            setPadding(dp(12), dp(6), dp(12), dp(6))
            setOnClickListener { toggleStreaming() }
        }

        titleRow.addView(title)
        titleRow.addView(streamBtn)

        val ipRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(8), 0, 0)
        }

        ipInput = EditText(this).apply {
            hint = "Laptop IP (e.g. 192.168.29.109)"
            setText(prefs.getString("laptop_ip", "192.168.29.109"))
            setTextColor(Color.parseColor("#eef2ff"))
            setHintTextColor(Color.parseColor("#8b98b8"))
            textSize = 13.5f
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_URI
            background = pillDrawable("#1b2232", "#263047")
            setPadding(dp(12), dp(8), dp(12), dp(8))
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                marginEnd = dp(8)
            }
        }

        findBtn = Button(this).apply {
            text = "Find"
            isAllCaps = false
            setTextColor(Color.parseColor("#eef2ff"))
            textSize = 13f
            typeface = Typeface.DEFAULT_BOLD
            background = pillDrawable("#1b2232", "#3d4d70")
            setPadding(dp(11), dp(8), dp(11), dp(8))
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { marginEnd = dp(6) }
            setOnClickListener { autoDiscoverLaptop() }
        }

        connectBtn = Button(this).apply {
            text = "Connect"
            isAllCaps = false
            setTextColor(Color.parseColor("#071022"))
            textSize = 13f
            typeface = Typeface.DEFAULT_BOLD
            background = pillDrawable("#5b8cff")
            setPadding(dp(14), dp(8), dp(14), dp(8))
            setOnClickListener { loadRemoteUi() }
        }

        ipRow.addView(ipInput)
        ipRow.addView(findBtn)
        ipRow.addView(connectBtn)

        statusText = TextView(this).apply {
            text = "Same Wi-Fi required • No phone Bluetooth needed when streaming"
            setTextColor(Color.parseColor("#8b98b8"))
            textSize = 11.5f
            setPadding(0, dp(6), 0, 0)
        }

        topBar.addView(titleRow)
        topBar.addView(ipRow)
        topBar.addView(statusText)

        webView = WebView(this).apply {
            setBackgroundColor(Color.parseColor("#0c0f16"))
            settings.javaScriptEnabled = true
            settings.domStorageEnabled = true
            settings.mediaPlaybackRequiresUserGesture = false
            webViewClient = WebViewClient()
            webChromeClient = WebChromeClient()
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                0,
                1f
            )
        }

        root.addView(topBar)
        root.addView(webView)
        setContentView(root)

        loadRemoteUi()
        autoDiscoverLaptop(silentIfMissing = true)
    }

    private fun autoDiscoverLaptop(silentIfMissing: Boolean = false) {
        if (!silentIfMissing) {
            statusText.text = "Searching Wi-Fi for Bt-Bridge laptop…"
        }
        Thread {
            var foundIp: String? = null
            var foundName: String? = null
            var sock: DatagramSocket? = null
            try {
                sock = DatagramSocket()
                sock.broadcast = true
                sock.soTimeout = 1400
                val payload = "BTB_DISCOVER".toByteArray()
                val dest = InetAddress.getByName("255.255.255.255")
                sock.send(DatagramPacket(payload, payload.size, dest, 8767))
                val buf = ByteArray(512)
                val reply = DatagramPacket(buf, buf.size)
                sock.receive(reply)
                val text = String(reply.data, 0, reply.length)
                val json = JSONObject(text)
                if (json.optString("app") == "Bt-Bridge") {
                    foundIp = reply.address.hostAddress
                    foundName = json.optString("name", "Laptop")
                }
            } catch (_: Exception) {
            } finally {
                try { sock?.close() } catch (_: Exception) {}
            }

            runOnUiThread {
                if (!foundIp.isNullOrEmpty()) {
                    val prev = prefs.getString("laptop_ip", "")
                    prefs.edit().putString("laptop_ip", foundIp).apply()
                    ipInput.setText(foundIp)
                    statusText.text = "Found $foundName at $foundIp!"
                    if (!silentIfMissing || prev != foundIp) {
                        webView.loadUrl("http://$foundIp:8765")
                    }
                } else if (!silentIfMissing) {
                    statusText.text = "Laptop not found automatically. Enter the IP shown in Bt-Bridge."
                }
            }
        }.start()
    }

    override fun onResume() {
        super.onResume()
        handler.post(statusTick)
    }

    override fun onPause() {
        handler.removeCallbacks(statusTick)
        super.onPause()
    }

    private fun saveAndGetIp(): String {
        val cleaned = ipInput.text.toString()
            .trim()
            .removePrefix("http://")
            .removePrefix("https://")
            .substringBefore("/")
            .substringBefore(":")
            .ifEmpty { "192.168.29.109" }
        prefs.edit().putString("laptop_ip", cleaned).apply()
        ipInput.setText(cleaned)
        return cleaned
    }

    private fun loadRemoteUi() {
        val ip = saveAndGetIp()
        val url = "http://$ip:8765"
        statusText.text = "Opening $url …"
        webView.loadUrl(url)
    }

    private fun toggleStreaming() {
        if (AudioStreamService.isStreaming.get()) {
            val stopIntent = Intent(this, AudioStreamService::class.java).apply {
                action = AudioStreamService.ACTION_STOP
            }
            startService(stopIntent)
            statusText.text = "Wi-Fi audio stream stopped."
            updateStreamButton()
            return
        }

        val perms = mutableListOf(Manifest.permission.RECORD_AUDIO)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            perms.add(Manifest.permission.POST_NOTIFICATIONS)
        }
        val missing = perms.filter {
            ContextCompat.checkSelfPermission(this, it) != PackageManager.PERMISSION_GRANTED
        }
        if (missing.isNotEmpty()) {
            requestAudioPerm.launch(missing.toTypedArray())
        } else {
            launchMediaProjectionPrompt()
        }
    }

    private fun launchMediaProjectionPrompt() {
        val mpMgr = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        projectionLauncher.launch(mpMgr.createScreenCaptureIntent())
    }

    private fun updateStreamButton() {
        val streaming = AudioStreamService.isStreaming.get()
        if (streaming) {
            streamBtn.text = "Stop Stream"
            streamBtn.background = pillDrawable("#f2636f")
            streamBtn.setTextColor(Color.WHITE)
            statusText.text = "LIVE: Streaming phone audio → ${AudioStreamService.currentTargetIp}:8766"
        } else {
            streamBtn.text = "Stream Audio (Wi-Fi)"
            streamBtn.background = pillDrawable("#2dd4a0")
            streamBtn.setTextColor(Color.parseColor("#071022"))
            val err = AudioStreamService.lastError
            if (!err.isNullOrEmpty()) {
                statusText.text = "Stream error: $err"
            }
        }
    }

    private fun pillDrawable(fillHex: String, strokeHex: String? = null): GradientDrawable {
        return GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(10).toFloat()
            setColor(Color.parseColor(fillHex))
            if (strokeHex != null) setStroke(dp(1), Color.parseColor(strokeHex))
        }
    }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()
}

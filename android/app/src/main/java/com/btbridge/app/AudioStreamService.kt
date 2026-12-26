package com.btbridge.app

import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.IBinder
import androidx.core.app.NotificationCompat
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.HttpURLConnection
import java.net.InetAddress
import java.net.URL
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicBoolean

class AudioStreamService : Service() {

    companion object {
        const val ACTION_START = "com.btbridge.app.ACTION_START"
        const val ACTION_STOP = "com.btbridge.app.ACTION_STOP"
        const val EXTRA_RESULT_CODE = "result_code"
        const val EXTRA_RESULT_DATA = "result_data"
        const val EXTRA_TARGET_IP = "target_ip"
        const val EXTRA_UDP_PORT = "udp_port"
        const val EXTRA_HTTP_PORT = "http_port"

        private const val CHANNEL_ID = "bt_bridge_stream"
        private const val NOTIF_ID = 4201
        private const val SAMPLE_RATE = 48000
        private const val CHANNELS = 2
        private const val FRAMES_PER_PACKET = 256 // 5.33 ms = 1024 PCM bytes + 12 header = 1036 bytes (< MTU)
        private const val HEADER_SIZE = 12
        private val MAGIC = byteArrayOf('B'.code.toByte(), 'T'.code.toByte(), 'B'.code.toByte(), '1'.code.toByte())

        val isStreaming = AtomicBoolean(false)
        @Volatile
        var currentTargetIp: String = ""
        @Volatile
        var lastError: String? = null
    }

    private var mediaProjection: MediaProjection? = null
    private var audioRecord: AudioRecord? = null
    private var streamThread: Thread? = null
    private var udpSocket: DatagramSocket? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                stopStreaming()
                stopSelf()
                return START_NOT_STICKY
            }
            ACTION_START -> {
                val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, 0)
                val resultData: Intent? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(EXTRA_RESULT_DATA)
                }
                val targetIp = intent.getStringExtra(EXTRA_TARGET_IP).orEmpty().trim()
                val udpPort = intent.getIntExtra(EXTRA_UDP_PORT, 8766)
                val httpPort = intent.getIntExtra(EXTRA_HTTP_PORT, 8765)

                if (resultData == null || targetIp.isEmpty()) {
                    lastError = "Missing projection permission or laptop IP."
                    stopSelf()
                    return START_NOT_STICKY
                }

                startAsForeground(targetIp)
                startStreaming(resultCode, resultData, targetIp, udpPort, httpPort)
            }
        }
        return START_NOT_STICKY
    }

    private fun startAsForeground(targetIp: String) {
        val notif = buildNotification("Streaming phone audio to $targetIp over Wi-Fi")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION)
        } else {
            startForeground(NOTIF_ID, notif)
        }
    }

    @SuppressLint("MissingPermission")
    private fun startStreaming(resultCode: Int, resultData: Intent, targetIp: String, udpPort: Int, httpPort: Int) {
        stopStreaming()
        lastError = null
        currentTargetIp = targetIp

        try {
            val mpMgr = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
            val projection = mpMgr.getMediaProjection(resultCode, resultData)
            if (projection == null) {
                lastError = "Could not obtain MediaProjection."
                stopSelf()
                return
            }
            projection.registerCallback(object : MediaProjection.Callback() {
                override fun onStop() {
                    stopStreaming()
                    stopSelf()
                }
            }, null)
            mediaProjection = projection

            val captureConfig = AudioPlaybackCaptureConfiguration.Builder(projection)
                .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                .addMatchingUsage(AudioAttributes.USAGE_GAME)
                .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
                .build()

            val audioFormat = AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(SAMPLE_RATE)
                .setChannelMask(AudioFormat.CHANNEL_IN_STEREO)
                .build()

            val minBuf = AudioRecord.getMinBufferSize(
                SAMPLE_RATE,
                AudioFormat.CHANNEL_IN_STEREO,
                AudioFormat.ENCODING_PCM_16BIT
            )
            val record = AudioRecord.Builder()
                .setAudioFormat(audioFormat)
                .setBufferSizeInBytes(maxOf(minBuf * 2, FRAMES_PER_PACKET * CHANNELS * 2 * 4))
                .setAudioPlaybackCaptureConfig(captureConfig)
                .build()

            if (record.state != AudioRecord.STATE_INITIALIZED) {
                lastError = "AudioRecord failed to initialize."
                record.release()
                stopSelf()
                return
            }

            audioRecord = record
            val socket = DatagramSocket()
            udpSocket = socket
            isStreaming.set(true)

            // Ask laptop Bt-Bridge to switch to Wi-Fi Live mode (best-effort).
            Thread { switchLaptopToWifiSource(targetIp, httpPort) }.start()

            record.startRecording()
            streamThread = Thread({
                val pcmBytesPerPacket = FRAMES_PER_PACKET * CHANNELS * 2
                val pcmBuf = ByteArray(pcmBytesPerPacket)
                val packetBuf = ByteArray(HEADER_SIZE + pcmBytesPerPacket)
                val header = ByteBuffer.wrap(packetBuf, 0, HEADER_SIZE).order(ByteOrder.LITTLE_ENDIAN)
                var seq = 0
                try {
                    val destAddr = InetAddress.getByName(targetIp)
                    val packet = DatagramPacket(packetBuf, packetBuf.size, destAddr, udpPort)
                    while (isStreaming.get()) {
                        var readTotal = 0
                        while (readTotal < pcmBytesPerPacket && isStreaming.get()) {
                            val r = record.read(pcmBuf, readTotal, pcmBytesPerPacket - readTotal)
                            if (r > 0) {
                                readTotal += r
                            } else {
                                break
                            }
                        }
                        if (readTotal <= 0 || !isStreaming.get()) continue

                        header.clear()
                        header.put(MAGIC)
                        header.putInt(SAMPLE_RATE)
                        header.put(CHANNELS.toByte())
                        header.put(0.toByte())
                        header.putShort((seq and 0xFFFF).toShort())
                        seq++

                        System.arraycopy(pcmBuf, 0, packetBuf, HEADER_SIZE, readTotal)
                        packet.length = HEADER_SIZE + readTotal
                        socket.send(packet)
                    }
                } catch (exc: Exception) {
                    if (isStreaming.get()) {
                        lastError = exc.message ?: "UDP stream error"
                    }
                }
            }, "BtBridgeUdpStream").apply {
                priority = Thread.MAX_PRIORITY
                start()
            }
        } catch (exc: Exception) {
            lastError = exc.message ?: "Failed to start audio capture"
            stopStreaming()
            stopSelf()
        }
    }

    private fun switchLaptopToWifiSource(targetIp: String, httpPort: Int) {
        try {
            val url = URL("http://$targetIp:$httpPort/api/config")
            val conn = url.openConnection() as HttpURLConnection
            conn.requestMethod = "POST"
            conn.connectTimeout = 2000
            conn.readTimeout = 2000
            conn.doOutput = true
            conn.setRequestProperty("Content-Type", "application/json")
            conn.outputStream.use { it.write("""{"source_kind":"wifi"}""".toByteArray()) }
            conn.responseCode
            conn.disconnect()

            val startUrl = URL("http://$targetIp:$httpPort/api/start")
            val sConn = startUrl.openConnection() as HttpURLConnection
            sConn.requestMethod = "POST"
            sConn.connectTimeout = 2000
            sConn.readTimeout = 2000
            sConn.doOutput = true
            sConn.setRequestProperty("Content-Type", "application/json")
            sConn.outputStream.use { it.write("{}".toByteArray()) }
            sConn.responseCode
            sConn.disconnect()
        } catch (_: Exception) {
            // Laptop may already be in Wi-Fi mode or temporarily unreachable.
        }
    }

    private fun stopStreaming() {
        isStreaming.set(false)
        try {
            audioRecord?.stop()
        } catch (_: Exception) {
        }
        try {
            audioRecord?.release()
        } catch (_: Exception) {
        }
        audioRecord = null
        try {
            udpSocket?.close()
        } catch (_: Exception) {
        }
        udpSocket = null
        try {
            mediaProjection?.stop()
        } catch (_: Exception) {
        }
        mediaProjection = null
        streamThread = null
    }

    override fun onDestroy() {
        stopStreaming()
        super.onDestroy()
    }

    private fun createNotificationChannel() {
        val mgr = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        val channel = NotificationChannel(
            CHANNEL_ID,
            "Bt-Bridge Wi-Fi Audio Stream",
            NotificationManager.IMPORTANCE_LOW
        )
        mgr.createNotificationChannel(channel)
    }

    private fun buildNotification(text: String): Notification {
        val openIntent = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE
        )
        val stopIntent = PendingIntent.getService(
            this,
            1,
            Intent(this, AudioStreamService::class.java).apply { action = ACTION_STOP },
            PendingIntent.FLAG_IMMUTABLE
        )
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.stat_sys_headset)
            .setContentTitle("Bt-Bridge")
            .setContentText(text)
            .setContentIntent(openIntent)
            .setOngoing(true)
            .addAction(android.R.drawable.ic_media_pause, "Stop", stopIntent)
            .build()
    }
}

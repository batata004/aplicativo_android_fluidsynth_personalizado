package com.fluidsynth_personalizado

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.IBinder
import androidx.core.app.ServiceCompat

/** Mantém áudio + MIDI vivos com a tela apagada. */
class ServicoSynth : Service() {
    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        getSystemService(NotificationManager::class.java)
            .createNotificationChannel(NotificationChannel("sf", "Sintetizador", NotificationManager.IMPORTANCE_LOW))
        val n = Notification.Builder(this, "sf")
            .setContentTitle("FluidSynth Personalizado ativo")
            .setContentText("Recebendo MIDI")
            .setSmallIcon(android.R.drawable.ic_media_play)
            .build()
        ServiceCompat.startForeground(this, 1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK)
        Motor.iniciar(applicationContext)
        EntradaMidi.iniciar(applicationContext)
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        EntradaMidi.parar()
        Motor.parar()
        super.onDestroy()
    }
}

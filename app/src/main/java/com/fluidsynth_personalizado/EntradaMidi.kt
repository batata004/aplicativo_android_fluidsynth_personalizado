package com.fluidsynth_personalizado

import android.annotation.SuppressLint
import android.bluetooth.BluetoothManager
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.media.midi.MidiDevice
import android.media.midi.MidiDeviceInfo
import android.media.midi.MidiManager
import android.media.midi.MidiReceiver
import android.os.Handler
import android.os.Looper
import android.os.ParcelUuid

/** Recebe MIDI de dispositivos USB, apps virtuais e Bluetooth LE MIDI (ex.: Casio WU-BT10). */
object EntradaMidi {
    private var mm: MidiManager? = null
    private val h = Handler(Looper.getMainLooper())
    private val abertos = HashMap<Int, MidiDevice>()
    private val bleVistos = HashSet<String>()

    private val receptor = object : MidiReceiver() {
        override fun onSend(msg: ByteArray, offset: Int, count: Int, timestamp: Long) {
            Native.midi(msg, offset, count)
        }
    }

    private val callback = object : MidiManager.DeviceCallback() {
        override fun onDeviceAdded(info: MidiDeviceInfo) { abrir(info) }
        override fun onDeviceRemoved(info: MidiDeviceInfo) {
            abertos.remove(info.id)?.close()
            atualizarLista()
        }
    }

    @Suppress("DEPRECATION")
    fun iniciar(ctx: Context) {
        val m = ctx.getSystemService(Context.MIDI_SERVICE) as MidiManager
        mm = m
        m.devices.forEach { abrir(it) }
        m.registerDeviceCallback(callback, h)
    }

    fun parar() {
        mm?.unregisterDeviceCallback(callback)
        abertos.values.forEach { runCatching { it.close() } }
        abertos.clear(); bleVistos.clear()
        atualizarLista()
        mm = null
    }

    private fun abrir(info: MidiDeviceInfo) {
        if (info.outputPortCount == 0 || abertos.containsKey(info.id)) return
        mm?.openDevice(info, { d -> if (d != null) registrar(d) }, h)
    }

    private fun registrar(d: MidiDevice) {
        val info = d.info
        if (abertos.containsKey(info.id)) { d.close(); return }
        abertos[info.id] = d
        repeat(info.outputPortCount) { d.openOutputPort(it)?.connect(receptor) }
        atualizarLista()
    }

    private fun atualizarLista() {
        val nomes = abertos.values.map {
            it.info.properties.getString(MidiDeviceInfo.PROPERTY_NAME) ?: "MIDI ${it.info.id}"
        }
        Estado.dispositivos.clear()
        Estado.dispositivos.addAll(nomes)
    }

    /** Procura periféricos BLE-MIDI por 10 s e conecta. O adaptador precisa estar ligado/anunciando. */
    @SuppressLint("MissingPermission")
    fun escanearBle(ctx: Context) {
        val scanner = ctx.getSystemService(BluetoothManager::class.java).adapter?.bluetoothLeScanner ?: return
        val filtro = ScanFilter.Builder()
            .setServiceUuid(ParcelUuid.fromString("03B80E5A-EDE8-4B33-A751-6CE34EC4C700")).build()
        val cb = object : ScanCallback() {
            override fun onScanResult(tipo: Int, r: ScanResult) {
                val dev = r.device
                if (bleVistos.add(dev.address)) {
                    mm?.openBluetoothDevice(dev, { d -> if (d != null) registrar(d) else bleVistos.remove(dev.address) }, h)
                }
            }
        }
        scanner.startScan(listOf(filtro), ScanSettings.Builder().build(), cb)
        h.postDelayed({ scanner.stopScan(cb) }, 10_000)
    }
}

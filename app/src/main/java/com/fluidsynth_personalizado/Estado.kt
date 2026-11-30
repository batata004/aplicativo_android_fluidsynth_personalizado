package com.fluidsynth_personalizado

import android.content.Context
import android.media.AudioManager
import android.net.Uri
import android.provider.OpenableColumns
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

data class Preset(val banco: Int, val prog: Int, val nome: String)
data class CfgCanal(val fonte: String? = null, val banco: Int = 0, val prog: Int = 0, val nome: String = "")

object Estado {
    val fontes = mutableStateListOf<String>()
    val canais = mutableStateListOf<CfgCanal>().apply { repeat(16) { add(CfgCanal()) } }
    val presets = mutableStateMapOf<String, List<Preset>>()
    val dispositivos = mutableStateListOf<String>()
    val ligado = mutableStateOf(false)
    val ocupado = mutableStateOf(false)
    val ganho = mutableStateOf(0.8f)

    // Reverb global (padrões do FluidSynth). Envio = CC 91 aplicado nos 16 canais.
    val reverbLigado = mutableStateOf(true)
    val reverbSala = mutableStateOf(0.2f)      // 0.0 .. 1.2
    val reverbAmort = mutableStateOf(0.0f)     // 0.0 .. 1.0
    val reverbLarg = mutableStateOf(0.5f)      // 0.0 .. 100.0
    val reverbNivel = mutableStateOf(0.9f)     // 0.0 .. 1.0
    val reverbEnvio = mutableStateOf(40f)      // 0 .. 127

    private val ids = HashMap<String, Int>()
    private lateinit var ctx: Context
    private var iniciado = false
    var taxa = 48000
        private set

    private val prefs get() = ctx.getSharedPreferences("sfmixer", Context.MODE_PRIVATE)
    private val pasta get() = File(ctx.filesDir, "soundfonts").apply { mkdirs() }

    fun iniciar(c: Context) {
        if (iniciado) return
        iniciado = true
        ctx = c.applicationContext
        taxa = ctx.getSystemService(AudioManager::class.java)
            .getProperty(AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE)?.toIntOrNull() ?: 48000
        restaurar()
        ocupado.value = true
        Thread {
            Native.init(taxa)
            Native.ganho(ganho.value)
            aplicarReverb()
            pasta.listFiles { f -> f.extension.lowercase() in setOf("sf2", "sf3") }?.sortedBy { it.name }?.forEach {
                if (carregarFonte(it.name)) fontes.add(it.name)
            }
            canais.forEachIndexed { i, cfg -> aplicar(i, cfg) }
            ocupado.value = false
        }.start()
    }

    @Synchronized
    private fun carregarFonte(nome: String): Boolean {
        if (ids.containsKey(nome)) return true
        val id = Native.carregar(File(pasta, nome).absolutePath)
        if (id < 0) return false
        ids[nome] = id
        presets[nome] = Native.presets(id).mapNotNull {
            val p = it.split(":", limit = 3)
            if (p.size == 3) Preset(p[0].toInt(), p[1].toInt(), p[2]) else null
        }
        return true
    }

    fun importar(uri: Uri) {
        ocupado.value = true
        Thread {
            try {
                val nome = ctx.contentResolver.query(uri, null, null, null, null)?.use {
                    if (it.moveToFirst()) it.getString(it.getColumnIndexOrThrow(OpenableColumns.DISPLAY_NAME)) else null
                } ?: "fonte_${System.currentTimeMillis()}.sf2"
                val limpo = nome.replace(Regex("[^A-Za-z0-9._ -]"), "_")
                val destino = File(pasta, limpo)
                ctx.contentResolver.openInputStream(uri)!!.use { i -> destino.outputStream().use { o -> i.copyTo(o) } }
                if (carregarFonte(limpo) && limpo !in fontes) fontes.add(limpo)
            } finally {
                ocupado.value = false
            }
        }.start()
    }

    private fun aplicar(i: Int, c: CfgCanal) {
        val id = c.fonte?.let { ids[it] } ?: return
        Native.definirCanal(i, id, c.banco, c.prog)
    }

    fun trocarFonte(i: Int, fonte: String) {
        val lista = presets[fonte].orEmpty()
        // canal 10 (índice 9) começa num kit de bateria (banco 128); os outros, num instrumento normal
        val p = lista.firstOrNull { (it.banco == 128) == (i == 9) } ?: lista.firstOrNull() ?: return
        escolher(i, fonte, p)
    }

    fun escolher(i: Int, fonte: String, p: Preset) {
        val cfg = CfgCanal(fonte, p.banco, p.prog, p.nome)
        canais[i] = cfg
        aplicar(i, cfg)
        salvar()
    }

    fun definirGanho(g: Float) { ganho.value = g; Native.ganho(g) }

    fun aplicarReverb() {
        Native.reverb(reverbLigado.value, reverbSala.value, reverbAmort.value, reverbLarg.value, reverbNivel.value)
        val v = reverbEnvio.value.toInt().coerceIn(0, 127)
        for (c in 0 until 16) Native.midi(byteArrayOf((0xB0 or c).toByte(), 91, v.toByte()), 0, 3)
        prefs.edit()
            .putBoolean("rv_on", reverbLigado.value).putFloat("rv_sala", reverbSala.value)
            .putFloat("rv_amort", reverbAmort.value).putFloat("rv_larg", reverbLarg.value)
            .putFloat("rv_nivel", reverbNivel.value).putFloat("rv_envio", reverbEnvio.value).apply()
    }

    fun reverbPadrao() {
        reverbLigado.value = true; reverbSala.value = 0.2f; reverbAmort.value = 0f
        reverbLarg.value = 0.5f; reverbNivel.value = 0.9f; reverbEnvio.value = 40f
        aplicarReverb()
    }

    private fun salvar() {
        val arr = JSONArray()
        canais.forEach {
            arr.put(JSONObject().put("f", it.fonte ?: "").put("b", it.banco).put("p", it.prog).put("n", it.nome))
        }
        prefs.edit().putString("canais", arr.toString()).apply()
    }

    private fun restaurar() {
        reverbLigado.value = prefs.getBoolean("rv_on", true)
        reverbSala.value = prefs.getFloat("rv_sala", 0.2f)
        reverbAmort.value = prefs.getFloat("rv_amort", 0f)
        reverbLarg.value = prefs.getFloat("rv_larg", 0.5f)
        reverbNivel.value = prefs.getFloat("rv_nivel", 0.9f)
        reverbEnvio.value = prefs.getFloat("rv_envio", 40f)
        val s = prefs.getString("canais", null) ?: return
        val arr = JSONArray(s)
        for (i in 0 until minOf(16, arr.length())) {
            val o = arr.getJSONObject(i)
            val f = o.getString("f")
            canais[i] = CfgCanal(f.ifEmpty { null }, o.getInt("b"), o.getInt("p"), o.getString("n"))
        }
    }
}

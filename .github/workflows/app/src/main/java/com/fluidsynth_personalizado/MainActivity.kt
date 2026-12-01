package com.fluidsynth_personalizado

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        Estado.iniciar(this)
        setContent {
            MaterialTheme(colorScheme = darkColorScheme()) {
                Surface(Modifier.fillMaxSize()) { Tela() }
            }
        }
    }
}

@Composable
fun Tela() {
    val seletor = rememberLauncherForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { uris ->
        uris.forEach { Estado.importar(it) }
    }

    LazyColumn(
        Modifier.statusBarsPadding().padding(12.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp)
    ) {
        item {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text("FluidSynth Personalizado", style = MaterialTheme.typography.headlineSmall)
                Button(onClick = { seletor.launch(arrayOf("*/*")) }) { Text("Importar SF2") }
                if (Estado.ocupado.value) LinearProgressIndicator(Modifier.fillMaxWidth())
                Text(
                    if (Estado.conectado.value) "🟢 App MIDI conectado — recebendo comandos"
                    else "Porta MIDI IN \"FluidSynth Personalizado\" ativa — aguardando um app se conectar"
                )
                Text("Volume")
                Slider(Estado.ganho.value, { Estado.definirGanho(it) }, valueRange = 0f..2f)
            }
        }
        item { CartaoReverb() }
        itemsIndexed(Estado.canais) { i, c -> CartaoCanal(i, c) }
    }
}

@Composable
fun CartaoCanal(i: Int, c: CfgCanal) {
    var menuFonte by remember { mutableStateOf(false) }
    var menuPreset by remember { mutableStateOf(false) }
    Card(Modifier.fillMaxWidth()) {
        Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
            Text("Canal ${i + 1}" + if (i == 9) " (percussão GM)" else "", style = MaterialTheme.typography.titleSmall)
            Box {
                OutlinedButton(onClick = { menuFonte = true }) { Text(c.fonte ?: "Escolher SoundFont") }
                DropdownMenu(menuFonte, { menuFonte = false }) {
                    Estado.fontes.forEach { f ->
                        DropdownMenuItem(text = { Text(f) }, onClick = { menuFonte = false; Estado.trocarFonte(i, f) })
                    }
                }
            }
            Box {
                OutlinedButton(onClick = { menuPreset = true }, enabled = c.fonte != null) {
                    Text(if (c.nome.isEmpty()) "Escolher instrumento" else "%03d:%03d  %s".format(c.banco, c.prog, c.nome))
                }
                DropdownMenu(menuPreset, { menuPreset = false }, modifier = Modifier.heightIn(max = 420.dp)) {
                    Estado.presets[c.fonte].orEmpty().forEach { p ->
                        DropdownMenuItem(
                            text = { Text("%03d:%03d  %s".format(p.banco, p.prog, p.nome)) },
                            onClick = { menuPreset = false; Estado.escolher(i, c.fonte!!, p) }
                        )
                    }
                }
            }
        }
    }
}


@Composable
fun CartaoReverb() {
    Card(Modifier.fillMaxWidth()) {
        Column(Modifier.padding(12.dp)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text("Reverb global (todos os canais)", Modifier.weight(1f), style = MaterialTheme.typography.titleSmall)
                Switch(Estado.reverbLigado.value, { Estado.reverbLigado.value = it; Estado.aplicarReverb() })
            }
            Ajuste("Tamanho da sala", Estado.reverbSala, 0f..1.2f)
            Ajuste("Amortecimento", Estado.reverbAmort, 0f..1f)
            Ajuste("Largura estéreo", Estado.reverbLarg, 0f..100f, 1)
            Ajuste("Nível do reverb", Estado.reverbNivel, 0f..1f)
            Ajuste("Envio por canal (CC 91)", Estado.reverbEnvio, 0f..127f, 0)
            TextButton(onClick = { Estado.reverbPadrao() }) { Text("Restaurar padrão") }
        }
    }
}

@Composable
fun Ajuste(nome: String, estado: MutableState<Float>, faixa: ClosedFloatingPointRange<Float>, casas: Int = 2) {
    Text("$nome: " + "%.${casas}f".format(estado.value))
    Slider(
        estado.value, { estado.value = it; Estado.aplicarReverb() },
        valueRange = faixa, enabled = Estado.reverbLigado.value
    )
}

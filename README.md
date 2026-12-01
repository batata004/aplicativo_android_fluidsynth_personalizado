# FluidSynth Personalizado

Sintetizador SoundFont (FluidSynth 2.6.3) para Android, controlado por outro app via MIDI.

- **Porta MIDI IN "FluidSynth Personalizado"**: o Android anuncia a porta para todos os apps desde que este app
  está instalado (não precisa abrir nem "ligar" nada). Quando um app MIDI abre a porta, o sistema inicia o
  serviço, o áudio liga sozinho e a tela mostra "App MIDI conectado".
- Importa vários `.sf2` / `.sf3`; escolhe SoundFont + instrumento para cada um dos 16 canais MIDI
- Reverb global: liga/desliga, sala, amortecimento, intensidade de estéreo, nível e envio (CC 91) nos 16 canais
- Tudo (SoundFonts, canais, reverb, volume) fica salvo

## Gerar o APK
Suba o projeto (com a pasta `.github`) para um repositório **privado** no GitHub; a aba Actions gera o APK
(artifact `INSTALADOR`). A assinatura usa `app/chave.keystore`, então cada APK novo instala por cima do anterior.

## Notas
- Canal 10 (índice 9): escolha um preset de banco 128 (kit de bateria).
- Program Change recebido troca o programa dentro do SoundFont escolhido no canal.
- Mudou o que o app anuncia (nome/porta)? Alguns apps só releem a lista de dispositivos MIDI ao reabrir.

## Otimizações (v0.3)
- Build **release** com R8 (o workflow agora roda `assembleRelease`; mesma keystore, instala por cima).
  Se algum dia o release der problema, volte para debug: `assembleDebug` e `apk/debug/*.apk` no `build.yml`.
- SoundFonts: a lista de instrumentos fica em cache (`presets_cache.json`); só os SoundFonts usados por algum canal
  são carregados na RAM. Os outros carregam na hora em que você escolhe um instrumento deles.
- Sliders de volume/reverb não gravam mais no disco a cada movimento (só ao soltar) e não chamam o synth na thread principal.
- A tela mostra "CPU x% • n vozes" (se a CPU ficar perto de 100% quando trava, o gargalo é o DSP; aumente os buffers/reduza polifonia).

## Comportamento dos canais e reverb (v0.4)
- Remover um SoundFont **não** limpa os canais: ficam com `⚠ banco:preset nome • arquivo` no estilo de canal vazio.
  Ao importar um SoundFont, os canais com ⚠ são religados automaticamente se ele tiver um instrumento com
  exatamente o mesmo nome, banco e preset.
- Canal com instrumento carregado aparece com cores invertidas.
- Reverb sempre abre com: sala 0.8, amortecimento 0, intensidade de estéreo 0, nível 0.2 (o reverb sempre abre ligado e recolhido).

## Estabilidade e build (v0.4.1)
- O fallback AudioTrack agora completa escritas parciais e interrompe a escrita bloqueante antes de encerrar sua thread.
- Se o AudioTrack falhar durante a execução, o motor tenta recuperá-lo com intervalo crescente entre tentativas.
- O parser MIDI preserva mensagens divididas entre pacotes e running status, inclusive bytes de tempo real intercalados.
- Dependências de build atualizadas; FluidSynth 2.6.3 permanece como a versão nativa incluída no app.
- Build para Android SDK 37.1 e NDK 28.2. O `targetSdk` permanece em 35 e o `minSdk` em 26, mantendo instalação no Android 14 (API 34) sem adotar automaticamente mudanças de execução do Android 17.

## Revisão de estabilidade e latência (v0.5.0)
Correções (nenhuma muda o caminho de áudio/MIDI em tempo real):
- Remover/substituir um SoundFont não reatribui mais os presets de todos os canais (`reset_presets=0`). Antes, um canal
  marcado com ⚠ podia soar com o instrumento de OUTRO SoundFont, e os demais canais trocavam por instantes.
- Serviço do botão flutuante chama `startForeground` antes de qualquer `stopSelf` (evita o crash
  "did not then call startForeground" quando a permissão de sobreposição some).
- `MainActivity` não é mais recriada ao girar a tela/mudar teclado ou tema (fechava diálogos e podia interromper uma importação).
- Atualização dos CC mostrados na tela: só com a tela visível e agrupada (~30x/s) — um knob girando não ocupa a thread principal.
- Polifonia e interpolação deixaram de chamar o sintetizador na thread principal.
- Ao recriar o sintetizador, os últimos CC 29/30 mostrados voltam para "-".
- Proteções no nativo: nome de preset nulo e buffer inválido no fallback AudioTrack não derrubam mais o app.
- Chorus removido por completo do código (nativo, Kotlin e preferências).

Build:
- AGP 9.5.3, Gradle 9.8.2 (9.8.1 corrigiu falhas de segurança; AGP 9.5 exige Gradle ≥ 9.6), Kotlin 2.4.21, Compose BOM 2026.11.01,
  FluidSynth 2.6.3 (já eram as versões mais recentes verificadas em 01/12/2026, exceto AGP/Gradle).
- Workflow: `actions/checkout@v7`, `actions/upload-artifact@v7`, `gradle/actions/setup-gradle@v6` (cache `basic`, open source),
  build cancelado se um push novo chegar, e falha se o APK não for gerado.

Limitação conhecida: o botão REC troca o driver de Oboe para AudioTrack enquanto grava (há uma breve interrupção do som
e a latência pode mudar). Evite gravar durante a apresentação.


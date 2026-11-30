# FluidSynth Personalizado

Sintetizador SoundFont para Android (estilo FluidSynth Volcano):
- importa vários `.sf2` / `.sf3`
- escolhe SoundFont + instrumento (banco/programa) para cada um dos 16 canais MIDI
- **reverb global**: liga/desliga, tamanho da sala, amortecimento, largura, nível e envio (CC 91) aplicado nos 16 canais
- recebe MIDI por USB, apps MIDI virtuais e Bluetooth LE MIDI; toca com o FluidSynth 2.6.3
- roda em serviço em primeiro plano (continua com a tela apagada); tudo fica salvo

## Já está tudo no projeto
- `app/src/main/jniLibs/{arm64-v8a,armeabi-v7a}/` — libfluidsynth.so e dependências (release oficial v2.6.3)
- `app/src/main/cpp/include/` — headers do FluidSynth
- `app/chave.keystore` — chave de assinatura (mesma chave = cada APK novo instala por cima do antigo, sem desinstalar)
- `.github/workflows/build.yml` — gera o APK no GitHub (não precisa de Android Studio nem do seu PC)

## Gerar o APK pelo GitHub Actions
1. Crie um repositório **privado** no GitHub (a keystore está no repositório; público = qualquer um poderia assinar apps como você).
2. Suba o conteúdo desta pasta (a pasta `.github` precisa ir junto):
   ```
   cd FluidSynthPersonalizado
   git init -b main && git add -A && git commit -m "FluidSynth Personalizado"
   git remote add origin https://github.com/SEU_USUARIO/SEU_REPO.git
   git push -u origin main
   ```
   (Pelo navegador o upload tem limite de arquivos/tamanho; use git ou GitHub Desktop.)
3. Aba **Actions** → "Build APK" (roda sozinho a cada push; ou "Run workflow"). Leva alguns minutos.
4. Ao terminar, abra a execução → **Artifacts** → `INSTALADOR` → baixe, extraia o `.apk` e instale no tablet.

## Atualizar o app
Altere o código, faça push, baixe o novo APK e instale por cima. Funciona porque a assinatura é sempre a mesma e o
`versionCode` é calculado a partir da data/hora do build (sempre cresce). **Guarde uma cópia do `app/chave.keystore`**: se perder a chave, só dá para atualizar desinstalando o app antes.

## Notas
- Canal 10 (índice 9): escolha um preset de banco 128 (kit de bateria).
- Program Change vindo do teclado troca o programa dentro do SoundFont escolhido no canal.
- Bluetooth: ligue o motor, ligue o adaptador (ex.: WU-BT10) e toque em "Bluetooth MIDI".
- O reverb é um efeito global do FluidSynth; o "envio (CC 91)" define quanto cada canal manda para ele.
- Licença: o FluidSynth é LGPL-2.1 (vale para quem distribuir o APK).
- Código Kotlin não foi compilado aqui (sem Android SDK); a parte C++ foi checada contra os headers reais. Se o Actions
  acusar erro, mande o log que eu corrijo.

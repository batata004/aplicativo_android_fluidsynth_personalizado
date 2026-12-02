// Ponte JNI -> FluidSynth. Suporta driver nativo Oboe/OpenSL ES (baixa latência) e fallback AudioTrack.
#include <jni.h>
#include <fluidsynth.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

static std::shared_mutex synthMtx;
static std::mutex audioMtx;
static fluid_settings_t* settings = nullptr;
static fluid_synth_t* synth = nullptr;
static fluid_audio_driver_t* adriver = nullptr;

static std::atomic<int> canalFonte[16];
static std::atomic<int> canalBanco[16];
static std::atomic<int> canalVolume[16];
static std::atomic<int> canalReverb[16];
static std::atomic<int> canalCc29[16] = {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
static std::atomic<int> canalCc30[16] = {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
static std::atomic<jint> ccVersao{0};
static std::mutex midiParserMtx;
static uint8_t midiRunningStatus = 0;
static uint8_t midiData[2] = {0, 0};
static int midiDataCount = 0;
static bool midiInSysEx = false;
static bool midiDiscardSysEx = false;
static std::vector<uint8_t> midiSysEx;

// Estatística de mensagens MIDI recebidas (tela "Exibir estatísticas"). Só conta com a flag ligada: com a tela
// de estatísticas oculta o custo por mensagem é uma leitura atômica relaxada.
// Índices: 0 notas, 1 pitch bend, 2 pressão (aftertouch), 3 controles (CC), 4 outras (program change, SysEx)
static std::atomic<bool> estatMidiAtiva{false};
static std::atomic<uint64_t> estatMidi[5];
static inline void contarMidi(int tipo) {
    if (estatMidiAtiva.load(std::memory_order_relaxed)) estatMidi[tipo].fetch_add(1, std::memory_order_relaxed);
}
static inline int tipoMidi(int status) {
    switch (status & 0xF0) {
        case 0x80: case 0x90: return 0;
        case 0xE0: return 1;
        case 0xA0: case 0xD0: return 2;
        case 0xB0: return 3;
        default: return 4;
    }
}

// Gravação WAV sem bloqueio na thread de áudio (ring buffer SPSC lock-free)
static constexpr uint32_t REC_CAP_FRAMES = 131072; // potência de 2 (~2.7s @ 48kHz)
static std::atomic<bool> gravando{false};
static std::atomic<int> renderizandoAtivo{0};
static std::atomic<uint32_t> recWritePos{0};
static std::atomic<uint32_t> recReadPos{0};
static std::vector<float> recRing;
static std::thread recThread;
static std::mutex recMtx;
static std::atomic<bool> recPararThread{false};
static std::atomic<bool> recDescartar{false};
static FILE* recFile = nullptr;
static int recTaxa = 48000;
static uint64_t recDataBytes = 0;

// Captura diagnóstica MIDI: buffer SPSC fixo, sem alocação nem bloqueio no caminho de áudio/MIDI.
static constexpr uint64_t MIDI_DIAG_CAP = 4096;
enum MidiDiagKind : uint8_t { DIAG_NOTE_ON=1, DIAG_NOTE_OFF, DIAG_POLY_PRESS, DIAG_CC, DIAG_PC_SELECT, DIAG_PC_CHANGE, DIAG_CHANNEL_PRESS, DIAG_PITCH_BEND, DIAG_SYSEX, DIAG_IGNORED_REALTIME, DIAG_IGNORED_SYSTEM, DIAG_IGNORED_RESET };
struct MidiDiagEntry {
    uint64_t tempoUs;
    uint8_t tipo, status, canal, a, b, sysexLen, sysex[16];
    int32_t extra, aux;
    int32_t synthCallUs, inputAgeUs, lockWaitUs;
    uint16_t packetBytes;
    int16_t appCpuPct, synthCpuPct, activeVoices, polyphony;
    uint16_t metricsAgeMs;
    uint8_t cpuGroup;
    uint64_t allowedCpuMask;
};
static MidiDiagEntry midiDiagRing[MIDI_DIAG_CAP];
static std::atomic<uint64_t> midiDiagWrite{0}, midiDiagRead{0}, midiDiagDropped{0}, midiDiagEpochUs{0};
static std::atomic<int> midiDiagAppCpuPct{-1}, midiDiagSynthCpuPct{-1}, midiDiagActiveVoices{-1}, midiDiagPolyphony{256};
static std::atomic<uint64_t> midiDiagMetricsTimeUs{0};
static std::atomic<int> midiDiagCpuGroup{0};
static std::atomic<uint64_t> midiDiagAllowedCpuMask{UINT64_MAX};
static thread_local int32_t midiDiagInputAgeUs = -1;
static thread_local uint16_t midiDiagPacketBytes = 0;
static thread_local int32_t midiDiagLockWaitUs = -1;

struct MidiDiagPacketScope {
    MidiDiagPacketScope(int tamanho, int32_t idadeUs, int32_t esperaLocksUs) {
        midiDiagPacketBytes = (uint16_t)std::clamp(tamanho, 0, 65535);
        midiDiagInputAgeUs = idadeUs;
        midiDiagLockWaitUs = esperaLocksUs;
    }
    ~MidiDiagPacketScope() {
        midiDiagPacketBytes = 0;
        midiDiagInputAgeUs = -1;
        midiDiagLockWaitUs = -1;
    }
};

static void registrarDiagnosticoMidi(uint8_t tipo, uint8_t status, int canal, int a, int b,
                                     int32_t extra=0, int32_t aux=0,
                                     const uint8_t* bytes=nullptr, size_t tamanho=0,
                                     int32_t synthCallUs=-1) {
    uint64_t w = midiDiagWrite.load(std::memory_order_relaxed);
    uint64_t r = midiDiagRead.load(std::memory_order_acquire);
    if (w - r >= MIDI_DIAG_CAP) {
        midiDiagDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t agora = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    uint64_t inicio = midiDiagEpochUs.load(std::memory_order_relaxed);
    if (inicio == 0) {
        midiDiagEpochUs.compare_exchange_strong(inicio, agora, std::memory_order_relaxed);
        inicio = midiDiagEpochUs.load(std::memory_order_relaxed);
    }
    MidiDiagEntry& e = midiDiagRing[w & (MIDI_DIAG_CAP - 1)];
    e.tempoUs = agora >= inicio ? agora - inicio : 0;
    e.appCpuPct = (int16_t)midiDiagAppCpuPct.load(std::memory_order_relaxed);
    e.synthCpuPct = (int16_t)midiDiagSynthCpuPct.load(std::memory_order_relaxed);
    e.activeVoices = (int16_t)midiDiagActiveVoices.load(std::memory_order_relaxed);
    e.polyphony = (int16_t)midiDiagPolyphony.load(std::memory_order_relaxed);
    e.synthCallUs = synthCallUs;
    e.inputAgeUs = midiDiagInputAgeUs;
    e.packetBytes = midiDiagPacketBytes;
    e.lockWaitUs = midiDiagLockWaitUs;
    const uint64_t metricasUs = midiDiagMetricsTimeUs.load(std::memory_order_relaxed);
    e.metricsAgeMs = metricasUs && agora >= metricasUs
        ? (uint16_t)std::min<uint64_t>((agora - metricasUs) / 1000, 65535) : 65535;
    e.cpuGroup = (uint8_t)midiDiagCpuGroup.load(std::memory_order_relaxed);
    e.allowedCpuMask = midiDiagAllowedCpuMask.load(std::memory_order_relaxed);
    e.tipo = tipo;
    e.status = status;
    e.canal = canal < 0 ? 0xFF : (uint8_t)canal;
    e.a = (uint8_t)a;
    e.b = (uint8_t)b;
    e.extra = extra;
    e.aux = aux;
    e.sysexLen = (uint8_t)std::min<size_t>(tamanho, sizeof(e.sysex));
    if (e.sysexLen && bytes) memcpy(e.sysex, bytes, e.sysexLen);
    midiDiagWrite.store(w + 1, std::memory_order_release);
}
static void escreverLe16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void escreverLe32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void escreverCabecalhoWav(FILE* f, uint32_t taxa, uint32_t dataBytes) {
    uint8_t h[44];
    memcpy(h + 0, "RIFF", 4);
    escreverLe32(h + 4, 36u + dataBytes);
    memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    escreverLe32(h + 16, 16u);
    escreverLe16(h + 20, 1u);               // PCM
    escreverLe16(h + 22, 2u);               // Estéreo
    escreverLe32(h + 24, taxa);
    escreverLe32(h + 28, taxa * 6u);        // byteRate = taxa * 2 canais * 3 bytes (24-bit)
    escreverLe16(h + 32, 6u);               // blockAlign = 6 bytes
    escreverLe16(h + 34, 24u);              // 24 bits por amostra
    memcpy(h + 36, "data", 4);
    escreverLe32(h + 40, dataBytes);
    fwrite(h, 1, 44, f);
}

static inline void pushRingInterleaved(const float* lr, int frames) {
    if (!gravando.load(std::memory_order_acquire) || frames <= 0 || recRing.empty()) return;
    uint32_t r = recReadPos.load(std::memory_order_acquire);
    uint32_t w = recWritePos.load(std::memory_order_relaxed);
    uint32_t freeFrames = REC_CAP_FRAMES - (w - r);
    int n = (int)std::min<uint32_t>((uint32_t)frames, freeFrames);
    if (n <= 0) return;
    const uint32_t mask = REC_CAP_FRAMES - 1;
    float* dst = recRing.data();
    for (int i = 0; i < n; i++) {
        uint32_t idx = ((w + (uint32_t)i) & mask) * 2u;
        dst[idx] = lr[i * 2];
        dst[idx + 1u] = lr[i * 2 + 1];
    }
    recWritePos.store(w + (uint32_t)n, std::memory_order_release);
}

static void recWorker() {
    constexpr uint32_t CHUNK_FRAMES = 2048;
    std::vector<uint8_t> outBytes(CHUNK_FRAMES * 6u);
    const uint32_t mask = REC_CAP_FRAMES - 1;
    constexpr uint64_t MAX_WAV_DATA = 0xFFFF0000ULL;

    while (true) {
        if (recDescartar.load(std::memory_order_acquire)) break;

        uint32_t w = recWritePos.load(std::memory_order_acquire);
        uint32_t r = recReadPos.load(std::memory_order_relaxed);
        uint32_t avail = w - r;

        if (avail == 0) {
            if (recPararThread.load(std::memory_order_acquire)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        uint32_t n = std::min(avail, CHUNK_FRAMES);
        size_t posByte = 0;
        const float* src = recRing.data();
        for (uint32_t i = 0; i < n; i++) {
            uint32_t idx = ((r + i) & mask) * 2u;
            for (int ch = 0; ch < 2; ch++) {
                float s = std::clamp(src[idx + ch], -1.0f, 1.0f);
                int32_t q = (int32_t)std::lrintf(s * 8388607.0f);
                q = std::clamp(q, -8388608, 8388607);
                uint32_t u = (uint32_t)q;
                outBytes[posByte++] = (uint8_t)(u & 0xFF);
                outBytes[posByte++] = (uint8_t)((u >> 8) & 0xFF);
                outBytes[posByte++] = (uint8_t)((u >> 16) & 0xFF);
            }
        }
        recReadPos.store(r + n, std::memory_order_release);

        if (recFile && recDataBytes + posByte <= MAX_WAV_DATA) {
            size_t escrito = fwrite(outBytes.data(), 1, posByte, recFile);
            recDataBytes += escrito;
        }
    }

    if (recFile) {
        if (!recDescartar.load(std::memory_order_acquire)) {
            fflush(recFile);
            fseek(recFile, 0, SEEK_SET);
            escreverCabecalhoWav(recFile, (uint32_t)recTaxa, (uint32_t)recDataBytes);
            fflush(recFile);
        }
        fclose(recFile);
        recFile = nullptr;
    }
}

#define JNI(ret, nome) extern "C" JNIEXPORT ret JNICALL Java_com_fluidsynth_1personalizado_Native_##nome

static void syncCcCanal(fluid_synth_t* s, int ch) {
    if (!s || ch < 0 || ch > 15) return;
    int v = 100, r = 0;
    fluid_synth_get_cc(s, ch, 7, &v);
    fluid_synth_get_cc(s, ch, 91, &r);
    canalVolume[ch].store(v, std::memory_order_relaxed);
    canalReverb[ch].store(r, std::memory_order_relaxed);
}

static void syncTodosCc(fluid_synth_t* s) {
    for (int i = 0; i < 16; i++) syncCcCanal(s, i);
}

// SysEx que reinicia o sintetizador inteiro (GM/GM2 On, GS Reset, XG System On). O FluidSynth responderia
// zerando o instrumento e os controles de TODOS os canais, apagando o que foi escolhido na tela; um app de MIDI
// que mande isso no início de uma música deixaria o show mudo. Essas mensagens são ignoradas; as demais seguem.
static bool sysexDeReset(const std::vector<uint8_t>& d) {
    const size_t n = d.size();
    // Universal Non-Real Time: 7E <dev> 09 01|02|03 (GM On, GM Off, GM2 On)
    if (n >= 4 && d[0] == 0x7E && d[2] == 0x09 && d[3] >= 0x01 && d[3] <= 0x03) return true;
    // Roland GS Reset: 41 <dev> 42 12 40 00 7F 00 <checksum>
    if (n >= 8 && d[0] == 0x41 && d[2] == 0x42 && d[3] == 0x12 && d[4] == 0x40 &&
        d[5] == 0x00 && d[6] == 0x7F && d[7] == 0x00) return true;
    // Yamaha XG System On: 43 1n 4C 00 00 7E 00
    if (n >= 7 && d[0] == 0x43 && (d[1] & 0xF0) == 0x10 && d[2] == 0x4C && d[3] == 0x00 &&
        d[4] == 0x00 && d[5] == 0x7E && d[6] == 0x00) return true;
    return false;
}

static void criarSynthLocked(jint taxa, jint polifonia, jint nucleosCpu, jint interpolacao) {
    midiRunningStatus = 0;
    midiDataCount = 0;
    midiInSysEx = false;
    midiDiscardSysEx = false;
    midiSysEx.clear();
    if (settings) {   // tentativa anterior que falhou deixou o objeto para trás
        delete_fluid_settings(settings);
        settings = nullptr;
    }
    settings = new_fluid_settings();
    if (!settings) return;
    fluid_settings_setnum(settings, "synth.sample-rate", (double)taxa);
    const int polifoniaEfetiva = std::clamp((int)polifonia, 16, 4096);
    fluid_settings_setint(settings, "synth.polyphony", polifoniaEfetiva);
    midiDiagPolyphony.store(polifoniaEfetiva, std::memory_order_relaxed);
    fluid_settings_setint(settings, "synth.cpu-cores", std::clamp((int)nucleosCpu, 1, 16));
    fluid_settings_setint(settings, "synth.threadsafe-api", 1);
    fluid_settings_setint(settings, "synth.lock-memory", 0);   // mlock não ajuda no Android
    fluid_settings_setint(settings, "synth.dynamic-sample-loading", 0);
    fluid_settings_setint(settings, "synth.chorus.active", 0);   // chorus removido do app: sempre desligado
    fluid_settings_setnum(settings, "synth.gain", 0.8);

    synth = new_fluid_synth(settings);
    if (synth) {
        fluid_synth_set_interp_method(synth, -1, (int)interpolacao);
        fluid_synth_chorus_on(synth, -1, 0);
        for (int i = 0; i < 16; i++) {
            canalFonte[i].store(-1, std::memory_order_relaxed);
            canalBanco[i].store(0, std::memory_order_relaxed);
            canalCc29[i].store(-1, std::memory_order_relaxed);
            canalCc30[i].store(-1, std::memory_order_relaxed);
            fluid_synth_cc(synth, i, 7, 127);
            fluid_synth_cc(synth, i, 91, 0);
        }
        syncTodosCc(synth);
        ccVersao.fetch_add(1, std::memory_order_relaxed);
    } else {
        delete_fluid_settings(settings);
        settings = nullptr;
    }
}

JNI(jboolean, init)(JNIEnv*, jobject, jint taxa, jint polifonia, jint nucleosCpu, jint interpolacao) {
    std::unique_lock<std::shared_mutex> l(synthMtx);
    if (synth) return JNI_TRUE;
    criarSynthLocked(taxa, polifonia, nucleosCpu, interpolacao);
    return synth ? JNI_TRUE : JNI_FALSE;
}

JNI(jboolean, reiniciarSynth)(JNIEnv*, jobject, jint taxa, jint polifonia, jint nucleosCpu, jint interpolacao) {
    std::lock_guard<std::mutex> al(audioMtx);
    std::unique_lock<std::shared_mutex> l(synthMtx);
    if (adriver) {
        delete_fluid_audio_driver(adriver);
        adriver = nullptr;
    }
    if (synth) {
        delete_fluid_synth(synth);
        synth = nullptr;
    }
    if (settings) {
        delete_fluid_settings(settings);
        settings = nullptr;
    }
    criarSynthLocked(taxa, polifonia, nucleosCpu, interpolacao);
    return synth ? JNI_TRUE : JNI_FALSE;
}

JNI(jstring, iniciarAudio)(
    JNIEnv* e, jobject,
    jstring driver, jint periodSize, jint periods,
    jstring oboePerfMode, jstring oboeSharingMode
) {
    std::lock_guard<std::mutex> al(audioMtx);
    std::shared_lock<std::shared_mutex> sl(synthMtx);
    if (!synth || !settings || !driver || !oboePerfMode || !oboeSharingMode) return e->NewStringUTF("");

    if (adriver) {
        delete_fluid_audio_driver(adriver);
        adriver = nullptr;
    }

    const char* drvC = e->GetStringUTFChars(driver, nullptr);
    const char* perfC = e->GetStringUTFChars(oboePerfMode, nullptr);
    const char* shareC = e->GetStringUTFChars(oboeSharingMode, nullptr);
    std::string drv = drvC ? drvC : "oboe";
    std::string perf = perfC ? perfC : "LowLatency";
    std::string share = shareC ? shareC : "Exclusive";
    if (drvC) e->ReleaseStringUTFChars(driver, drvC);
    if (perfC) e->ReleaseStringUTFChars(oboePerfMode, perfC);
    if (shareC) e->ReleaseStringUTFChars(oboeSharingMode, shareC);

    int pSize = std::clamp((int)periodSize, 64, 4096);
    int pCount = std::clamp((int)periods, 2, 16);
    fluid_settings_setint(settings, "audio.period-size", pSize);
    fluid_settings_setint(settings, "audio.periods", pCount);
    fluid_settings_setint(settings, "audio.realtime-prio", 99);

    std::string resultado;
    try {
    if (drv == "oboe") {
        fluid_settings_setstr(settings, "audio.driver", "oboe");
        fluid_settings_setstr(settings, "audio.oboe.performance-mode", perf.c_str());
        fluid_settings_setstr(settings, "audio.oboe.sharing-mode", share.c_str());
        fluid_settings_setstr(settings, "audio.oboe.sample-rate-conversion-quality", "Fastest");
        fluid_settings_setstr(settings, "audio.oboe.error-recovery-mode", "Reconnect");
        adriver = new_fluid_audio_driver(settings, synth);
        if (adriver) {
            resultado = "oboe:" + perf + ":" + share;
        } else if (share == "Exclusive") {
            fluid_settings_setstr(settings, "audio.oboe.sharing-mode", "Shared");
            adriver = new_fluid_audio_driver(settings, synth);
            if (adriver) resultado = "oboe:" + perf + ":Shared";
        }
        if (!adriver) {
            fluid_settings_setstr(settings, "audio.driver", "opensles");
            adriver = new_fluid_audio_driver(settings, synth);
            if (adriver) resultado = "opensles";
        }
    } else if (drv == "opensles") {
        fluid_settings_setstr(settings, "audio.driver", "opensles");
        adriver = new_fluid_audio_driver(settings, synth);
        if (adriver) resultado = "opensles";
    }
    } catch (...) {
        // exceção C++ não pode atravessar a fronteira JNI (derrubaria o app): devolve vazio e o Kotlin usa o AudioTrack
        if (adriver) {
            delete_fluid_audio_driver(adriver);
            adriver = nullptr;
        }
        resultado.clear();
    }

    return e->NewStringUTF(resultado.c_str());
}

JNI(void, pararAudio)(JNIEnv*, jobject) {
    std::lock_guard<std::mutex> al(audioMtx);
    std::shared_lock<std::shared_mutex> sl(synthMtx);
    if (adriver) {
        delete_fluid_audio_driver(adriver);
        adriver = nullptr;
    }
    if (synth) {
        fluid_synth_all_sounds_off(synth, -1);
    }
}

JNI(jint, carregar)(JNIEnv* e, jobject, jstring caminho) {
    if (!caminho) return -1;
    const char* p = e->GetStringUTFChars(caminho, nullptr);
    if (!p) return -1;
    int id = -1;
    {
        std::shared_lock<std::shared_mutex> l(synthMtx);
        if (synth) id = fluid_synth_sfload(synth, p, 0);   // 0 = não resetar presets dos canais
    }
    e->ReleaseStringUTFChars(caminho, p);
    return id;
}

JNI(void, descarregar)(JNIEnv*, jobject, jint id) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (!synth) return;
    for (int i = 0; i < 16; i++) {
        if (canalFonte[i].load(std::memory_order_relaxed) == id) {
            canalFonte[i].store(-1, std::memory_order_relaxed);
            canalBanco[i].store(0, std::memory_order_relaxed);
        }
    }
    // reset_presets = 0: não reatribui os presets de todos os canais por banco/programa (isso fazia um canal
    // "ausente" soar com o instrumento de OUTRO SoundFont e trocava, por instantes, os demais canais).
    fluid_synth_sfunload(synth, id, 0);
}

JNI(jobjectArray, presets)(JNIEnv* e, jobject, jint id) {
    std::vector<std::string> v;
    try {
        std::shared_lock<std::shared_mutex> l(synthMtx);
        fluid_sfont_t* sf = synth ? fluid_synth_get_sfont_by_id(synth, id) : nullptr;
        if (sf) {
            fluid_sfont_iteration_start(sf);
            while (fluid_preset_t* p = fluid_sfont_iteration_next(sf)) {
                char nome[128];
                const char* nomeOriginal = fluid_preset_get_name(p);
                snprintf(nome, sizeof nome, "%s", nomeOriginal ? nomeOriginal : "");
                for (char* c = nome; *c; ++c) if ((unsigned char)*c >= 0x80 || *c == ':') *c = '?';  // JNI exige UTF-8 válido
                char buf[200];
                snprintf(buf, sizeof buf, "%d:%d:%s", fluid_preset_get_banknum(p), fluid_preset_get_num(p), nome);
                v.push_back(buf);
            }
        }
    } catch (...) {
        v.clear();
    }
    jclass clsString = e->FindClass("java/lang/String");
    if (!clsString) {
        e->ExceptionClear();
        return nullptr;   // o Kotlin trata como lista vazia
    }
    jobjectArray arr = e->NewObjectArray((jsize)v.size(), clsString, nullptr);
    if (!arr) {
        e->ExceptionClear();
        e->DeleteLocalRef(clsString);
        return nullptr;
    }
    for (size_t i = 0; i < v.size(); i++) {
        jstring s = e->NewStringUTF(v[i].c_str());
        if (!s) {
            e->ExceptionClear();
            continue;
        }
        e->SetObjectArrayElement(arr, (jsize)i, s);
        e->DeleteLocalRef(s);   // sem isso, SoundFont com mais de ~500 presets derruba o app (limite de 512 refs locais)
    }
    e->DeleteLocalRef(clsString);
    return arr;
}

JNI(void, definirCanal)(JNIEnv*, jobject, jint canal, jint fonte, jint banco, jint prog) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (!synth || canal < 0 || canal > 15) return;
    canalFonte[canal].store(fonte, std::memory_order_relaxed);
    canalBanco[canal].store(banco, std::memory_order_relaxed);
    fluid_synth_program_select(synth, canal, fonte, banco, prog);
}

JNI(void, limparCanal)(JNIEnv*, jobject, jint canal) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (!synth || canal < 0 || canal > 15) return;
    canalFonte[canal].store(-1, std::memory_order_relaxed);
    canalBanco[canal].store(0, std::memory_order_relaxed);
    fluid_synth_unset_program(synth, canal);
}

JNI(void, ganho)(JNIEnv*, jobject, jfloat g) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (synth) fluid_synth_set_gain(synth, g);
}

JNI(void, definirPolifonia)(JNIEnv*, jobject, jint polifonia) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    const int efetiva = std::clamp((int)polifonia, 16, 4096);
    if (synth) fluid_synth_set_polyphony(synth, efetiva);
    midiDiagPolyphony.store(efetiva, std::memory_order_relaxed);
}

JNI(void, definirInterpolacao)(JNIEnv*, jobject, jint metodo) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (synth) fluid_synth_set_interp_method(synth, -1, (int)metodo);
}

// Reverb é uma unidade de efeito global do FluidSynth (fx_group -1 = todos os grupos).
JNI(void, reverb)(JNIEnv*, jobject, jboolean ligado, jfloat sala, jfloat amort, jfloat larg, jfloat nivel) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (!synth) return;
    fluid_synth_reverb_on(synth, -1, ligado ? 1 : 0);
    fluid_synth_set_reverb_group_roomsize(synth, -1, sala);
    fluid_synth_set_reverb_group_damp(synth, -1, amort);
    fluid_synth_set_reverb_group_width(synth, -1, larg);
    fluid_synth_set_reverb_group_level(synth, -1, nivel);
}

// Chamadas só de diagnóstico, feitas pela thread principal: try_lock para a tela nunca esperar
// (por exemplo, enquanto o sintetizador está sendo recriado).
JNI(jdouble, cpuLoad)(JNIEnv*, jobject) {
    std::shared_lock<std::shared_mutex> l(synthMtx, std::try_to_lock);
    return (l.owns_lock() && synth) ? fluid_synth_get_cpu_load(synth) : 0.0;
}

JNI(jint, vozesAtivas)(JNIEnv*, jobject) {
    std::shared_lock<std::shared_mutex> l(synthMtx, std::try_to_lock);
    return (l.owns_lock() && synth) ? fluid_synth_get_active_voice_count(synth) : 0;
}

// Atualizado pela tela em baixa frequência. O parser MIDI só copia os valores atômicos para cada evento.
JNI(void, atualizarMetricasDiagnosticoMidi)(JNIEnv*, jobject, jint appCpuPct, jint cpuGroup, jlong allowedCpuMask) {
    midiDiagAppCpuPct.store(std::clamp((int)appCpuPct, -1, 999), std::memory_order_relaxed);
    midiDiagCpuGroup.store(std::clamp((int)cpuGroup, 0, 4), std::memory_order_relaxed);
    midiDiagAllowedCpuMask.store((uint64_t)allowedCpuMask, std::memory_order_relaxed);
    std::shared_lock<std::shared_mutex> l(synthMtx, std::try_to_lock);
    if (!l.owns_lock()) return;
    if (synth) {
        const double carga = fluid_synth_get_cpu_load(synth);
        midiDiagSynthCpuPct.store(std::isfinite(carga) ? std::clamp((int)std::lround(carga), 0, 999) : -1,
                                  std::memory_order_relaxed);
        midiDiagActiveVoices.store(std::clamp(fluid_synth_get_active_voice_count(synth), 0, 4096),
                                   std::memory_order_relaxed);
    } else {
        midiDiagSynthCpuPct.store(-1, std::memory_order_relaxed);
        midiDiagActiveVoices.store(-1, std::memory_order_relaxed);
    }
    midiDiagMetricsTimeUs.store((uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
}

JNI(jint, ccVersao)(JNIEnv*, jobject) {
    return ccVersao.load(std::memory_order_relaxed);
}

// Lê só as variáveis atômicas (mantidas em tratar/syncCcCanal/syncTodosCc): não toca no synth,
// então a thread principal nunca disputa o lock interno do FluidSynth com a thread de áudio.
JNI(void, lerCcCanais)(JNIEnv* e, jobject, jintArray volOut, jintArray revOut, jintArray cc29Out, jintArray cc30Out) {
    jint v[16], r[16], c29[16], c30[16];
    for (int i = 0; i < 16; i++) {
        v[i] = canalVolume[i].load(std::memory_order_relaxed);
        r[i] = canalReverb[i].load(std::memory_order_relaxed);
        c29[i] = canalCc29[i].load(std::memory_order_relaxed);
        c30[i] = canalCc30[i].load(std::memory_order_relaxed);
    }
    e->SetIntArrayRegion(volOut, 0, 16, v);
    e->SetIntArrayRegion(revOut, 0, 16, r);
    e->SetIntArrayRegion(cc29Out, 0, 16, c29);
    e->SetIntArrayRegion(cc30Out, 0, 16, c30);
}

JNI(jobjectArray, lerDiagnosticoMidi)(JNIEnv* e, jobject) {
    uint64_t r = midiDiagRead.load(std::memory_order_relaxed);
    uint64_t w = midiDiagWrite.load(std::memory_order_acquire);
    uint64_t n = std::min<uint64_t>(w - r, 128);
    uint64_t perdidos = midiDiagDropped.exchange(0, std::memory_order_relaxed);
    uint64_t total = n + (perdidos ? 1 : 0);
    jclass cls = e->FindClass("java/lang/String");
    if (!cls) { e->ExceptionClear(); return nullptr; }
    jobjectArray out = e->NewObjectArray((jsize)total, cls, nullptr);
    if (!out) { e->ExceptionClear(); e->DeleteLocalRef(cls); return nullptr; }
    char linha[256];
    for (uint64_t i = 0; i < n; ++i) {
        const MidiDiagEntry& x = midiDiagRing[(r + i) & (MIDI_DIAG_CAP - 1)];
        const double ms = x.tempoUs / 1000.0;
        switch (x.tipo) {
            case DIAG_NOTE_ON:
                snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_noteon(ch=%u,key=%u,vel=%u) | MIDI %02X %02X %02X", ms, x.canal+1, x.a, x.b, x.status, x.a, x.b); break;
            case DIAG_NOTE_OFF:
                snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_noteoff(ch=%u,key=%u) | MIDI %02X %02X %02X", ms, x.canal+1, x.a, x.status, x.a, x.b); break;
            case DIAG_POLY_PRESS:
                snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_key_pressure(ch=%u,key=%u,value=%u) | MIDI %02X %02X %02X", ms, x.canal+1, x.a, x.b, x.status, x.a, x.b); break;
            case DIAG_CC:
                snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_cc(ch=%u,cc=%u,value=%u) | MIDI %02X %02X %02X", ms, x.canal+1, x.a, x.b, x.status, x.a, x.b); break;
            case DIAG_PC_SELECT:
                snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_program_select(ch=%u,sfid=%d,bank=%d,program=%u) | MIDI %02X %02X", ms, x.canal+1, x.extra, x.aux, x.a, x.status, x.a); break;
            case DIAG_PC_CHANGE:
                snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_program_change(ch=%u,program=%u) | MIDI %02X %02X", ms, x.canal+1, x.a, x.status, x.a); break;
            case DIAG_CHANNEL_PRESS:
                snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_channel_pressure(ch=%u,value=%u) | MIDI %02X %02X", ms, x.canal+1, x.a, x.status, x.a); break;
            case DIAG_PITCH_BEND:
                snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_pitch_bend(ch=%u,value=%u) | MIDI %02X %02X %02X", ms, x.canal+1, x.extra, x.status, x.a, x.b); break;
            case DIAG_SYSEX: {
                int pos = snprintf(linha, sizeof(linha), "+%.3f ms fluid_synth_sysex(len=%d,bytes=F0", ms, x.extra);
                for (uint8_t j=0; j<x.sysexLen && pos < (int)sizeof(linha)-8; ++j)
                    pos += snprintf(linha+pos, sizeof(linha)-pos, " %02X", x.sysex[j]);
                snprintf(linha+pos, sizeof(linha)-pos, "%s F7)", x.extra > x.sysexLen ? " ..." : "");
                break;
            }
            case DIAG_IGNORED_REALTIME:
                snprintf(linha, sizeof(linha), "+%.3f ms ignorado (MIDI realtime %02X; nao enviado ao FluidSynth)", ms, x.status); break;
            case DIAG_IGNORED_SYSTEM:
                snprintf(linha, sizeof(linha), "+%.3f ms ignorado (status de sistema %02X; nao enviado ao FluidSynth)", ms, x.status); break;
            case DIAG_IGNORED_RESET:
                snprintf(linha, sizeof(linha), "+%.3f ms SysEx de reset ignorado (nao enviado ao FluidSynth)", ms); break;
            default:
                snprintf(linha, sizeof(linha), "+%.3f ms evento MIDI tipo=%u status=%02X dados=%02X %02X", ms, x.tipo, x.status, x.a, x.b); break;
        }
        size_t pos = strlen(linha);
        if (x.packetBytes > 0) {
            const int escritos = x.inputAgeUs != -1000000
                ? snprintf(linha + pos, sizeof(linha) - pos, " | B%u Q%+dus", (unsigned)x.packetBytes, x.inputAgeUs)
                : snprintf(linha + pos, sizeof(linha) - pos, " | B%u Q?", (unsigned)x.packetBytes);
            if (escritos > 0) pos = std::min(sizeof(linha) - 1, pos + (size_t)escritos);
            if (x.lockWaitUs >= 0 && pos < sizeof(linha) - 1) {
                const int esperaEscrita = snprintf(linha + pos, sizeof(linha) - pos, " W=%dus", x.lockWaitUs);
                if (esperaEscrita > 0) pos = std::min(sizeof(linha) - 1, pos + (size_t)esperaEscrita);
            }
            if (x.synthCallUs >= 0 && pos < sizeof(linha) - 1) {
                const int duracaoEscrita = snprintf(linha + pos, sizeof(linha) - pos, " D=%dus", x.synthCallUs);
                if (duracaoEscrita > 0) pos = std::min(sizeof(linha) - 1, pos + (size_t)duracaoEscrita);
            }
        }
        if (x.appCpuPct >= 0 && x.synthCpuPct >= 0 && x.activeVoices >= 0 && x.metricsAgeMs < 65535) {
            snprintf(linha + pos, sizeof(linha) - pos, " | P~%d%% FS~%d%% V%d/%d @%ums",
                     x.appCpuPct, x.synthCpuPct, x.activeVoices, x.polyphony, (unsigned)x.metricsAgeMs);
        } else {
            snprintf(linha + pos, sizeof(linha) - pos, " | P~%s FS~%s V%d/%d",
                     x.appCpuPct >= 0 ? std::to_string(x.appCpuPct).c_str() : "?",
                     x.synthCpuPct >= 0 ? std::to_string(x.synthCpuPct).c_str() : "?",
                     x.activeVoices, x.polyphony);
        }
        const char* grupo = x.cpuGroup == 1 ? "T" : x.cpuGroup == 2 ? "F" :
                            x.cpuGroup == 3 ? "B" : x.cpuGroup == 4 ? "O" : "?";
        size_t envPos = strlen(linha);
        int envN = snprintf(linha + envPos, sizeof(linha) - envPos, " G=%s A=", grupo);
        if (envN > 0) envPos = std::min(sizeof(linha) - 1, envPos + (size_t)envN);
        if (x.allowedCpuMask == UINT64_MAX) {
            snprintf(linha + envPos, sizeof(linha) - envPos, "?");
        } else {
            bool primeiro = true;
            for (int cpu = 0; cpu < 64;) {
                if ((x.allowedCpuMask & (uint64_t(1) << cpu)) == 0) { ++cpu; continue; }
                int fim = cpu;
                while (fim + 1 < 64 && (x.allowedCpuMask & (uint64_t(1) << (fim + 1))) != 0) ++fim;
                int n = fim == cpu
                    ? snprintf(linha + envPos, sizeof(linha) - envPos, "%s%d", primeiro ? "" : ",", cpu)
                    : snprintf(linha + envPos, sizeof(linha) - envPos, "%s%d-%d", primeiro ? "" : ",", cpu, fim);
                if (n <= 0) break;
                envPos = std::min(sizeof(linha) - 1, envPos + (size_t)n);
                primeiro = false;
                cpu = fim + 1;
            }
            if (primeiro) snprintf(linha + envPos, sizeof(linha) - envPos, "none");
        }
        jstring str = e->NewStringUTF(linha);
        if (str) { e->SetObjectArrayElement(out, (jsize)i, str); e->DeleteLocalRef(str); }
        else e->ExceptionClear();
    }
    if (perdidos) {
        snprintf(linha, sizeof(linha), "[captura] buffer cheio: %llu eventos nao registrados", (unsigned long long)perdidos);
        jstring str=e->NewStringUTF(linha);
        if (str) { e->SetObjectArrayElement(out, (jsize)n, str); e->DeleteLocalRef(str); }
        else e->ExceptionClear();
    }
    midiDiagRead.store(r+n, std::memory_order_release);
    e->DeleteLocalRef(cls);
    return out;
}

JNI(void, limparDiagnosticoMidi)(JNIEnv*, jobject) {
    midiDiagRead.store(midiDiagWrite.load(std::memory_order_acquire), std::memory_order_release);
    midiDiagDropped.store(0, std::memory_order_relaxed);
    midiDiagEpochUs.store((uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
}
static int tratar(int st, int a, int b, bool registrar=false) {
    int ch = st & 15;
    int ccMudou = 0;
    switch (st & 0xF0) {
        case 0x80: {
            const auto inicio = std::chrono::steady_clock::now();
            fluid_synth_noteoff(synth, ch, a);
            if (registrar) registrarDiagnosticoMidi(DIAG_NOTE_OFF, st, ch, a, b, 0, 0, nullptr, 0,
                (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            break;
        }
        case 0x90: {
            const auto inicio = std::chrono::steady_clock::now();
            if (b) {
                fluid_synth_noteon(synth, ch, a, b);
                if (registrar) registrarDiagnosticoMidi(DIAG_NOTE_ON, st, ch, a, b, 0, 0, nullptr, 0,
                    (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            } else {
                fluid_synth_noteoff(synth, ch, a);
                if (registrar) registrarDiagnosticoMidi(DIAG_NOTE_OFF, st, ch, a, b, 0, 0, nullptr, 0,
                    (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            }
            break;
        }
        case 0xA0: {
            const auto inicio = std::chrono::steady_clock::now();
            fluid_synth_key_pressure(synth, ch, a, b);
            if (registrar) registrarDiagnosticoMidi(DIAG_POLY_PRESS, st, ch, a, b, 0, 0, nullptr, 0,
                (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            break;
        }
        case 0xB0:
            // CC0 do teclado não pode tirar o canal 10 do banco 128 (kit de bateria escolhido na tela)
            if (a == 0 && !(ch == 9 && canalBanco[9].load(std::memory_order_relaxed) == 128))
                canalBanco[ch].store(b, std::memory_order_relaxed);
            {
            const auto inicio = std::chrono::steady_clock::now();
            fluid_synth_cc(synth, ch, a, b);
            if (registrar) registrarDiagnosticoMidi(DIAG_CC, st, ch, a, b, 0, 0, nullptr, 0,
                (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            }
            if (a == 7) {
                canalVolume[ch].store(b & 0x7F, std::memory_order_relaxed);
                ccMudou |= (1 << ch);
            } else if (a == 29) {
                canalCc29[ch].store(b & 0x7F, std::memory_order_relaxed);
                ccMudou |= (1 << ch);
            } else if (a == 30) {
                canalCc30[ch].store(b & 0x7F, std::memory_order_relaxed);
                ccMudou |= (1 << ch);
            } else if (a == 91) {
                canalReverb[ch].store(b & 0x7F, std::memory_order_relaxed);
                ccMudou |= (1 << ch);
            } else if (a == 121) {
                syncCcCanal(synth, ch);
                ccMudou |= (1 << ch);
            }
            break;
        case 0xC0: { // program change vindo do teclado: mantém o SoundFont escolhido no canal
            int f = canalFonte[ch].load(std::memory_order_relaxed);
            int bk = canalBanco[ch].load(std::memory_order_relaxed);
            const auto inicio = std::chrono::steady_clock::now();
            if (f >= 0) {
                fluid_synth_program_select(synth, ch, f, bk, a);
                if (registrar) registrarDiagnosticoMidi(DIAG_PC_SELECT, st, ch, a, 0, f, bk, nullptr, 0,
                    (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            } else {
                fluid_synth_program_change(synth, ch, a);
                if (registrar) registrarDiagnosticoMidi(DIAG_PC_CHANGE, st, ch, a, 0, 0, 0, nullptr, 0,
                    (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            }
            break;
        }
        case 0xD0: {
            const auto inicio = std::chrono::steady_clock::now();
            fluid_synth_channel_pressure(synth, ch, a);
            if (registrar) registrarDiagnosticoMidi(DIAG_CHANNEL_PRESS, st, ch, a, 0, 0, 0, nullptr, 0,
                (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            break;
        }
        case 0xE0: {
            const auto inicio = std::chrono::steady_clock::now();
            fluid_synth_pitch_bend(synth, ch, (b << 7) | a);
            if (registrar) registrarDiagnosticoMidi(DIAG_PITCH_BEND, st, ch, a, b, (b << 7) | a, 0, nullptr, 0,
                (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
            break;
        }
    }
    return ccMudou;
}

JNI(void, definirEstatisticasMidi)(JNIEnv*, jobject, jboolean ativo) {
    estatMidiAtiva.store(ativo != JNI_FALSE, std::memory_order_relaxed);
}

// Contadores acumulados desde o início do processo (o Kotlin calcula a média móvel). Só lê atômicas.
JNI(void, lerEstatisticasMidi)(JNIEnv* e, jobject, jlongArray saida) {
    if (!saida || e->GetArrayLength(saida) < 5) return;
    jlong v[5];
    for (int i = 0; i < 5; i++) v[i] = (jlong)estatMidi[i].load(std::memory_order_relaxed);
    e->SetLongArrayRegion(saida, 0, 5, v);
}

// Injeta um CC direto no sintetizador, SEM passar pelo parser MIDI. Usado pelo app (envio de reverb): se
// passasse pelo parser, uma mensagem do teclado que chegou dividida em dois pacotes seria corrompida
// (o status injetado viraria o running status dos bytes restantes).
JNI(void, enviarCc)(JNIEnv*, jobject, jint canal, jint cc, jint valor) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (!synth || canal < 0 || canal > 15 || cc < 0 || cc > 127) return;
    if (tratar(0xB0 | canal, cc, std::clamp((int)valor, 0, 127)) != 0)
        ccVersao.fetch_add(1, std::memory_order_relaxed);
}

// Silencia todas as notas (usado ao parar o driver AudioTrack). Também fora do parser MIDI.
JNI(void, silenciar)(JNIEnv*, jobject) {
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (synth) fluid_synth_all_sounds_off(synth, -1);
}

// Parser MIDI byte a byte. Chamar com synthMtx (compartilhado) e midiParserMtx já travados.
// Preserva running status e mensagens divididas entre pacotes; ignora tempo real; trata SysEx.
static int processarMidi(const uint8_t* d, int n) {
    int ccMudou = 0;
    for (int i = 0; i < n; i++) {
        const uint8_t b = d[i];
        if (b >= 0xF8) { registrarDiagnosticoMidi(DIAG_IGNORED_REALTIME, b, -1, 0, 0); continue; } // realtime nao vai ao synth

        if (midiInSysEx) {
            if (b == 0xF7) {
                contarMidi(4);
                if (!midiDiscardSysEx && !midiSysEx.empty()) {
                    if (!sysexDeReset(midiSysEx)) {
                        const auto inicio = std::chrono::steady_clock::now();
                        fluid_synth_sysex(synth, (const char*)midiSysEx.data(), (int)midiSysEx.size(),
                                          nullptr, nullptr, nullptr, 0);
                        registrarDiagnosticoMidi(DIAG_SYSEX, 0xF0, -1, 0, 0, (int32_t)midiSysEx.size(), 0,
                                                 midiSysEx.data(), midiSysEx.size(),
                                                 (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - inicio).count());
                        syncTodosCc(synth);
                        ccMudou |= 0xFFFF;
                    } else {
                        registrarDiagnosticoMidi(DIAG_IGNORED_RESET, 0xF0, -1, 0, 0);
                    }
                }
                midiSysEx.clear();
                midiInSysEx = false;
                midiDiscardSysEx = false;
            } else if (b & 0x80) {
                // Qualquer outro status no meio de um SysEx o interrompe (o F7 se perdeu): descarta o SysEx
                // incompleto e processa o byte como início de uma mensagem normal (senão ficaria preso).
                midiSysEx.clear();
                midiInSysEx = false;
                midiDiscardSysEx = false;
                midiDataCount = 0;
                if (b == 0xF0) {
                    midiRunningStatus = 0;
                    midiInSysEx = true;
                } else {
                    midiRunningStatus = b < 0xF0 ? b : 0;
                }
            } else if (!midiDiscardSysEx) {
                constexpr size_t MAX_SYSEX_BYTES = 256u * 1024u;
                if (midiSysEx.size() < MAX_SYSEX_BYTES) midiSysEx.push_back(b);
                else {
                    midiSysEx.clear();
                    midiDiscardSysEx = true;
                }
            }
            continue;
        }

        if (b == 0xF0) {
            midiRunningStatus = 0;
            midiDataCount = 0;
            midiSysEx.clear();
            midiInSysEx = true;
            midiDiscardSysEx = false;
            continue;
        }
        if (b & 0x80) {
            if (b >= 0xF0) registrarDiagnosticoMidi(DIAG_IGNORED_SYSTEM, b, -1, 0, 0);
            midiDataCount = 0;
            midiRunningStatus = b < 0xF0 ? b : 0;
            continue;
        }
        if (!midiRunningStatus) continue;

        const int need = ((midiRunningStatus & 0xF0) == 0xC0 ||
                          (midiRunningStatus & 0xF0) == 0xD0) ? 1 : 2;
        midiData[midiDataCount++] = b;
        if (midiDataCount == need) {
            contarMidi(tipoMidi(midiRunningStatus));
            ccMudou |= tratar(midiRunningStatus, midiData[0], need == 2 ? midiData[1] : 0, true);
            midiDataCount = 0;
        }
    }
    if (ccMudou != 0) ccVersao.fetch_add(1, std::memory_order_relaxed);
    return ccMudou;
}

JNI(jint, midi)(JNIEnv* e, jobject, jbyteArray arr, jint off, jint n, jint atrasoTimestampUs) {
    if (!arr || n <= 0 || off < 0) return 0;
    const auto inicioLocks = std::chrono::steady_clock::now();
    std::shared_lock<std::shared_mutex> l(synthMtx);
    if (!synth) return 0;
    std::lock_guard<std::mutex> parserLock(midiParserMtx);
    const int32_t esperaLocksUs = (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - inicioLocks).count();
    try {
        uint8_t stackBuf[256];
        std::vector<uint8_t> heapBuf;
        uint8_t* d = stackBuf;
        if (n > (jint)sizeof(stackBuf)) {
            heapBuf.resize((size_t)n);
            d = heapBuf.data();
        }
        e->GetByteArrayRegion(arr, off, n, reinterpret_cast<jbyte*>(d));
        if (e->ExceptionCheck()) {
            e->ExceptionClear();   // índices inválidos: descarta o pacote sem propagar exceção
            return 0;
        }
        MidiDiagPacketScope contexto(n, atrasoTimestampUs, esperaLocksUs);
        return processarMidi(d, (int)n);
    } catch (...) {
        // falta de memória etc.: perde este pacote, mas o parser volta ao estado limpo e o app continua vivo
        midiRunningStatus = 0;
        midiDataCount = 0;
        midiInSysEx = false;
        midiDiscardSysEx = false;
        midiSysEx.clear();
        return 0;
    }
}

JNI(void, renderizar)(JNIEnv* e, jobject, jobject buf, jint frames) {
    renderizandoAtivo.fetch_add(1);   // seq_cst: pararGravacao precisa ver este incremento antes de liberar o buffer
    std::shared_lock<std::shared_mutex> l(synthMtx);
    float* p = (float*)e->GetDirectBufferAddress(buf);
    if (!p || frames <= 0) {
        renderizandoAtivo.fetch_sub(1);
        return;
    }
    if (synth) fluid_synth_write_float(synth, frames, p, 0, 2, p, 1, 2);   // L/R intercalados
    else memset(p, 0, frames * 2 * sizeof(float));
    if (gravando.load()) {
        pushRingInterleaved(p, frames);
    }
    renderizandoAtivo.fetch_sub(1);
}

JNI(jboolean, iniciarGravacao)(JNIEnv* e, jobject, jstring caminhoTemp, jint taxa) {
    std::lock_guard<std::mutex> rl(recMtx);
    if (gravando.load(std::memory_order_acquire)) return JNI_FALSE;

    const char* c = e->GetStringUTFChars(caminhoTemp, nullptr);
    if (!c) return JNI_FALSE;
    FILE* f = fopen(c, "wb");
    e->ReleaseStringUTFChars(caminhoTemp, c);
    if (!f) return JNI_FALSE;

    setvbuf(f, nullptr, _IOFBF, 65536);
    recTaxa = std::max(8000, (int)taxa);
    recDataBytes = 0;
    escreverCabecalhoWav(f, (uint32_t)recTaxa, 0);
    recFile = f;

    try {
        recRing.assign(REC_CAP_FRAMES * 2u, 0.0f);
        recWritePos.store(0, std::memory_order_relaxed);
        recReadPos.store(0, std::memory_order_relaxed);
        recPararThread.store(false, std::memory_order_relaxed);
        recDescartar.store(false, std::memory_order_relaxed);
        recThread = std::thread(recWorker);
    } catch (...) {
        recRing.clear();
        recRing.shrink_to_fit();
        fclose(f);
        recFile = nullptr;
        return JNI_FALSE;
    }
    gravando.store(true);   // só depois da thread existir: a flag libera a escrita no ring buffer
    return JNI_TRUE;
}

JNI(jboolean, pararGravacao)(JNIEnv*, jobject, jboolean descartar) {
    std::lock_guard<std::mutex> rl(recMtx);
    bool estavaGravando = gravando.exchange(false);
    if (descartar) recDescartar.store(true, std::memory_order_release);

    // Aguarda eventual renderizar() terminar antes de drenar e liberar o ring buffer
    while (renderizandoAtivo.load() > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    recPararThread.store(true, std::memory_order_release);
    if (recThread.joinable()) recThread.join();

    recRing.clear();
    recRing.shrink_to_fit();
    return (estavaGravando && !descartar) ? JNI_TRUE : JNI_FALSE;
}

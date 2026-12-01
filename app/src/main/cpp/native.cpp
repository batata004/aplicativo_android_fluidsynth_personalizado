// Ponte JNI -> FluidSynth. A saída de áudio fica no Kotlin (AudioTrack); aqui só renderiza.
#include <jni.h>
#include <fluidsynth.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

static fluid_settings_t* settings = nullptr;
static fluid_synth_t* synth = nullptr;
static int canalFonte[16];
static int canalBanco[16];
static std::mutex mtx;

#define JNI(ret, nome) extern "C" JNIEXPORT ret JNICALL Java_com_fluidsynth_1personalizado_Native_##nome

JNI(jboolean, init)(JNIEnv*, jobject, jint taxa) {
    std::lock_guard<std::mutex> l(mtx);
    if (synth) return JNI_TRUE;
    settings = new_fluid_settings();
    fluid_settings_setnum(settings, "synth.sample-rate", taxa);
    fluid_settings_setint(settings, "synth.polyphony", 128);
    fluid_settings_setnum(settings, "synth.gain", 0.8);
    synth = new_fluid_synth(settings);
    for (int i = 0; i < 16; i++) { canalFonte[i] = -1; canalBanco[i] = 0; }
    return synth ? JNI_TRUE : JNI_FALSE;
}

JNI(jint, carregar)(JNIEnv* e, jobject, jstring caminho) {
    if (!synth) return -1;
    const char* p = e->GetStringUTFChars(caminho, nullptr);
    int id = fluid_synth_sfload(synth, p, 0);   // 0 = não resetar presets dos canais
    e->ReleaseStringUTFChars(caminho, p);
    return id;
}

JNI(void, descarregar)(JNIEnv*, jobject, jint id) {
    if (synth) fluid_synth_sfunload(synth, id, 1);
}

JNI(jobjectArray, presets)(JNIEnv* e, jobject, jint id) {
    std::vector<std::string> v;
    fluid_sfont_t* sf = synth ? fluid_synth_get_sfont_by_id(synth, id) : nullptr;
    if (sf) {
        fluid_sfont_iteration_start(sf);
        while (fluid_preset_t* p = fluid_sfont_iteration_next(sf)) {
            char nome[128];
            snprintf(nome, sizeof nome, "%s", fluid_preset_get_name(p));
            for (char* c = nome; *c; ++c) if ((unsigned char)*c >= 0x80 || *c == ':') *c = '?';  // JNI exige UTF-8 válido
            char buf[200];
            snprintf(buf, sizeof buf, "%d:%d:%s", fluid_preset_get_banknum(p), fluid_preset_get_num(p), nome);
            v.push_back(buf);
        }
    }
    jobjectArray arr = e->NewObjectArray((jsize)v.size(), e->FindClass("java/lang/String"), nullptr);
    for (size_t i = 0; i < v.size(); i++)
        e->SetObjectArrayElement(arr, (jsize)i, e->NewStringUTF(v[i].c_str()));
    return arr;
}

JNI(void, definirCanal)(JNIEnv*, jobject, jint canal, jint fonte, jint banco, jint prog) {
    if (!synth || canal < 0 || canal > 15) return;
    canalFonte[canal] = fonte;
    canalBanco[canal] = banco;
    fluid_synth_program_select(synth, canal, fonte, banco, prog);
}

JNI(void, ganho)(JNIEnv*, jobject, jfloat g) {
    if (synth) fluid_synth_set_gain(synth, g);
}

// Reverb é uma unidade de efeito global do FluidSynth (fx_group -1 = todos os grupos).
JNI(void, reverb)(JNIEnv*, jobject, jboolean ligado, jfloat sala, jfloat amort, jfloat larg, jfloat nivel) {
    if (!synth) return;
    fluid_synth_reverb_on(synth, -1, ligado ? 1 : 0);
    fluid_synth_set_reverb_group_roomsize(synth, -1, sala);
    fluid_synth_set_reverb_group_damp(synth, -1, amort);
    fluid_synth_set_reverb_group_width(synth, -1, larg);
    fluid_synth_set_reverb_group_level(synth, -1, nivel);
}

static void tratar(int st, int a, int b) {
    int ch = st & 15;
    switch (st & 0xF0) {
        case 0x80: fluid_synth_noteoff(synth, ch, a); break;
        case 0x90: if (b) fluid_synth_noteon(synth, ch, a, b); else fluid_synth_noteoff(synth, ch, a); break;
        case 0xA0: fluid_synth_key_pressure(synth, ch, a, b); break;
        case 0xB0: if (a == 0) canalBanco[ch] = b; fluid_synth_cc(synth, ch, a, b); break;
        case 0xC0:  // program change vindo do teclado: mantém o SoundFont escolhido no canal
            if (canalFonte[ch] >= 0) fluid_synth_program_select(synth, ch, canalFonte[ch], canalBanco[ch], a);
            else fluid_synth_program_change(synth, ch, a);
            break;
        case 0xD0: fluid_synth_channel_pressure(synth, ch, a); break;
        case 0xE0: fluid_synth_pitch_bend(synth, ch, (b << 7) | a); break;
    }
}

JNI(void, midi)(JNIEnv* e, jobject, jbyteArray arr, jint off, jint n) {
    if (!synth || n <= 0) return;
    std::vector<uint8_t> d(n);
    e->GetByteArrayRegion(arr, off, n, reinterpret_cast<jbyte*>(d.data()));
    std::lock_guard<std::mutex> l(mtx);
    int i = 0, status = 0;
    while (i < n) {
        uint8_t b = d[i];
        if (b >= 0xF8) { i++; continue; }                       // tempo real: ignora
        if (b == 0xF0) {                                        // SysEx
            int j = i + 1;
            while (j < n && d[j] != 0xF7) j++;
            if (j < n) fluid_synth_sysex(synth, (const char*)&d[i + 1], j - i - 1, nullptr, nullptr, nullptr, 0);
            i = j + 1; status = 0; continue;
        }
        if (b & 0x80) { status = (b >= 0xF0) ? 0 : b; i++; continue; }
        if (!status) { i++; continue; }                         // dado solto
        int need = ((status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0) ? 1 : 2;
        if (i + need > n) break;
        tratar(status, d[i], need == 2 ? d[i + 1] : 0);
        i += need;
    }
}

JNI(void, renderizar)(JNIEnv* e, jobject, jobject buf, jint frames) {
    float* p = (float*)e->GetDirectBufferAddress(buf);
    if (synth) fluid_synth_write_float(synth, frames, p, 0, 2, p, 1, 2);   // L/R intercalados
    else memset(p, 0, frames * 2 * sizeof(float));
}

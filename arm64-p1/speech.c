/* speech.c - SPEECH-S1: Web Speech subset, JS side.
 * Host side (ui.c): TX mode 8 playback of the
 * rendered PCM, microphone permission store +
 * native dialog (kv "speech").
 *
 * speechSynthesis: getVoices (two local formant
 * voices, en-US default + zh-CN), speak/pause/
 * resume/cancel, speaking/pending/paused,
 * voiceschanged.  Synthesis is a real formant
 * engine, not beeps: glottal impulse train through
 * three parallel formant resonators, fricative /
 * plosive noise, nasal/liquid/glide classes.
 * English uses grapheme-to-phoneme-lite rules
 * (digraphs, vowel teams, silent-e lengthening,
 * small exception table, digit spelling, all-caps
 * letter spelling); Chinese maps common characters
 * to pinyin syllables with tone f0 contours
 * (unknown CJK = neutral "ma" syllable, stated).
 * Rendered mono 8000 Hz PCM plays through the
 * virtio-snd TX pipe (mode 8); with no audio
 * device or a busy pipe the utterance runs on a
 * virtual clock at the same duration (stated).
 * Utterance events: start / boundary (word,
 * charIndex in UTF-16 units, elapsedTime) / end /
 * pause / resume / error (cancel: current
 * "interrupted", queued "canceled", stated).
 * rate clamped 0.1..10, pitch 0..2, volume 0..1.
 * Caps (stated): queue 8, text 512 bytes,
 * rendered audio 30 s per utterance.
 *
 * SpeechRecognition (+ webkit alias): SIMULATED
 * recognition, stated everywhere - no microphone
 * capture, no ASR model; the real mic/ASR is
 * real-device work.  start() asks the native
 * microphone permission dialog (per-origin,
 * persisted; permissions.query("microphone")
 * reflects the store); granted sessions emit
 * start/audiostart/soundstart/speechstart, an
 * interim result (when interimResults) and a final
 * result with a deterministic simulated transcript
 * (lang-shaped phrases, or text injected through
 * the non-standard __alexSimulateResult hook -
 * stated simulation hook for fixtures), then
 * speechend/soundend/audioend/end.  continuous
 * repeats result cycles until stop()/abort();
 * stop() flushes a final result, abort() errors
 * "aborted" with no result.  Denied permission ->
 * error "not-allowed"; insecure context -> error
 * "service-not-allowed"; a second concurrent
 * session -> error "service-not-allowed" (stated
 * single-session subset).  maxAlternatives 1..5
 * with decreasing confidence.  Grammars are
 * accepted and ignored (stated).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "quickjs.h"

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;

extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern u64 js_host_millis(void);
static void sp_noop_burst(void *arg) { (void)arg; }

/* ui.c host bridge */
extern int speech_host_begin(const short *buf, int bytes);
extern int speech_host_played(void); /* bytes or -1 */
extern void speech_host_stop(void);
extern int speech_host_mic_perm(const char *origin);
extern int speech_host_mic_request(const char *origin);
extern int speech_host_mic_result(void);

#define SP_RATE 8000
#define SP_MAX_SAMPLES (SP_RATE * 30)
#define SP_MAXQ 8
#define SP_TEXT_CAP 512
#define SP_MAXREC 4
#define SP_MAXLISTEN 16

static short sp_pcm[SP_MAX_SAMPLES];
static struct {
    int start_sample;
    int char_index;
} sp_segs[256];
static int sp_nseg;

struct sp_listen {
    char type[20];
    JSValue fn;
};
struct sp_utt {
    JSValue obj;
    char text[SP_TEXT_CAP + 1];
    char lang[32];
    int voice; /* -1 unset, 0 en, 1 zh */
    double rate, pitch, volume;
    struct sp_listen listen[SP_MAXLISTEN];
    int nlisten;
};
struct sp_rec {
    JSValue obj;
    int used;
    char lang[32];
    int continuous, interim, maxalt;
    JSValue grammars;
    struct sp_listen listen[SP_MAXLISTEN];
    int nlisten;
    int phase; /* 0 idle 1 prompt 2 active 3 ending */
    u64 t0;    /* session / cycle start ms */
    int stage; /* timeline stage within cycle */
    int phrase_idx;
    int results_n; /* finals accumulated (continuous) */
    char inject[256];
    int has_inject;
    int stop_req;
};
struct sp_state {
    JSContext *ctx;
    char origin[320];
    int secure;
    JSValue synth_obj;
    JSValue voices[2];
    JSValue onvoiceschanged;
    struct sp_listen synth_listen[8];
    int n_synth_listen;
    int voices_fired;
    struct sp_utt queue[SP_MAXQ];
    int q_head, q_n;
    int speaking; /* queue head is rendering/playing */
    int paused;
    int total_samples;
    int base_samples; /* progress at last (re)start */
    u64 play_t0;      /* virtual clock start */
    int host_active;
    int next_seg;
    int started_fired;
    struct sp_rec recs[SP_MAXREC];
    int active_rec; /* index or -1 */
};
static struct sp_state g_sp;

static JSClassID cls_synth, cls_utt, cls_voice, cls_rec,
    cls_grammar_list;

static void sp_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "SPEECH %s %ld", what, a);
    js_host_marker(buf);
}
static void scopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i]; i++;
    }
    dst[i] = 0;
}
static void origin_of(const char *url, char *out, int cap)
{
    const char *p = strstr(url, "://");
    int i = 0;
    if (!p) { scopy(out, url, cap); return; }
    p += 3;
    while (url + i < p && i < cap - 1) {
        out[i] = url[i]; i++;
    }
    while (*p && *p != '/' && *p != '?' && *p != '#' &&
           i < cap - 1)
        out[i++] = *p++;
    out[i] = 0;
}
static int url_secure(const char *url)
{
    return url &&
           (!strncmp(url, "https://", 8) ||
            strstr(url, "://127.0.0.1") ||
            strstr(url, "://localhost") ||
            strstr(url, "://[::1]"));
}
static void set_str(JSContext *ctx, JSValue o,
                    const char *k, const char *v)
{
    JS_SetPropertyStr(ctx, o, k,
                      JS_NewString(ctx, v ? v : ""));
}
static void listen_add(JSContext *ctx,
                       struct sp_listen *arr, int *n,
                       int cap, int argc,
                       JSValueConst *argv)
{
    const char *s;
    if (argc < 2 || !JS_IsString(argv[0]) ||
        !JS_IsFunction(ctx, argv[1]) || *n >= cap)
        return;
    s = JS_ToCString(ctx, argv[0]);
    if (!s) return;
    scopy(arr[*n].type, s, 20);
    arr[*n].fn = JS_DupValue(ctx, argv[1]);
    (*n)++;
    JS_FreeCString(ctx, s);
}
static void listen_remove(JSContext *ctx,
                          struct sp_listen *arr, int *n,
                          int argc, JSValueConst *argv)
{
    const char *s;
    int i;
    if (argc < 2 || !JS_IsString(argv[0]))
        return;
    s = JS_ToCString(ctx, argv[0]);
    if (!s) return;
    for (i = 0; i < *n; i++)
        if (!strcmp(arr[i].type, s) &&
            JS_VALUE_GET_PTR(arr[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, arr[i].fn);
            arr[i] = arr[--(*n)];
            break;
        }
    JS_FreeCString(ctx, s);
}
static void listen_free(JSContext *ctx,
                        struct sp_listen *arr, int *n)
{
    int i;
    for (i = 0; i < *n; i++)
        JS_FreeValue(ctx, arr[i].fn);
    *n = 0;
}
/* fire event on obj: on<type> property + listeners */
static void sp_fire(JSContext *ctx, JSValue obj,
                    struct sp_listen *arr, int n,
                    JSValue ev, const char *type)
{
    char onname[32];
    JSValue h;
    int i;
    snprintf(onname, sizeof onname, "on%s", type);
    set_str(ctx, ev, "type", type);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, obj));
    h = JS_GetPropertyStr(ctx, obj, onname);
    if (JS_IsFunction(ctx, h)) {
        JSValue r = JS_Call(ctx, h, obj, 1, &ev);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, h);
    for (i = 0; i < n; i++)
        if (!strcmp(arr[i].type, type)) {
            JSValue r = JS_Call(ctx, arr[i].fn, obj,
                                1, &ev);
            JS_FreeValue(ctx, r);
        }
}

/* ================= formant synthesis ================= */
enum {
    U_SIL = 0, U_VOW, U_FRIC, U_PLOS, U_NAS, U_LIQ,
    U_AFFR, U_GLIDE
};
struct sp_unit {
    int kind;
    float f1, f2, f3, f1e, f2e, f3e;
    int dur_ms;
    float f0a, f0b; /* f0 multipliers start/end */
    int voiced;
    float gain;
    int char_index; /* >=0: word boundary here */
};
static struct sp_unit sp_units[1024];
static int sp_nunits;

static void unit_add(int kind, float f1, float f2,
                     float f3, int dur_ms, int voiced,
                     float gain)
{
    struct sp_unit *u;
    if (sp_nunits >= 1024)
        return;
    u = &sp_units[sp_nunits++];
    memset(u, 0, sizeof *u);
    u->kind = kind;
    u->f1 = u->f1e = f1;
    u->f2 = u->f2e = f2;
    u->f3 = u->f3e = f3;
    u->dur_ms = dur_ms;
    u->f0a = u->f0b = 1.0f;
    u->voiced = voiced;
    u->gain = gain;
    u->char_index = -1;
}
static void unit_diph(float f1, float f2, float f3,
                      float g1, float g2, float g3,
                      int dur_ms)
{
    unit_add(U_VOW, f1, f2, f3, dur_ms, 1, 1.0f);
    if (sp_nunits) {
        sp_units[sp_nunits - 1].f1e = g1;
        sp_units[sp_nunits - 1].f2e = g2;
        sp_units[sp_nunits - 1].f3e = g3;
    }
}
/* vowel formants: i I e ae a o u uh er */
static const float VOW[9][3] = {
    {270, 2290, 3010}, {390, 1990, 2550},
    {530, 1840, 2480}, {660, 1720, 2410},
    {730, 1090, 2440}, {570, 840, 2410},
    {300, 870, 2240},  {640, 1190, 2390},
    {490, 1350, 1690},
};
enum { V_I, V_IH, V_E, V_AE, V_A, V_O, V_U, V_UH, V_ER };
static void vow(int v, int dur)
{
    unit_add(U_VOW, VOW[v][0], VOW[v][1], VOW[v][2],
             dur, 1, 1.0f);
}
static void diph(int a, int b, int dur)
{
    unit_diph(VOW[a][0], VOW[a][1], VOW[a][2],
              VOW[b][0], VOW[b][1], VOW[b][2], dur);
}
static void fric(float gain, int dur, int voiced)
{
    unit_add(U_FRIC, 0, 0, 0, dur, voiced, gain);
}
static void plos(int voiced)
{
    unit_add(U_PLOS, 0, 0, 0, 65, voiced, 0.8f);
}
static void nasal(float f2)
{
    unit_add(U_NAS, 250, f2, 2200, 75, 1, 0.55f);
}
static void liquid(float f1, float f2)
{
    unit_add(U_LIQ, f1, f2, 2600, 75, 1, 0.8f);
}

/* English word -> units (grapheme-lite) */
static int is_vowel_c(char c)
{
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' ||
           c == 'u';
}
static void en_word(const char *w0)
{
    char w[48];
    int n, i, long_vowel = -1, long_at = -1;
    static const struct { const char *w; int v; } exc[] = {
        {"the", -2}, {"this", -3}, {"that", -3},
        {"with", -4}, {"of", -5}, {"to", -6},
        {"a", -7}, {"an", -8}, {"is", -9},
        {"are", -10}, {"hello", -11}, {"world", -12},
        {"alex", -13}, {"phone", -14},
        {"thank", -15}, {"thanks", -15},
        {"please", -16}, {"good", -17},
        {"speech", -18}, {"system", -19},
        {0, 0},
    };
    scopy(w, w0, sizeof w);
    n = (int)strlen(w);
    for (i = 0; exc[i].w; i++) {
        if (!strcmp(w, exc[i].w)) {
            switch (exc[i].v) {
            case -2: fric(0.4f, 60, 1); vow(V_UH, 70); return;
            case -3: fric(0.4f, 60, 1); vow(V_IH, 80);
                     fric(0.7f, 80, 0); return;
            case -4: liquid(300, 700); vow(V_IH, 80);
                     fric(0.5f, 70, 0); return;
            case -5: vow(V_UH, 70); fric(0.6f, 70, 1); return;
            case -6: plos(0); vow(V_U, 90); return;
            case -7: vow(V_UH, 60); return;
            case -8: vow(V_AE, 80); nasal(1500); return;
            case -9: vow(V_IH, 80); fric(0.6f, 80, 1); return;
            case -10: vow(V_A, 100); liquid(490, 1350); return;
            case -11: fric(0.35f, 60, 0); vow(V_UH, 70);
                      liquid(360, 1300); diph(V_O, V_U, 130);
                      return;
            case -12: liquid(300, 700); vow(V_ER, 110);
                      liquid(360, 1300); plos(1); return;
            case -13: vow(V_AE, 90); liquid(360, 1300);
                      vow(V_E, 80); plos(0);
                      fric(0.8f, 90, 0); return;
            case -14: fric(0.8f, 90, 0); diph(V_O, V_U, 130);
                      nasal(1500); return;
            case -15: fric(0.6f, 80, 0); vow(V_AE, 90);
                      nasal(2300); plos(0); return;
            case -16: plos(0); liquid(360, 1300);
                      vow(V_I, 110); fric(0.6f, 80, 1);
                      return;
            case -17: plos(1); vow(V_U, 90); plos(1);
                      return;
            case -18: fric(0.8f, 90, 0); plos(0);
                      vow(V_I, 110);
                      unit_add(U_AFFR, 0, 0, 0, 115, 0,
                               0.9f);
                      return;
            case -19: fric(0.8f, 90, 0); vow(V_IH, 80);
                      fric(0.8f, 90, 0); plos(0);
                      vow(V_UH, 70); nasal(1000);
                      return;
            }
        }
    }
    /* silent-e lengthening: vowel + consonant + e$ */
    if (n >= 3 && w[n - 1] == 'e' &&
        !is_vowel_c(w[n - 2]) && is_vowel_c(w[n - 3])) {
        long_vowel = w[n - 3];
        long_at = n - 3;
        w[n - 1] = 0;
        n--;
    }
    for (i = 0; i < n; i++) {
        char c = w[i], c1 = w[i + 1], c2 = w[i + 2];
        if (i == long_at) {
            switch (long_vowel) {
            case 'a': diph(V_E, V_I, 140); break;
            case 'i': diph(V_A, V_I, 140); break;
            case 'o': diph(V_O, V_U, 140); break;
            case 'u': liquid(250, 900); vow(V_U, 120); break;
            default: vow(V_I, 120); break;
            }
            continue;
        }
        /* digraphs / teams */
        if (c == 's' && c1 == 'h') { fric(0.9f, 100, 0); i++; continue; }
        if (c == 'c' && c1 == 'h') {
            unit_add(U_AFFR, 0, 0, 0, 115, 0, 0.9f);
            i++; continue;
        }
        if (c == 't' && c1 == 'h') { fric(0.55f, 80, 0); i++; continue; }
        if (c == 'p' && c1 == 'h') { fric(0.8f, 90, 0); i++; continue; }
        if (c == 'w' && c1 == 'h') { liquid(300, 700); i++; continue; }
        if (c == 'c' && c1 == 'k') { plos(0); i++; continue; }
        if (c == 'n' && c1 == 'g') { nasal(2300); i++; continue; }
        if (c == 'q' && c1 == 'u') {
            plos(0); liquid(300, 700); i++; continue;
        }
        if (c == 'g' && c1 == 'h') { i++; continue; }
        if ((c == 'e' && (c1 == 'e' || c1 == 'a')) ||
            (c == 'i' && c1 == 'e')) { vow(V_I, 120); i++; continue; }
        if ((c == 'a' && (c1 == 'i' || c1 == 'y')) ||
            (c == 'e' && c1 == 'y')) { diph(V_E, V_I, 140); i++; continue; }
        if ((c == 'o' && (c1 == 'a' || c1 == 'e')) ||
            (c == 'o' && c1 == 'w' && !c2)) {
            diph(V_O, V_U, 140); i++; continue;
        }
        if (c == 'o' && c1 == 'o') { vow(V_U, 120); i++; continue; }
        if ((c == 'o' && c1 == 'u') ||
            (c == 'o' && c1 == 'w')) { diph(V_A, V_U, 150); i++; continue; }
        if ((c == 'o' && c1 == 'i') ||
            (c == 'o' && c1 == 'y')) { diph(V_O, V_I, 150); i++; continue; }
        if ((c == 'a' && c1 == 'u') ||
            (c == 'a' && c1 == 'w')) { vow(V_O, 130); i++; continue; }
        if ((c == 'e' && c1 == 'u') ||
            (c == 'e' && c1 == 'w')) {
            liquid(250, 900); vow(V_U, 120); i++; continue;
        }
        if ((c == 'e' || c == 'i' || c == 'u') && c1 == 'r') {
            vow(V_ER, 130); i++; continue;
        }
        if (c == 'a' && c1 == 'r') {
            vow(V_A, 110); liquid(490, 1350); i++; continue;
        }
        if (c == 'o' && c1 == 'r') {
            vow(V_O, 110); liquid(490, 1350); i++; continue;
        }
        if (c == 't' && c1 == 'i' && c2 == 'o') {
            fric(0.9f, 100, 0); vow(V_UH, 70); i += 2;
            continue;
        }
        switch (c) {
        case 'a': vow(V_AE, 95); break;
        case 'e': vow(V_E, 90); break;
        case 'i': vow(V_IH, 90); break;
        case 'o': vow(V_O, 95); break;
        case 'u': vow(V_UH, 90); break;
        case 'y':
            if (i == 0) liquid(250, 1900);
            else vow(V_I, 90);
            break;
        case 'b': case 'd': case 'g': plos(1); break;
        case 'p': case 't': case 'k': plos(0); break;
        case 'f': case 's': fric(0.85f, 95, 0); break;
        case 'v': case 'z': fric(0.65f, 90, 1); break;
        case 'h': fric(0.35f, 65, 0); break;
        case 'j':
            unit_add(U_AFFR, 0, 0, 0, 115, 1, 0.85f);
            break;
        case 'm': nasal(1000); break;
        case 'n': nasal(1500); break;
        case 'l': liquid(360, 1300); break;
        case 'r': liquid(490, 1350); break;
        case 'w': liquid(300, 700); break;
        case 'c':
            if (c1 == 'e' || c1 == 'i' || c1 == 'y')
                fric(0.85f, 95, 0);
            else
                plos(0);
            break;
        case 'x':
            plos(0); fric(0.85f, 90, 0);
            break;
        default: break;
        }
    }
}
static const char *DIGIT_WORD[10] = {
    "zero", "one", "two", "three", "four",
    "five", "six", "seven", "eight", "nine",
};
static const char *LETTER_WORD[26] = {
    "ay", "bee", "see", "dee", "ee", "ef", "jee",
    "aitch", "eye", "jay", "kay", "el", "em", "en",
    "oh", "pee", "cue", "ar", "ess", "tee", "you",
    "vee", "doubleyou", "ex", "why", "zee",
};

/* Chinese: common char -> pinyin+tone */
static const struct { unsigned cp; const char *py; }
ZH_TAB[] = {
    {0x4F60,"ni3"},{0x597D,"hao3"},{0x8FD9,"zhe4"},
    {0x662F,"shi4"},{0x6A21,"mo2"},{0x62DF,"ni3"},
    {0x8BC6,"shi2"},{0x522B,"bie2"},{0x8BED,"yu3"},
    {0x97F3,"yin1"},{0x6D4B,"ce4"},{0x8BD5,"shi4"},
    {0x6B22,"huan1"},{0x8FCE,"ying2"},{0x4F7F,"shi3"},
    {0x7528,"yong4"},{0x7CFB,"xi4"},{0x7EDF,"tong3"},
    {0x624B,"shou3"},{0x673A,"ji1"},{0x7535,"dian4"},
    {0x8111,"nao3"},{0x4E2D,"zhong1"},{0x6587,"wen2"},
    {0x82F1,"ying1"},{0x6211,"wo3"},{0x4EEC,"men5"},
    {0x5927,"da4"},{0x5BB6,"jia1"},{0x8C22,"xie4"},
    {0x518D,"zai4"},{0x89C1,"jian4"},{0x4ECA,"jin1"},
    {0x5929,"tian1"},{0x660E,"ming2"},{0x6628,"zuo2"},
    {0x73B0,"xian4"},{0x5728,"zai4"},{0x65F6,"shi2"},
    {0x95F4,"jian1"},{0x6D4F,"liu2"},{0x89C8,"lan3"},
    {0x5668,"qi4"},{0x9875,"ye4"},{0x9762,"mian4"},
    {0x70B9,"dian3"},{0x51FB,"ji1"},{0x6309,"an4"},
    {0x94AE,"niu3"},{0x5F00,"kai1"},{0x59CB,"shi3"},
    {0x7ED3,"jie2"},{0x675F,"shu4"},{0x505C,"ting2"},
    {0x6682,"zan4"},{0x7EE7,"ji4"},{0x7EED,"xu4"},
    {0x6717,"lang3"},{0x8BFB,"du2"},{0x8BF4,"shuo1"},
    {0x8BDD,"hua4"},{0x58F0,"sheng1"},{0x5F55,"lu4"},
    {0x4E16,"shi4"},{0x754C,"jie4"},{0x5C0F,"xiao3"},
    {0x65E9,"zao3"},{0x4E0A,"shang4"},{0x665A,"wan3"},
    {0x5B89,"an1"},{0x5168,"quan2"},{0x4E2A,"ge4"},
    {0x4EBA,"ren2"},{0x6709,"you3"},{0x65E0,"wu2"},
    {0x6765,"lai2"},{0x53BB,"qu4"},{0x770B,"kan4"},
    {0x542C,"ting1"},{0x5199,"xie3"},{0x5B66,"xue2"},
    {0x6821,"xiao4"},{0x5DE5,"gong1"},{0x4F5C,"zuo4"},
    {0x751F,"sheng1"},{0x6D3B,"huo2"},{0x7231,"ai4"},
    {0x559C,"xi3"},{0x60F3,"xiang3"},{0x8981,"yao4"},
    {0x53EF,"ke3"},{0x4EE5,"yi3"},{0x548C,"he2"},
    {0x7684,"de5"},{0x4E86,"le5"},{0x5417,"ma5"},
    {0x5462,"ne5"},{0x5427,"ba5"},{0x554A,"a5"},
    {0x4E00,"yi1"},{0x4E8C,"er4"},{0x4E09,"san1"},
    {0x56DB,"si4"},{0x4E94,"wu3"},{0x516D,"liu4"},
    {0x4E03,"qi1"},{0x516B,"ba1"},{0x4E5D,"jiu3"},
    {0x5341,"shi2"},{0x767E,"bai3"},{0x5343,"qian1"},
    {0x4E07,"wan4"},{0x5143,"yuan2"},{0x65B0,"xin1"},
    {0x8001,"lao3"},{0x9AD8,"gao1"},{0x4F4E,"di1"},
    {0x957F,"chang2"},{0x77ED,"duan3"},{0x5FEB,"kuai4"},
    {0x6162,"man4"},{0x591A,"duo1"},{0x5C11,"shao3"},
    {0x5973,"nv3"},{0x7537,"nan2"},{0x5B50,"zi3"},
    {0x7236,"fu4"},{0x6BCD,"mu3"},{0x670B,"peng2"},
    {0x53CB,"you3"},{0x5E08,"shi1"},{0x751F,"sheng1"},
    {0,0},
};
static void zh_syllable(const char *py)
{
    char buf[12];
    int n, tone = 5, i = 0;
    const char *fin;
    float f1 = 640, f2 = 1190, f3 = 2390;
    float g1, g2, g3;
    scopy(buf, py, sizeof buf);
    n = (int)strlen(buf);
    if (n && buf[n - 1] >= '1' && buf[n - 1] <= '5') {
        tone = buf[n - 1] - '0';
        buf[n - 1] = 0;
        n--;
    }
    /* initial */
    if (!strncmp(buf, "zh", 2) || !strncmp(buf, "ch", 2) ||
        !strncmp(buf, "sh", 2)) {
        fric(0.9f, 95, 0); i = 2;
    } else if (buf[0] == 'b' || buf[0] == 'd' ||
               buf[0] == 'g') { plos(1); i = 1; }
    else if (buf[0] == 'p' || buf[0] == 't' ||
             buf[0] == 'k') { plos(0); i = 1; }
    else if (buf[0] == 'f' || buf[0] == 's' ||
             buf[0] == 'x' || buf[0] == 'h') {
        fric(0.85f, 90, 0); i = 1;
    } else if (buf[0] == 'm' || buf[0] == 'n') {
        nasal(buf[0] == 'm' ? 1000 : 1500); i = 1;
    } else if (buf[0] == 'l' || buf[0] == 'r') {
        liquid(360, 1300); i = 1;
    } else if (buf[0] == 'j' || buf[0] == 'q' ||
               buf[0] == 'z' || buf[0] == 'c') {
        unit_add(U_AFFR, 0, 0, 0, 105,
                 buf[0] == 'j' || buf[0] == 'z', 0.85f);
        i = 1;
    } else if (buf[0] == 'y') { liquid(250, 1900); i = 1; }
    else if (buf[0] == 'w') { liquid(300, 700); i = 1; }
    fin = buf + i;
    /* final -> formant start/end (approx) */
    g1 = f1; g2 = f2; g3 = f3;
    if (!strcmp(fin, "a") || !strcmp(fin, "ia") ||
        !strcmp(fin, "ua")) { f1 = 730; f2 = 1090; }
    else if (!strcmp(fin, "o") || !strcmp(fin, "uo")) {
        f1 = 570; f2 = 840;
    } else if (!strcmp(fin, "e") || !strcmp(fin, "ie") ||
               !strcmp(fin, "ve")) { f1 = 530; f2 = 1840; }
    else if (!strcmp(fin, "i")) { f1 = 270; f2 = 2290; }
    else if (!strcmp(fin, "u")) { f1 = 300; f2 = 870; }
    else if (!strcmp(fin, "v")) { f1 = 270; f2 = 1900; }
    else if (!strcmp(fin, "ai") || !strcmp(fin, "uai")) {
        f1 = 730; f2 = 1090; g1 = 270; g2 = 2290;
    } else if (!strcmp(fin, "ei") || !strcmp(fin, "ui")) {
        f1 = 530; f2 = 1840; g1 = 270; g2 = 2290;
    } else if (!strcmp(fin, "ao") || !strcmp(fin, "iao")) {
        f1 = 730; f2 = 1090; g1 = 300; g2 = 870;
    } else if (!strcmp(fin, "ou") || !strcmp(fin, "iu")) {
        f1 = 570; f2 = 840; g1 = 300; g2 = 870;
    } else if (!strcmp(fin, "er")) { f1 = 490; f2 = 1350; }
    else if (strstr(fin, "ang") || strstr(fin, "an")) {
        f1 = 730; f2 = 1090;
    } else if (strstr(fin, "eng") || strstr(fin, "en") ||
               strstr(fin, "ing") || strstr(fin, "in")) {
        f1 = 530; f2 = 1840;
    } else if (strstr(fin, "ong")) { f1 = 570; f2 = 840; }
    else if (strstr(fin, "ian") || strstr(fin, "uan") ||
             strstr(fin, "van")) { f1 = 660; f2 = 1720; }
    else if (strstr(fin, "un") || strstr(fin, "vn")) {
        f1 = 640; f2 = 1190;
    }
    if (g1 == 640 && g2 == 1190) { g1 = f1; g2 = f2; }
    unit_diph(f1, f2, f3, g1, g2, g3,
              tone == 5 ? 130 : 200);
    if (sp_nunits) {
        struct sp_unit *u = &sp_units[sp_nunits - 1];
        switch (tone) {
        case 1: u->f0a = 1.18f; u->f0b = 1.18f; break;
        case 2: u->f0a = 0.95f; u->f0b = 1.22f; break;
        case 3: u->f0a = 0.92f; u->f0b = 1.02f; break;
        case 4: u->f0a = 1.28f; u->f0b = 0.82f; break;
        default: u->f0a = 1.0f; u->f0b = 0.95f; break;
        }
    }
    /* nasal coda */
    if (strstr(fin, "ng"))
        nasal(2300);
    else if (fin[0] && fin[strlen(fin) - 1] == 'n')
        nasal(1500);
}

/* decode one UTF-8 codepoint; returns byte length */
static int utf8_decode(const char *s, unsigned *cp)
{
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) { *cp = c; return 1; }
    if ((c & 0xE0) == 0xC0 && s[1]) {
        *cp = ((c & 0x1F) << 6) |
              ((unsigned char)s[1] & 0x3F);
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && s[1] && s[2]) {
        *cp = ((c & 0x0F) << 12) |
              (((unsigned char)s[1] & 0x3F) << 6) |
              ((unsigned char)s[2] & 0x3F);
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *cp = ((c & 0x07) << 18) |
              (((unsigned char)s[1] & 0x3F) << 12) |
              (((unsigned char)s[2] & 0x3F) << 6) |
              ((unsigned char)s[3] & 0x3F);
        return 4;
    }
    *cp = c;
    return 1;
}

/* text -> units + word-boundary segments (samples
 * filled in by render) */
static void sp_plan(const char *text)
{
    int bi = 0, ci = 0; /* byte idx, UTF-16 idx */
    sp_nunits = 0;
    sp_nseg = 0;
    while (text[bi]) {
        unsigned cp;
        int bl = utf8_decode(text + bi, &cp);
        if (cp >= 0x4E00 && cp <= 0x9FFF) {
            const char *py = "ma1";
            int i, first;
            for (i = 0; ZH_TAB[i].py; i++)
                if (ZH_TAB[i].cp == cp) {
                    py = ZH_TAB[i].py;
                    break;
                }
            first = sp_nunits;
            zh_syllable(py);
            if (sp_nunits > first)
                sp_units[first].char_index = ci;
            bi += bl; ci += 1;
            continue;
        }
        if ((cp >= 'a' && cp <= 'z') ||
            (cp >= 'A' && cp <= 'Z') ||
            cp == '\'') {
            char word[48];
            int wi = 0, allcaps = 1, first;
            int wci = ci;
            while (text[bi]) {
                unsigned c2;
                int b2 = utf8_decode(text + bi, &c2);
                if (!((c2 >= 'a' && c2 <= 'z') ||
                      (c2 >= 'A' && c2 <= 'Z') ||
                      c2 == '\''))
                    break;
                if (c2 >= 'a' && c2 <= 'z')
                    allcaps = 0;
                if (wi < 47 && c2 != '\'')
                    word[wi++] = (char)(c2 >= 'A' &&
                                                c2 <= 'Z'
                                            ? c2 + 32
                                            : c2);
                bi += b2; ci += 1;
            }
            word[wi] = 0;
            first = sp_nunits;
            if (allcaps && wi >= 2 && wi <= 4) {
                int k;
                for (k = 0; k < wi; k++)
                    en_word(LETTER_WORD[word[k] - 'a']);
            } else if (wi)
                en_word(word);
            if (sp_nunits > first)
                sp_units[first].char_index = wci;
            unit_add(U_SIL, 0, 0, 0, 45, 0, 0);
            continue;
        }
        if (cp >= '0' && cp <= '9') {
            int first = sp_nunits;
            en_word(DIGIT_WORD[cp - '0']);
            if (sp_nunits > first)
                sp_units[first].char_index = ci;
            unit_add(U_SIL, 0, 0, 0, 45, 0, 0);
            bi += bl; ci += 1;
            continue;
        }
        if (cp == '.' || cp == '!' || cp == '?' ||
            cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F)
            unit_add(U_SIL, 0, 0, 0, 260, 0, 0);
        else if (cp == ',' || cp == ';' || cp == ':' ||
                 cp == 0xFF0C || cp == 0x3001)
            unit_add(U_SIL, 0, 0, 0, 140, 0, 0);
        bi += bl;
        ci += cp > 0xFFFF ? 2 : 1;
    }
}

/* render units to sp_pcm; returns sample count.
 * f0 base by voice, pitch multiplier, declination,
 * question rise handled by caller flag. */
static int sp_render(double rate, double pitch,
                     double volume, int zh, int question)
{
    int total_ms = 0, i, out = 0;
    float f0base = (zh ? 150.0f : 115.0f) *
                   (float)(pitch > 0 ? pitch : 0.05f);
    float phase = 0;
    unsigned rng = 22222;
    float r_y1[3] = {0, 0, 0}, r_y2[3] = {0, 0, 0};
    float hp_prev = 0;
    double peak = 0;
    static float buf[SP_MAX_SAMPLES];
    for (i = 0; i < sp_nunits; i++)
        total_ms += sp_units[i].dur_ms;
    if (total_ms < 120)
        total_ms = 120;
    for (i = 0; i < sp_nunits; i++) {
        struct sp_unit *u = &sp_units[i];
        int ns = (int)(u->dur_ms * 8.0 / rate);
        int j;
        if (ns < 8) ns = 8;
        if (u->char_index >= 0 && sp_nseg < 256) {
            sp_segs[sp_nseg].start_sample = out;
            sp_segs[sp_nseg].char_index = u->char_index;
            sp_nseg++;
        }
        for (j = 0; j < ns; j++) {
            float t = ns > 1 ? (float)j / (ns - 1) : 0;
            float prog = total_ms
                             ? (float)out /
                                   (total_ms * 8.0f /
                                    (float)rate)
                             : 0;
            float f0mul = u->f0a + (u->f0b - u->f0a) * t;
            float decl = 1.06f - 0.16f * prog;
            float f0, env, x = 0, y = 0;
            int k;
            if (question && prog > 0.8f)
                decl += (prog - 0.8f) * 1.1f;
            f0 = f0base * f0mul * decl;
            if (f0 < 40) f0 = 40;
            if (f0 > 600) f0 = 600;
            env = 1.0f;
            if (j < 64) env = (float)j / 64.0f;
            if (j >= ns - 64)
                env = (float)(ns - 1 - j) / 64.0f;
            if (env < 0) env = 0;
            rng = rng * 1664525u + 1013904223u;
            {
                float noise =
                    ((int)(rng >> 9) & 0x7FFF) / 16384.0f -
                    1.0f;
                phase += f0 / SP_RATE;
                if (phase >= 1.0f) {
                    phase -= 1.0f;
                    x = 1.0f; /* glottal impulse */
                }
                switch (u->kind) {
                case U_SIL:
                    y = 0;
                    break;
                case U_FRIC: {
                    float hp = noise - hp_prev * 0.72f;
                    hp_prev = noise;
                    y = hp * 0.55f * u->gain;
                    if (u->voiced)
                        y += x * 0.12f;
                    break;
                }
                case U_PLOS:
                    if (j > ns * 55 / 100) {
                        float hp = noise - hp_prev * 0.5f;
                        hp_prev = noise;
                        y = hp * 0.6f * u->gain;
                    }
                    if (u->voiced && j <= ns * 55 / 100)
                        y = x * 0.10f;
                    break;
                case U_AFFR:
                    if (j > ns / 3) {
                        float hp = noise - hp_prev * 0.72f;
                        hp_prev = noise;
                        y = hp * 0.6f * u->gain;
                    } else if (u->voiced)
                        y = x * 0.10f;
                    break;
                default: { /* voiced formant classes */
                    float fr[3], bw[3] = {90, 110, 170};
                    float gn[3] = {1.0f, 0.55f, 0.28f};
                    float exc = x + noise * 0.015f;
                    fr[0] = u->f1 + (u->f1e - u->f1) * t;
                    fr[1] = u->f2 + (u->f2e - u->f2) * t;
                    fr[2] = u->f3 + (u->f3e - u->f3) * t;
                    y = 0;
                    for (k = 0; k < 3; k++) {
                        float r = exp(-3.14159f * bw[k] /
                                       SP_RATE);
                        float c = 2.0f * r *
                                  cos(6.28318f * fr[k] /
                                       SP_RATE);
                        float v = exc * (1.0f - r) * gn[k] +
                                  c * r_y1[k] -
                                  r * r * r_y2[k];
                        r_y2[k] = r_y1[k];
                        r_y1[k] = v;
                        y += v;
                    }
                    y *= 2.6f * u->gain;
                    break;
                }
                }
            }
            if (out < SP_MAX_SAMPLES) {
                float v = y * env;
                buf[out] = v;
                if (v > peak) peak = v;
                if (-v > peak) peak = -v;
                out++;
            }
        }
    }
    /* minimum audible length for empty/punct text */
    if (out < 960) {
        while (out < 960 && out < SP_MAX_SAMPLES)
            buf[out++] = 0;
    }
    {
        double scale = peak > 0.001
                           ? 9500.0 * volume / peak
                           : 0;
        if (scale > 30000.0) scale = 30000.0;
        for (i = 0; i < out; i++) {
            double v = buf[i] * scale;
            if (v > 30000) v = 30000;
            if (v < -30000) v = -30000;
            sp_pcm[i] = (short)v;
        }
    }
    return out;
}

/* ================= utterance / synth JS ================= */
static JSValue utt_ctor(JSContext *ctx,
                        JSValueConst new_target,
                        int argc, JSValueConst *argv)
{
    JSValue o;
    (void)new_target;
    o = JS_NewObjectClass(ctx, cls_utt);
    JS_SetOpaque(o, (void *)1);
    set_str(ctx, o, "text", "");
    set_str(ctx, o, "lang", "");
    JS_SetPropertyStr(ctx, o, "voice", JS_NULL);
    JS_SetPropertyStr(ctx, o, "rate",
                      JS_NewFloat64(ctx, 1));
    JS_SetPropertyStr(ctx, o, "pitch",
                      JS_NewFloat64(ctx, 1));
    JS_SetPropertyStr(ctx, o, "volume",
                      JS_NewFloat64(ctx, 1));
    JS_SetPropertyStr(ctx, o, "onstart", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onend", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onerror", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onpause", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onresume", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onboundary", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onmark", JS_NULL);
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            set_str(ctx, o, "text", s);
            JS_FreeCString(ctx, s);
        }
    }
    return o;
}
static int utt_index(JSValueConst o)
{
    int i;
    for (i = 0; i < g_sp.q_n; i++) {
        int idx = (g_sp.q_head + i) % SP_MAXQ;
        if (JS_VALUE_GET_PTR(g_sp.queue[idx].obj) ==
            JS_VALUE_GET_PTR(o))
            return idx;
    }
    return -1;
}
static JSValue utt_add_listener(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    int idx = utt_index(this_val);
    /* listeners attach at speak() time via queue
       entry; pre-speak listeners are parked on the
       object and harvested by speak() */
    if (idx >= 0) {
        listen_add(ctx, g_sp.queue[idx].listen,
                   &g_sp.queue[idx].nlisten,
                   SP_MAXLISTEN, argc, argv);
    } else if (argc >= 2 && JS_IsString(argv[0]) &&
               JS_IsFunction(ctx, argv[1])) {
        JSValue arr = JS_GetPropertyStr(ctx, this_val,
                                        "__sp_listen");
        if (!JS_IsArray(ctx, arr)) {
            JS_FreeValue(ctx, arr);
            arr = JS_NewArray(ctx);
            JS_SetPropertyStr(ctx, this_val,
                              "__sp_listen",
                              JS_DupValue(ctx, arr));
        }
        {
            JSValue pair = JS_NewArray(ctx);
            JSValue lv = JS_GetPropertyStr(ctx, arr,
                                           "length");
            int32_t n = 0;
            JS_ToInt32(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            JS_SetPropertyUint32(ctx, pair, 0,
                                 JS_DupValue(ctx, argv[0]));
            JS_SetPropertyUint32(ctx, pair, 1,
                                 JS_DupValue(ctx, argv[1]));
            JS_SetPropertyUint32(ctx, arr, (uint32_t)n,
                                 pair);
        }
        JS_FreeValue(ctx, arr);
    }
    return JS_UNDEFINED;
}
static JSValue utt_remove_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    int idx = utt_index(this_val);
    if (idx >= 0)
        listen_remove(ctx, g_sp.queue[idx].listen,
                      &g_sp.queue[idx].nlisten, argc, argv);
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry utt_proto[] = {
    JS_CFUNC_DEF("addEventListener", 2, utt_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 utt_remove_listener),
};

static double clampd(double v, double lo, double hi)
{
    if (isnan(v)) return lo;
    return v < lo ? lo : v > hi ? hi : v;
}
static double get_num_prop(JSContext *ctx, JSValueConst o,
                           const char *k, double dflt)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    double d = dflt;
    if (JS_IsNumber(v))
        JS_ToFloat64(ctx, &d, v);
    JS_FreeValue(ctx, v);
    return d;
}
static void get_str_prop(JSContext *ctx, JSValueConst o,
                         const char *k, char *buf, int cap)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    const char *s;
    buf[0] = 0;
    if (JS_IsString(v)) {
        s = JS_ToCString(ctx, v);
        if (s) {
            scopy(buf, s, cap);
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
}

static JSValue synth_get_voices(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    (void)this_val; (void)argc; (void)argv;
    JS_SetPropertyUint32(ctx, arr, 0,
                         JS_DupValue(ctx, g_sp.voices[0]));
    JS_SetPropertyUint32(ctx, arr, 1,
                         JS_DupValue(ctx, g_sp.voices[1]));
    return arr;
}
static JSValue synth_speaking(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewBool(ctx, g_sp.speaking && !g_sp.paused);
}
static JSValue synth_pending(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewBool(ctx,
                      g_sp.q_n > (g_sp.speaking ? 1 : 0));
}
static JSValue synth_paused(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewBool(ctx, g_sp.paused);
}
static JSValue synth_speak(JSContext *ctx,
                           JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    struct sp_utt *u;
    JSValue voice, arr;
    int idx;
    (void)this_val;
    if (argc < 1 || !JS_GetOpaque(argv[0], cls_utt))
        return JS_ThrowTypeError(
            ctx, "speak requires SpeechSynthesisUtterance");
    if (g_sp.q_n >= SP_MAXQ) {
        /* queue full: error event on next tick is
           complex; stated cap - drop with marker */
        sp_marker("queue-full", g_sp.q_n);
        return JS_UNDEFINED;
    }
    idx = (g_sp.q_head + g_sp.q_n) % SP_MAXQ;
    u = &g_sp.queue[idx];
    memset(u, 0, sizeof *u);
    u->obj = JS_DupValue(ctx, argv[0]);
    get_str_prop(ctx, argv[0], "text", u->text,
                 sizeof u->text);
    get_str_prop(ctx, argv[0], "lang", u->lang,
                 sizeof u->lang);
    u->rate = clampd(get_num_prop(ctx, argv[0], "rate", 1),
                     0.1, 10);
    u->pitch = clampd(get_num_prop(ctx, argv[0], "pitch", 1),
                      0, 2);
    u->volume = clampd(
        get_num_prop(ctx, argv[0], "volume", 1), 0, 1);
    /* reflect clamped values back on the utterance */
    JS_SetPropertyStr(ctx, argv[0], "rate",
                      JS_NewFloat64(ctx, u->rate));
    JS_SetPropertyStr(ctx, argv[0], "pitch",
                      JS_NewFloat64(ctx, u->pitch));
    JS_SetPropertyStr(ctx, argv[0], "volume",
                      JS_NewFloat64(ctx, u->volume));
    u->voice = -1;
    voice = JS_GetPropertyStr(ctx, argv[0], "voice");
    if (JS_IsObject(voice)) {
        char vl[32];
        get_str_prop(ctx, voice, "lang", vl, sizeof vl);
        u->voice = !strncmp(vl, "zh", 2) ? 1 : 0;
        if (!u->lang[0])
            scopy(u->lang, vl, sizeof u->lang);
    }
    JS_FreeValue(ctx, voice);
    if (u->voice < 0)
        u->voice = !strncmp(u->lang, "zh", 2) ? 1 : 0;
    /* harvest pre-speak listeners */
    arr = JS_GetPropertyStr(ctx, argv[0], "__sp_listen");
    if (JS_IsArray(ctx, arr)) {
        JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
        int32_t n = 0, i;
        JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < n && u->nlisten < SP_MAXLISTEN;
             i++) {
            JSValue pair = JS_GetPropertyUint32(
                ctx, arr, (uint32_t)i);
            JSValue t = JS_GetPropertyUint32(ctx, pair, 0);
            JSValue f = JS_GetPropertyUint32(ctx, pair, 1);
            JSValueConst args[2];
            args[0] = t; args[1] = f;
            listen_add(ctx, u->listen, &u->nlisten,
                       SP_MAXLISTEN, 2, args);
            JS_FreeValue(ctx, t);
            JS_FreeValue(ctx, f);
            JS_FreeValue(ctx, pair);
        }
    }
    JS_FreeValue(ctx, arr);
    g_sp.q_n++;
    sp_marker("speak", (long)strlen(u->text));
    return JS_UNDEFINED;
}
static void utt_fire(JSContext *ctx, struct sp_utt *u,
                     const char *type, int char_index,
                     double elapsed, const char *err)
{
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "charIndex",
                      JS_NewInt32(ctx, char_index));
    JS_SetPropertyStr(ctx, ev, "elapsedTime",
                      JS_NewFloat64(ctx, elapsed));
    set_str(ctx, ev, "name",
            !strcmp(type, "boundary") ? "word" : "");
    JS_SetPropertyStr(ctx, ev, "utterance",
                      JS_DupValue(ctx, u->obj));
    if (err)
        set_str(ctx, ev, "error", err);
    sp_fire(ctx, u->obj, u->listen, u->nlisten, ev, type);
    JS_FreeValue(ctx, ev);
}
static int sp_progress_samples(void)
{
    int p;
    if (!g_sp.speaking)
        return 0;
    if (g_sp.paused)
        return g_sp.base_samples;
    if (g_sp.host_active) {
        int played = speech_host_played();
        if (played >= 0)
            p = g_sp.base_samples + played / 2;
        else
            p = g_sp.total_samples; /* drained */
    } else {
        u64 el = js_host_millis() - g_sp.play_t0;
        p = g_sp.base_samples + (int)(el * 8);
    }
    if (p > g_sp.total_samples)
        p = g_sp.total_samples;
    return p;
}
static void sp_start_head(JSContext *ctx)
{
    struct sp_utt *u;
    int question = 0, len;
    if (!g_sp.q_n || g_sp.speaking)
        return;
    u = &g_sp.queue[g_sp.q_head];
    len = (int)strlen(u->text);
    if (len && (u->text[len - 1] == '?' ||
                (len >= 3 &&
                 !memcmp(u->text + len - 3, "\xEF\xBC\x9F",
                         3))))
        question = 1;
    sp_plan(u->text);
    g_sp.total_samples = sp_render(u->rate, u->pitch,
                                   u->volume, u->voice,
                                   question);
    g_sp.base_samples = 0;
    g_sp.next_seg = 0;
    g_sp.started_fired = 0;
    g_sp.speaking = 1;
    g_sp.paused = 0;
    g_sp.host_active =
        speech_host_begin(sp_pcm,
                          g_sp.total_samples * 2) == 0;
    g_sp.play_t0 = js_host_millis();
    sp_marker("start", g_sp.total_samples);
    sp_marker("host", g_sp.host_active);
    (void)ctx;
}
static void sp_finish_head(JSContext *ctx, const char *err)
{
    /* pop before firing end/error so speaking/pending
       already read false inside the handler */
    struct sp_utt u = g_sp.queue[g_sp.q_head];
    double elapsed = g_sp.total_samples / (double)SP_RATE;
    if (g_sp.host_active) {
        speech_host_stop();
        g_sp.host_active = 0;
    }
    memset(&g_sp.queue[g_sp.q_head], 0,
           sizeof g_sp.queue[0]);
    g_sp.q_head = (g_sp.q_head + 1) % SP_MAXQ;
    g_sp.q_n--;
    g_sp.speaking = 0;
    g_sp.paused = 0;
    if (err)
        utt_fire(ctx, &u, "error", 0, elapsed, err);
    else
        utt_fire(ctx, &u, "end", 0, elapsed, 0);
    listen_free(ctx, u.listen, &u.nlisten);
    JS_FreeValue(ctx, u.obj);
    sp_marker("finish", g_sp.q_n);
}
static JSValue synth_pause(JSContext *ctx,
                           JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (g_sp.speaking && !g_sp.paused) {
        g_sp.base_samples = sp_progress_samples();
        if (g_sp.host_active) {
            speech_host_stop();
            g_sp.host_active = 0;
        }
        g_sp.paused = 1;
        utt_fire(ctx, &g_sp.queue[g_sp.q_head], "pause",
                 0,
                 g_sp.base_samples / (double)SP_RATE, 0);
        sp_marker("pause", g_sp.base_samples);
    } else if (!g_sp.speaking) {
        g_sp.paused = 1; /* pause before speak: stated,
                            next utterance waits */
    }
    return JS_UNDEFINED;
}
static JSValue synth_resume(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (g_sp.paused) {
        g_sp.paused = 0;
        if (g_sp.speaking) {
            int remain = g_sp.total_samples -
                         g_sp.base_samples;
            g_sp.host_active =
                remain > 0 &&
                speech_host_begin(
                    sp_pcm + g_sp.base_samples,
                    remain * 2) == 0;
            g_sp.play_t0 = js_host_millis();
            utt_fire(ctx, &g_sp.queue[g_sp.q_head],
                     "resume", 0,
                     g_sp.base_samples / (double)SP_RATE,
                     0);
        }
        sp_marker("resume", g_sp.base_samples);
    }
    return JS_UNDEFINED;
}
static JSValue synth_cancel(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    sp_marker("cancel", g_sp.q_n);
    if (g_sp.speaking)
        sp_finish_head(ctx, "interrupted");
    while (g_sp.q_n > 0) {
        struct sp_utt u = g_sp.queue[g_sp.q_head];
        memset(&g_sp.queue[g_sp.q_head], 0,
               sizeof g_sp.queue[0]);
        g_sp.q_head = (g_sp.q_head + 1) % SP_MAXQ;
        g_sp.q_n--;
        utt_fire(ctx, &u, "error", 0, 0, "canceled");
        listen_free(ctx, u.listen, &u.nlisten);
        JS_FreeValue(ctx, u.obj);
    }
    g_sp.paused = 0;
    return JS_UNDEFINED;
}

/* A11Y-S1: system reader announcements ride the same
   synthesis queue as page speech. The utterance is a
   real SpeechSynthesisUtterance object (no listeners),
   so start/end/boundary machinery treats it like any
   other queued utterance. */
void speech_announce(const char *text)
{
    JSValue obj, argv[1];
    if (!g_sp.ctx || !text || !text[0])
        return;
    obj = JS_NewObjectClass(g_sp.ctx, cls_utt);
    JS_SetPropertyStr(g_sp.ctx, obj, "text",
                      JS_NewString(g_sp.ctx, text));
    JS_SetPropertyStr(g_sp.ctx, obj, "lang",
                      JS_NewString(g_sp.ctx, "en-US"));
    argv[0] = obj;
    synth_speak(g_sp.ctx, JS_UNDEFINED, 1, argv);
    JS_FreeValue(g_sp.ctx, obj);
    sp_marker("announce", (long)strlen(text));
}
void speech_cancel_all(void)
{
    if (!g_sp.ctx)
        return;
    synth_cancel(g_sp.ctx, JS_UNDEFINED, 0, 0);
}
static JSValue synth_add_listener(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    (void)this_val;
    listen_add(ctx, g_sp.synth_listen,
               &g_sp.n_synth_listen, 8, argc, argv);
    return JS_UNDEFINED;
}
static JSValue synth_remove_listener(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    (void)this_val;
    listen_remove(ctx, g_sp.synth_listen,
                  &g_sp.n_synth_listen, argc, argv);
    return JS_UNDEFINED;
}
static JSValue synth_get_onvoices(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_DupValue(ctx, g_sp.onvoiceschanged);
}
static JSValue synth_set_onvoices(JSContext *ctx,
                                  JSValueConst this_val,
                                  JSValueConst val)
{
    (void)this_val;
    JS_FreeValue(ctx, g_sp.onvoiceschanged);
    g_sp.onvoiceschanged = JS_IsFunction(ctx, val)
                               ? JS_DupValue(ctx, val)
                               : JS_NULL;
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry synth_proto[] = {
    JS_CFUNC_DEF("getVoices", 0, synth_get_voices),
    JS_CFUNC_DEF("speak", 1, synth_speak),
    JS_CFUNC_DEF("pause", 0, synth_pause),
    JS_CFUNC_DEF("resume", 0, synth_resume),
    JS_CFUNC_DEF("cancel", 0, synth_cancel),
    JS_CFUNC_DEF("addEventListener", 2,
                 synth_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 synth_remove_listener),
    JS_CGETSET_DEF("speaking", synth_speaking, 0),
    JS_CGETSET_DEF("pending", synth_pending, 0),
    JS_CGETSET_DEF("paused", synth_paused, 0),
    JS_CGETSET_DEF("onvoiceschanged", synth_get_onvoices,
                   synth_set_onvoices),
};

/* ================= recognition JS ================= */
static const char *REC_PHRASE_EN[3] = {
    "hello from alex phone",
    "simulated speech recognition",
    "the quick brown fox",
};
static const char *REC_PHRASE_ZH[3] = {
    "\xE4\xBD\xA0\xE5\xA5\xBD\xE8\xBF\x99\xE6\x98\xAF"
    "\xE6\xA8\xA1\xE6\x8B\x9F\xE8\xAF\x86\xE5\x88\xAB",
    "\xE8\xAF\xAD\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB"
    "\xE6\xB5\x8B\xE8\xAF\x95",
    "\xE6\xAC\xA2\xE8\xBF\x8E\xE4\xBD\xBF\xE7\x94\xA8"
    "\xE7\xB3\xBB\xE7\xBB\x9F",
};
static struct sp_rec *rec_of(JSValueConst o)
{
    int i;
    for (i = 0; i < SP_MAXREC; i++)
        if (g_sp.recs[i].used &&
            JS_VALUE_GET_PTR(g_sp.recs[i].obj) ==
                JS_VALUE_GET_PTR(o))
            return &g_sp.recs[i];
    return 0;
}
static void rec_fire(JSContext *ctx, struct sp_rec *r,
                     const char *type, JSValue ev)
{
    sp_fire(ctx, r->obj, r->listen, r->nlisten, ev, type);
    JS_FreeValue(ctx, ev);
}
static void rec_fire_simple(JSContext *ctx,
                            struct sp_rec *r,
                            const char *type)
{
    rec_fire(ctx, r, type, JS_NewObject(ctx));
}
static JSValue item_fn(JSContext *ctx,
                       JSValueConst this_val,
                       int argc, JSValueConst *argv)
{
    int32_t i = 0;
    if (argc >= 1)
        JS_ToInt32(ctx, &i, argv[0]);
    if (i < 0)
        return JS_NULL;
    return JS_GetPropertyUint32(ctx, this_val,
                                (uint32_t)i);
}
/* build results list: finals accumulated + current */
static JSValue rec_results(JSContext *ctx,
                           struct sp_rec *r, int is_final,
                           const char *transcript)
{
    JSValue list = JS_NewArray(ctx);
    int idx = 0, i;
    /* earlier finals in continuous mode are replayed
       as placeholder finals with the same phrase
       rotation (stated subset) */
    for (i = 0; i < r->results_n && i < 7; i++) {
        JSValue res = JS_NewArray(ctx);
        JSValue alt = JS_NewObject(ctx);
        const char *ph = r->has_inject
                             ? r->inject
                             : (!strncmp(r->lang, "zh", 2)
                                    ? REC_PHRASE_ZH[i % 3]
                                    : REC_PHRASE_EN[i % 3]);
        set_str(ctx, alt, "transcript", ph);
        JS_SetPropertyStr(ctx, alt, "confidence",
                          JS_NewFloat64(ctx, 0.92));
        JS_SetPropertyUint32(ctx, res, 0, alt);
        JS_SetPropertyStr(ctx, res, "isFinal",
                          JS_NewBool(ctx, 1));
        JS_SetPropertyStr(
            ctx, res, "item",
            JS_NewCFunction(ctx, item_fn, "item", 1));
        JS_SetPropertyUint32(ctx, list, (uint32_t)idx++,
                             res);
    }
    {
        JSValue res = JS_NewArray(ctx);
        static const double conf[5] = {0.92, 0.71, 0.55,
                                       0.41, 0.30};
        int a;
        for (a = 0; a < r->maxalt && a < 5; a++) {
            JSValue alt = JS_NewObject(ctx);
            char buf[300];
            if (a == 0)
                scopy(buf, transcript, sizeof buf);
            else
                snprintf(buf, sizeof buf, "%s (alt %d)",
                         transcript, a);
            set_str(ctx, alt, "transcript", buf);
            JS_SetPropertyStr(
                ctx, alt, "confidence",
                JS_NewFloat64(ctx, is_final ? conf[a]
                                            : 0));
            JS_SetPropertyUint32(ctx, res, (uint32_t)a,
                                 alt);
        }
        JS_SetPropertyStr(ctx, res, "isFinal",
                          JS_NewBool(ctx, is_final));
        JS_SetPropertyStr(
            ctx, res, "item",
            JS_NewCFunction(ctx, item_fn, "item", 1));
        JS_SetPropertyUint32(ctx, list, (uint32_t)idx++,
                             res);
    }
    JS_SetPropertyStr(ctx, list, "item",
                      JS_NewCFunction(ctx, item_fn,
                                      "item", 1));
    return list;
}
static void rec_fire_result(JSContext *ctx,
                            struct sp_rec *r, int is_final)
{
    JSValue ev = JS_NewObject(ctx);
    const char *ph = r->has_inject
                         ? r->inject
                         : (!strncmp(r->lang, "zh", 2)
                                ? REC_PHRASE_ZH
                                      [r->phrase_idx % 3]
                                : REC_PHRASE_EN
                                      [r->phrase_idx % 3]);
    JS_SetPropertyStr(ctx, ev, "resultIndex",
                      JS_NewInt32(ctx, r->results_n));
    JS_SetPropertyStr(ctx, ev, "results",
                      rec_results(ctx, r, is_final, ph));
    sp_marker(is_final ? "rec-final" : "rec-interim",
              r->results_n);
    rec_fire(ctx, r, "result", ev);
}
static void rec_end(JSContext *ctx, struct sp_rec *r,
                    const char *err)
{
    if (err) {
        JSValue ev = JS_NewObject(ctx);
        set_str(ctx, ev, "error", err);
        set_str(ctx, ev, "message",
                "simulated recognition");
        sp_marker("rec-error", 1);
        rec_fire(ctx, r, "error", ev);
    }
    r->phase = 0;
    r->stage = 0;
    r->stop_req = 0;
    if (g_sp.active_rec >= 0 &&
        &g_sp.recs[g_sp.active_rec] == r)
        g_sp.active_rec = -1;
    rec_fire_simple(ctx, r, "end");
    sp_marker("rec-end", 1);
}
static void rec_begin_session(JSContext *ctx,
                              struct sp_rec *r)
{
    r->phase = 2;
    r->stage = 0;
    r->t0 = js_host_millis();
    r->results_n = 0;
    r->phrase_idx = 0;
    sp_marker("rec-start", 1);
    rec_fire_simple(ctx, r, "start");
    rec_fire_simple(ctx, r, "audiostart");
    rec_fire_simple(ctx, r, "soundstart");
    rec_fire_simple(ctx, r, "speechstart");
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue rec_start(JSContext *ctx,
                         JSValueConst this_val,
                         int argc, JSValueConst *argv)
{
    struct sp_rec *r = rec_of(this_val);
    int perm;
    (void)argc; (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "bad receiver");
    if (r->phase != 0) {
        JSValue e = JS_NewError(ctx);
        set_str(ctx, e, "name", "InvalidStateError");
        set_str(ctx, e, "message",
                "recognition already started");
        return JS_Throw(ctx, e);
    }
    if (g_sp.active_rec >= 0 &&
        &g_sp.recs[g_sp.active_rec] != r) {
        r->phase = 3;
        r->t0 = js_host_millis();
        r->stage = 90; /* service-not-allowed */
        g_sp.active_rec = (int)(r - g_sp.recs);
        return JS_UNDEFINED;
    }
    g_sp.active_rec = (int)(r - g_sp.recs);
    if (!pp_allows("microphone")) {
        r->phase = 3;
        r->t0 = js_host_millis();
        r->stage = 91; /* not-allowed */
        return JS_UNDEFINED;
    }
    if (!g_sp.secure) {
        r->phase = 3;
        r->t0 = js_host_millis();
        r->stage = 90;
        return JS_UNDEFINED;
    }
    perm = speech_host_mic_request(g_sp.origin);
    if (perm == 1) {
        rec_begin_session(ctx, r);
    } else if (perm == 2) {
        r->phase = 3;
        r->t0 = js_host_millis();
        r->stage = 91; /* not-allowed */
    } else {
        r->phase = 1; /* prompt up */
        sp_marker("rec-prompt", 1);
    }
    return JS_UNDEFINED;
}
static JSValue rec_stop(JSContext *ctx,
                        JSValueConst this_val,
                        int argc, JSValueConst *argv)
{
    struct sp_rec *r = rec_of(this_val);
    (void)argc; (void)argv;
    if (r && r->phase == 2)
        r->stop_req = 1;
    return JS_UNDEFINED;
}
static JSValue rec_abort(JSContext *ctx,
                         JSValueConst this_val,
                         int argc, JSValueConst *argv)
{
    struct sp_rec *r = rec_of(this_val);
    (void)argc; (void)argv;
    if (r && (r->phase == 2 || r->phase == 1))
        rec_end(ctx, r, "aborted");
    return JS_UNDEFINED;
}
static JSValue rec_inject(JSContext *ctx,
                          JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    /* non-standard simulation hook (stated): sets
       the transcript the simulated recognizer will
       return */
    struct sp_rec *r = rec_of(this_val);
    const char *s;
    if (r && argc >= 1) {
        s = JS_ToCString(ctx, argv[0]);
        if (s) {
            scopy(r->inject, s, sizeof r->inject);
            r->has_inject = 1;
            JS_FreeCString(ctx, s);
        }
    }
    return JS_UNDEFINED;
}
static JSValue rec_add_listener(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct sp_rec *r = rec_of(this_val);
    if (r)
        listen_add(ctx, r->listen, &r->nlisten,
                   SP_MAXLISTEN, argc, argv);
    return JS_UNDEFINED;
}
static JSValue rec_remove_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct sp_rec *r = rec_of(this_val);
    if (r)
        listen_remove(ctx, r->listen, &r->nlisten,
                      argc, argv);
    return JS_UNDEFINED;
}
#define REC_GETSET(name, field, is_bool)                   \
    static JSValue rec_get_##name(                         \
        JSContext *ctx, JSValueConst this_val, int argc,   \
        JSValueConst *argv)                                \
    {                                                      \
        struct sp_rec *r = rec_of(this_val);               \
        (void)argc; (void)argv;                            \
        if (!r) return JS_UNDEFINED;                       \
        return is_bool ? JS_NewBool(ctx, r->field)         \
                       : JS_NewInt32(ctx, r->field);       \
    }                                                      \
    static JSValue rec_set_##name(JSContext *ctx,          \
                                  JSValueConst this_val,   \
                                  JSValueConst val)        \
    {                                                      \
        struct sp_rec *r = rec_of(this_val);               \
        if (r) {                                           \
            if (is_bool)                                   \
                r->field = JS_ToBool(ctx, val);            \
            else {                                         \
                int32_t v = 1;                             \
                JS_ToInt32(ctx, &v, val);                  \
                r->field = v < 1 ? 1 : v > 5 ? 5 : v;      \
            }                                              \
        }                                                  \
        return JS_UNDEFINED;                               \
    }
REC_GETSET(continuous, continuous, 1)
REC_GETSET(interim, interim, 1)
REC_GETSET(maxalt, maxalt, 0)
static JSValue rec_get_lang(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    struct sp_rec *r = rec_of(this_val);
    (void)argc; (void)argv;
    return JS_NewString(ctx, r ? r->lang : "");
}
static JSValue rec_set_lang(JSContext *ctx,
                            JSValueConst this_val,
                            JSValueConst val)
{
    struct sp_rec *r = rec_of(this_val);
    const char *s = JS_ToCString(ctx, val);
    if (r && s)
        scopy(r->lang, s, sizeof r->lang);
    if (s) JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue rec_get_grammars(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    struct sp_rec *r = rec_of(this_val);
    (void)argc; (void)argv;
    return r ? JS_DupValue(ctx, r->grammars) : JS_NULL;
}
static JSValue rec_set_grammars(JSContext *ctx,
                                JSValueConst this_val,
                                JSValueConst val)
{
    struct sp_rec *r = rec_of(this_val);
    if (r && JS_IsObject(val)) {
        JS_FreeValue(ctx, r->grammars);
        r->grammars = JS_DupValue(ctx, val);
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry rec_proto[] = {
    JS_CFUNC_DEF("start", 0, rec_start),
    JS_CFUNC_DEF("stop", 0, rec_stop),
    JS_CFUNC_DEF("abort", 0, rec_abort),
    JS_CFUNC_DEF("__alexSimulateResult", 1, rec_inject),
    JS_CFUNC_DEF("addEventListener", 2, rec_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 rec_remove_listener),
    JS_CGETSET_DEF("lang", rec_get_lang, rec_set_lang),
    JS_CGETSET_DEF("continuous", rec_get_continuous,
                   rec_set_continuous),
    JS_CGETSET_DEF("interimResults", rec_get_interim,
                   rec_set_interim),
    JS_CGETSET_DEF("maxAlternatives", rec_get_maxalt,
                   rec_set_maxalt),
    JS_CGETSET_DEF("grammars", rec_get_grammars,
                   rec_set_grammars),
};
static JSValue grammar_noop(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry grammar_proto[] = {
    JS_CFUNC_DEF("addFromString", 1, grammar_noop),
    JS_CFUNC_DEF("addFromURI", 1, grammar_noop),
    JS_CFUNC_DEF("item", 1, grammar_noop),
};
static JSValue grammar_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    JSValue o;
    (void)new_target; (void)argc; (void)argv;
    o = JS_NewObjectClass(ctx, cls_grammar_list);
    JS_SetPropertyStr(ctx, o, "length",
                      JS_NewInt32(ctx, 0));
    return o;
}
static JSValue rec_ctor(JSContext *ctx,
                        JSValueConst new_target,
                        int argc, JSValueConst *argv)
{
    int i;
    JSValue o;
    (void)new_target; (void)argc; (void)argv;
    for (i = 0; i < SP_MAXREC; i++)
        if (!g_sp.recs[i].used)
            break;
    if (i >= SP_MAXREC)
        return JS_ThrowTypeError(
            ctx, "too many recognition instances");
    o = JS_NewObjectClass(ctx, cls_rec);
    memset(&g_sp.recs[i], 0, sizeof g_sp.recs[i]);
    g_sp.recs[i].used = 1;
    g_sp.recs[i].obj = JS_DupValue(ctx, o);
    g_sp.recs[i].maxalt = 1;
    g_sp.recs[i].grammars = grammar_ctor(ctx, JS_UNDEFINED,
                                         0, 0);
    set_str(ctx, o, "serviceURI", "");
    JS_SetPropertyStr(ctx, o, "onstart", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onend", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onerror", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onresult", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onaudiostart", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onaudioend", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onsoundstart", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onsoundend", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onspeechstart", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onspeechend", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onnomatch", JS_NULL);
    sp_marker("rec-ctor", i);
    return o;
}
static JSValue illegal_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    (void)new_target; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

/* ================= tick / lifecycle ================= */
void speech_tick(void)
{
    JSContext *ctx = g_sp.ctx;
    u64 now;
    if (!ctx)
        return;
    now = js_host_millis();
    if (!g_sp.voices_fired) {
        JSValue ev;
        g_sp.voices_fired = 1;
        ev = JS_NewObject(ctx);
        sp_fire(ctx, g_sp.synth_obj, g_sp.synth_listen,
                g_sp.n_synth_listen, ev, "voiceschanged");
        JS_FreeValue(ctx, ev);
        sp_marker("voiceschanged", 2);
    }
    /* synthesis queue */
    if (!g_sp.speaking && g_sp.q_n && !g_sp.paused)
        sp_start_head(ctx);
    if (g_sp.speaking && !g_sp.paused) {
        struct sp_utt *u = &g_sp.queue[g_sp.q_head];
        int prog = sp_progress_samples();
        if (!g_sp.started_fired) {
            g_sp.started_fired = 1;
            utt_fire(ctx, u, "start", 0, 0, 0);
        }
        while (g_sp.next_seg < sp_nseg &&
               sp_segs[g_sp.next_seg].start_sample <=
                   prog) {
            utt_fire(ctx, u, "boundary",
                     sp_segs[g_sp.next_seg].char_index,
                     sp_segs[g_sp.next_seg].start_sample /
                         (double)SP_RATE,
                     0);
            g_sp.next_seg++;
        }
        if (prog >= g_sp.total_samples) {
            sp_finish_head(ctx, 0);
            js_burst_call(sp_noop_burst, 0);
        }
    }
    /* recognition */
    if (g_sp.active_rec >= 0) {
        struct sp_rec *r = &g_sp.recs[g_sp.active_rec];
        if (r->phase == 1) {
            int res = speech_host_mic_result();
            if (res == 1)
                rec_begin_session(ctx, r);
            else if (res == 2)
                rec_end(ctx, r, "not-allowed");
        } else if (r->phase == 3) {
            if (now - r->t0 >= 60)
                rec_end(ctx, r,
                        r->stage == 91
                            ? "not-allowed"
                            : "service-not-allowed");
        } else if (r->phase == 2) {
            u64 el = now - r->t0;
            if (r->stop_req) {
                if (r->stage < 2)
                    rec_fire_result(ctx, r, 1);
                rec_fire_simple(ctx, r, "speechend");
                rec_fire_simple(ctx, r, "soundend");
                rec_fire_simple(ctx, r, "audioend");
                rec_end(ctx, r, 0);
            } else if (r->stage == 0 && el >= 700) {
                r->stage = 1;
                if (r->interim)
                    rec_fire_result(ctx, r, 0);
            } else if (r->stage == 1 && el >= 1500) {
                r->stage = 2;
                rec_fire_result(ctx, r, 1);
                if (r->continuous) {
                    r->results_n++;
                    r->phrase_idx++;
                    r->stage = 0;
                    r->t0 = now;
                    if (r->results_n >= 7) {
                        rec_fire_simple(ctx, r,
                                        "speechend");
                        rec_fire_simple(ctx, r,
                                        "soundend");
                        rec_fire_simple(ctx, r,
                                        "audioend");
                        rec_end(ctx, r, 0);
                    }
                } else {
                    rec_fire_simple(ctx, r, "speechend");
                    rec_fire_simple(ctx, r, "soundend");
                    rec_fire_simple(ctx, r, "audioend");
                    rec_end(ctx, r, 0);
                }
            }
            js_burst_call(sp_noop_burst, 0);
        }
    }
}
void speech_end_page(void)
{
    JSContext *ctx = g_sp.ctx;
    int i;
    if (ctx) {
        if (g_sp.host_active) {
            speech_host_stop();
            g_sp.host_active = 0;
        }
        while (g_sp.q_n > 0) {
            struct sp_utt *u = &g_sp.queue[g_sp.q_head];
            listen_free(ctx, u->listen, &u->nlisten);
            JS_FreeValue(ctx, u->obj);
            g_sp.q_head = (g_sp.q_head + 1) % SP_MAXQ;
            g_sp.q_n--;
        }
        for (i = 0; i < SP_MAXREC; i++)
            if (g_sp.recs[i].used) {
                listen_free(ctx, g_sp.recs[i].listen,
                            &g_sp.recs[i].nlisten);
                JS_FreeValue(ctx, g_sp.recs[i].grammars);
                JS_FreeValue(ctx, g_sp.recs[i].obj);
            }
        listen_free(ctx, g_sp.synth_listen,
                    &g_sp.n_synth_listen);
        JS_FreeValue(ctx, g_sp.synth_obj);
        JS_FreeValue(ctx, g_sp.voices[0]);
        JS_FreeValue(ctx, g_sp.voices[1]);
        JS_FreeValue(ctx, g_sp.onvoiceschanged);
    }
    memset(&g_sp, 0, sizeof g_sp);
    g_sp.synth_obj = g_sp.voices[0] = g_sp.voices[1] =
        g_sp.onvoiceschanged = JS_UNDEFINED;
    g_sp.active_rec = -1;
}
void *speech_live_table(int *size)
{
    *size = (int)sizeof g_sp;
    return &g_sp;
}
static void sp_ensure_classes(JSContext *ctx, JSRuntime *rt)
{
    struct {
        JSClassID *id; const char *name;
        const JSCFunctionListEntry *proto; int nproto;
    } cls[] = {
        { &cls_synth, "SpeechSynthesis", synth_proto,
          (int)(sizeof synth_proto /
                sizeof synth_proto[0]) },
        { &cls_utt, "SpeechSynthesisUtterance", utt_proto,
          (int)(sizeof utt_proto / sizeof utt_proto[0]) },
        { &cls_voice, "SpeechSynthesisVoice", 0, 0 },
        { &cls_rec, "SpeechRecognition", rec_proto,
          (int)(sizeof rec_proto / sizeof rec_proto[0]) },
        { &cls_grammar_list, "SpeechGrammarList",
          grammar_proto,
          (int)(sizeof grammar_proto /
                sizeof grammar_proto[0]) },
    };
    int i;
    for (i = 0; i < 5; i++) {
        JSClassDef def;
        JSValue proto;
        if (!*cls[i].id)
            JS_NewClassID(cls[i].id);
        memset(&def, 0, sizeof def);
        def.class_name = cls[i].name;
        JS_NewClass(rt, *cls[i].id, &def);
        proto = JS_NewObject(ctx);
        if (cls[i].proto)
            JS_SetPropertyFunctionList(ctx, proto,
                                       cls[i].proto,
                                       cls[i].nproto);
        JS_SetClassProto(ctx, *cls[i].id, proto);
    }
}
static void install_ctor(JSContext *ctx, JSValue glob,
                         const char *name, JSClassID cid,
                         JSCFunction *fn)
{
    JSValue ctor = JS_NewCFunction2(
        ctx, fn, name, 0, JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx, cid));
    JS_SetPropertyStr(ctx, glob, name, ctor);
}
static JSValue make_voice(JSContext *ctx, const char *name,
                          const char *lang, int dflt)
{
    JSValue v = JS_NewObjectClass(ctx, cls_voice);
    set_str(ctx, v, "name", name);
    set_str(ctx, v, "lang", lang);
    set_str(ctx, v, "voiceURI", name);
    JS_SetPropertyStr(ctx, v, "localService",
                      JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, v, "default",
                      JS_NewBool(ctx, dflt));
    return v;
}
void speech_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, JSValue nav,
                    const char *url)
{
    (void)nav;
    memset(&g_sp, 0, sizeof g_sp);
    g_sp.ctx = ctx;
    g_sp.synth_obj = g_sp.onvoiceschanged = JS_UNDEFINED;
    g_sp.active_rec = -1;
    origin_of(url ? url : "", g_sp.origin,
              sizeof g_sp.origin);
    g_sp.secure = url_secure(url);
    sp_ensure_classes(ctx, rt);
    g_sp.voices[0] = make_voice(
        ctx, "Alex Formant English (simulated)",
        "en-US", 1);
    g_sp.voices[1] = make_voice(
        ctx, "Alex Formant Chinese (simulated)",
        "zh-CN", 0);
    g_sp.synth_obj = JS_NewObjectClass(ctx, cls_synth);
    JS_SetPropertyStr(ctx, glob, "speechSynthesis",
                      JS_DupValue(ctx, g_sp.synth_obj));
    install_ctor(ctx, glob, "SpeechSynthesis", cls_synth,
                 illegal_ctor);
    install_ctor(ctx, glob, "SpeechSynthesisUtterance",
                 cls_utt, utt_ctor);
    install_ctor(ctx, glob, "SpeechSynthesisVoice",
                 cls_voice, illegal_ctor);
    install_ctor(ctx, glob, "SpeechRecognition", cls_rec,
                 rec_ctor);
    install_ctor(ctx, glob, "webkitSpeechRecognition",
                 cls_rec, rec_ctor);
    install_ctor(ctx, glob, "SpeechGrammarList",
                 cls_grammar_list, grammar_ctor);
    sp_marker("install", g_sp.secure);
}

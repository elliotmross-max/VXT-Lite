/* Tests for the synth on a generated instrument; no Roland files needed.
 * Built with --wrap=malloc,calloc,free,fopen,opendir to check the audio path calls none of them. */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include "plugin_api_v1.h"

plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *);

static __thread int on_audio;
static int violations, fails;
void *__real_malloc(size_t); void *__real_calloc(size_t, size_t); void __real_free(void *);
FILE *__real_fopen(const char *, const char *); DIR *__real_opendir(const char *);
void *__wrap_malloc(size_t n) { if (on_audio) violations++; return __real_malloc(n); }
void *__wrap_calloc(size_t a, size_t b) { if (on_audio) violations++; return __real_calloc(a, b); }
void __wrap_free(void *p) { if (on_audio) violations++; __real_free(p); }
FILE *__wrap_fopen(const char *a, const char *b) { if (on_audio) violations++; return __real_fopen(a, b); }
DIR *__wrap_opendir(const char *a) { if (on_audio) violations++; return __real_opendir(a); }

#define CHECK(c, msg) do { int ok_ = (c); printf("%s  %s\n", ok_ ? "ok  " : "FAIL", msg); fails += !ok_; } while (0)

static plugin_api_v2_t *api;
static void *syn;
static int16_t buf[44100 * 8 * 2];

static void render(int frames) {
    on_audio = 1;
    for (int i = 0; i < frames; i += 128) api->render_block(syn, buf + 2 * i, 128);
    on_audio = 0;
}
static void midi(int a, int b, int c) {
    uint8_t m[3] = {(uint8_t)a, (uint8_t)b, (uint8_t)c};
    on_audio = 1; api->on_midi(syn, m, 3, 0); on_audio = 0;
}
static void set(const char *k, const char *v) { on_audio = 1; api->set_param(syn, k, v); on_audio = 0; }
static const char *get(const char *k) {
    static char out[8192];
    on_audio = 1; int n = api->get_param(syn, k, out, sizeof out); on_audio = 0;
    return n < 0 ? "" : out;
}
static double rms(int from, int to) {
    double s = 0;
    for (int i = from; i < to; i++) s += (double)buf[2 * i] * buf[2 * i];
    return sqrt(s / (to - from)) / 32768;
}
static double freq(int from, int to) { /* rising zero crossings per second */
    int n = 0;
    for (int i = from + 1; i < to; i++) n += buf[2 * i - 2] < 0 && buf[2 * i] >= 0;
    return n * 44100.0 / (to - from);
}
static void reset(void) { midi(0xb0, 120, 0); render(128); }
static void load(void) { for (int i = 0; i < 100; i++) { usleep(5000); render(128); } }

static void le(FILE *f, uint32_t v, int n) { while (n--) { fputc(v & 255, f); v >>= 8; } }
static void patch(const char *root, const char *name, double hz, int loop) {
    char p[600];
    snprintf(p, sizeof p, "%s/instruments/%s", root, name); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/instruments/%s/a.wav", root, name);
    FILE *f = fopen(p, "wb");
    int n = 44100;
    fputs("RIFF", f); le(f, 36 + n * 4, 4); fputs("WAVEfmt ", f); le(f, 16, 4); le(f, 1, 2); le(f, 2, 2);
    le(f, 44100, 4); le(f, 176400, 4); le(f, 4, 2); le(f, 16, 2); fputs("data", f); le(f, n * 4, 4);
    for (int i = 0; i < n; i++) {
        int v = (int)(8000 * sin(2 * M_PI * hz * i / 44100.0));
        le(f, (uint16_t)v, 2); le(f, (uint16_t)v, 2);
    }
    fclose(f);
    snprintf(p, sizeof p, "%s/instruments/%s/p.sfz", root, name);
    f = fopen(p, "w");
    fprintf(f, "<region> sample=a.wav lokey=0 hikey=127 pitch_keycenter=60 ampeg_release=0.05 %s\n",
            loop ? "loop_mode=loop_continuous loop_start=4410 loop_end=39689" : "loop_mode=no_loop");
    fclose(f);
}

int main(void) {
    char root[] = "/tmp/vxtlite-XXXXXX", p[600];
    if (!mkdtemp(root)) return 2;
    snprintf(p, sizeof p, "%s/instruments", root); mkdir(p, 0700);
    patch(root, "001 Loop", 441, 1);
    patch(root, "002 Once", 1000, 0);
    api = move_plugin_init_v2(NULL);
    syn = api->create_instance(root, NULL);
    load();

    CHECK(!strcmp(get("preset_count"), "2"), "both patches found");
    CHECK(!strcmp(get("preset_name"), "001 Loop"), "patches sorted by name");
    CHECK(get("chain_params")[0] == '[' && get("ui_hierarchy")[0] == '{', "UI metadata served");
    render(1280); CHECK(rms(0, 1280) == 0, "silent with no notes");

    midi(0x90, 60, 127); render(44100 * 3);
    CHECK(fabs(freq(0, 44100) - 441) < 3, "root note plays at recorded pitch");
    CHECK(rms(88200, 132000) > 0.05, "looped patch sustains past the sample end");
    midi(0x80, 60, 0); render(44100);
    CHECK(rms(22050, 44100) < 0.0005, "release reaches silence");

    reset(); midi(0x90, 72, 127); render(22016);
    CHECK(fabs(freq(0, 22016) - 882) < 6, "octave up doubles pitch");

    reset(); set("speed", "50"); midi(0x90, 60, 127); render(44032);
    CHECK(fabs(freq(4410, 44032) - 441) < 8, "half speed keeps pitch");

    set("preset", "1"); load();
    CHECK(!strcmp(get("preset_name"), "002 Once"), "patch switch");
    set("speed", "100"); reset(); midi(0x90, 60, 127); render(88064);
    CHECK(rms(50000, 88064) == 0, "one-shot ends with its sample");
    set("speed", "0"); set("start", "0.5"); reset(); midi(0x90, 60, 127); render(44100 * 4);
    CHECK(rms(44100 * 3, 44100 * 4) > 0.05, "freeze holds a one-shot");
    set("speed", "-100"); set("start", "0"); reset(); midi(0x90, 60, 127); render(22016);
    CHECK(rms(4410, 22016) > 0.05, "reverse sounds");

    set("speed", "100"); reset(); midi(0x90, 60, 127); render(22016);
    double open = rms(4410, 22016);
    set("cutoff", "0.2"); reset(); midi(0x90, 60, 127); render(22016);
    CHECK(rms(4410, 22016) < open * 0.2, "low-pass cuts a 1 kHz tone");

    char state[1024];
    snprintf(state, sizeof state, "%s", get("state"));
    set("cutoff", "1"); set("preset", "0"); set("state", state); load();
    CHECK(fabs(atof(get("cutoff")) - 0.2) < 0.001 && !strcmp(get("preset"), "1"), "state restores");

    set("cutoff", "nan"); set("preset", "1e300"); set("reso", "99");
    CHECK(fabs(atof(get("cutoff")) - 0.2) < 0.001 && !strcmp(get("preset"), "1") && atof(get("reso")) == 1,
          "bad values are ignored or clamped");

    set("cutoff", "0.5"); set("drive", "1"); set("lfo_pitch", "100"); set("lfo_cutoff", "1");
    for (int i = 0; i < 40; i++) midi(0x90, 30 + i * 2, 1 + i * 3);
    midi(0xe0, 127, 127); midi(0xb0, 64, 127); render(44032);
    for (int i = 0; i < 200; i++) { set("preset", i & 1 ? "1" : "0"); midi(0x90, 60, 100); render(256); usleep(1000); }
    CHECK(1, "survives voice stealing and rapid patch switching");
    CHECK(violations == 0, "no allocation or file access on the audio path");

    api->destroy_instance(syn);
    snprintf(p, sizeof p, "rm -rf %s", root);
    if (system(p)) fails++;
    printf("%d failure(s)\n", fails);
    return fails != 0;
}

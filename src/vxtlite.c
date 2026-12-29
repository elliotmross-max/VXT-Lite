/* VXT Lite: a small sample-based synth for Schwung. SPDX-License-Identifier: GPL-3.0-only
 *
 * Oscillators are samples rendered from V-Synth XT patches (see tools/). Playback time is
 * independent of pitch (granular), followed by a state-variable filter, ADSR and one LFO.
 *
 * Threading: render_block, on_midi, set_param and get_param do no file I/O, allocation or
 * locking. A per-instance loader thread reads samples and hands them over through atomics.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "plugin_api_v1.h"

#ifdef __aarch64__
/* Bind to the old symbol versions so a new toolchain's build still loads on Move's glibc. */
__asm__(".symver pthread_create,pthread_create@GLIBC_2.17");
__asm__(".symver pthread_join,pthread_join@GLIBC_2.17");
__asm__(".symver fmod,fmod@GLIBC_2.17");
__asm__(".symver fmodf,fmodf@GLIBC_2.17");
#endif

#define SR 44100.0f
#define VOICES 16
#define MAX_PATCHES 512
#define MAX_ZONES 64
#define NAME_LEN 64
#define PATH_LEN 512
#define GRAIN 2048
#define HOP (GRAIN / 2)
#define CTL 32 /* samples between filter and LFO updates */

typedef struct { int16_t *pcm; int frames, lo, hi, root, loop, ls, le; float release; } Zone;
typedef struct { int n; Zone z[MAX_ZONES]; } Bank;

enum { P_SPEED, P_START, P_CUTOFF, P_RESO, P_ENV, P_ATTACK, P_DECAY, P_SUSTAIN, P_RELEASE,
       P_LFO_RATE, P_LFO_PITCH, P_LFO_CUTOFF, P_DRIVE, P_VEL_CUTOFF, P_TUNE, P_GAIN, P_COUNT };
typedef struct { const char *key, *name; float min, max, def, step; } Param;
static const Param PARAMS[P_COUNT] = {
    {"speed", "Time %", -200, 200, 100, 1},     {"start", "Start", 0, 1, 0, 0.01f},
    {"cutoff", "Cutoff", 0, 1, 1, 0.01f},       {"reso", "Reso", 0, 1, 0, 0.01f},
    {"env_amt", "Env>Filter", -1, 1, 0, 0.01f}, {"attack", "Attack s", 0, 5, 0, 0.01f},
    {"decay", "Decay s", 0.01f, 10, 1, 0.05f},  {"sustain", "Sustain", 0, 1, 1, 0.01f},
    {"release", "Release s", 0, 10, 0, 0.05f},  {"lfo_rate", "LFO Hz", 0.05f, 20, 5, 0.05f},
    {"lfo_pitch", "LFO>Pitch", 0, 100, 0, 1},   {"lfo_cutoff", "LFO>Filter", 0, 1, 0, 0.01f},
    {"drive", "Drive", 0, 1, 0, 0.01f},         {"vel_cutoff", "Vel>Filter", 0, 1, 0, 0.01f},
    {"tune", "Tune ct", -100, 100, 0, 1},       {"gain", "Gain", 0, 2, 0.7f, 0.02f},
};

typedef struct { double pos; int age; } Grain;
typedef struct {
    int on, note, released, held, attacking;
    unsigned order;
    const Zone *z;
    float vel, amp, env, ic1[2], ic2[2], a1, a2, a3;
    double head, ratio;
    Grain g[2];
    int clock, granular;
} Voice;

typedef struct {
    char dir[PATH_LEN];
    char names[MAX_PATCHES][NAME_LEN];
    atomic_int count, want, loaded, stop, failed;
    _Atomic(Bank *) pending, retired;
    Bank *cur; /* audio thread only */
    _Atomic float p[P_COUNT];
    Voice v[VOICES];
    unsigned order;
    float bend, wheel, lfo_phase;
    int pedal;
    pthread_t loader;
} Synth;

/* ---------------------------------------------------------------- loader thread */

static void bank_free(Bank *b) {
    if (!b) return;
    for (int i = 0; i < b->n; i++) free(b->z[i].pcm);
    free(b);
}

static uint32_t le32(const unsigned char *p) {
    return p[0] | p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* 16-bit stereo 44.1 kHz WAV only, which is what make_sfz.py writes. */
static int16_t *read_wav(const char *path, int *frames) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char h[12], c[8], fmt[16];
    int16_t *pcm = NULL;
    int ok_fmt = 0;
    if (fread(h, 1, 12, f) == 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4)) {
        while (fread(c, 1, 8, f) == 8) {
            uint32_t n = le32(c + 4);
            if (!memcmp(c, "fmt ", 4) && n >= 16) {
                if (fread(fmt, 1, 16, f) != 16) break;
                ok_fmt = fmt[0] == 1 && fmt[2] == 2 && le32(fmt + 4) == 44100 && fmt[14] == 16;
                fseek(f, (long)(n - 16 + (n & 1)), SEEK_CUR);
            } else if (!memcmp(c, "data", 4)) {
                if (!ok_fmt || n < 8 || n > 64u << 20) break;
                pcm = malloc(n);
                if (pcm) *frames = (int)(fread(pcm, 4, n / 4, f));
                break;
            } else if (fseek(f, (long)(n + (n & 1)), SEEK_CUR)) {
                break;
            }
        }
    }
    fclose(f);
    if (pcm && *frames < 2) { free(pcm); pcm = NULL; }
    return pcm;
}

static double opt(const char *line, const char *key, double def) {
    const char *s = strstr(line, key);
    return s ? strtod(s + strlen(key), NULL) : def;
}

static Bank *bank_load(const char *root, const char *name) {
    char dir[PATH_LEN * 2], path[PATH_LEN * 3], line[1024];
    snprintf(dir, sizeof dir, "%s/%s", root, name);
    DIR *d = opendir(dir);
    if (!d) return NULL;
    FILE *f = NULL;
    for (struct dirent *e; !f && (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n > 4 && !strcasecmp(e->d_name + n - 4, ".sfz")) {
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            f = fopen(path, "r");
        }
    }
    closedir(d);
    if (!f) return NULL;
    Bank *b = calloc(1, sizeof *b);
    while (b && b->n < MAX_ZONES && fgets(line, sizeof line, f)) {
        char *s = strstr(line, "sample=");
        if (strncmp(line, "<region>", 8) || !s) continue;
        s += 7;
        int len = (int)strcspn(s, " \r\n");
        if (strstr(s, "..")) continue;
        Zone z = {0};
        snprintf(path, sizeof path, "%s/%.*s", dir, len, s);
        z.pcm = read_wav(path, &z.frames);
        if (!z.pcm) continue;
        z.lo = (int)opt(line, "lokey=", 0);
        z.hi = (int)opt(line, "hikey=", 127);
        z.root = (int)opt(line, "pitch_keycenter=", 60);
        z.release = (float)opt(line, "ampeg_release=", 0.2);
        z.loop = strstr(line, "loop_mode=loop_continuous") != NULL;
        z.ls = (int)opt(line, "loop_start=", 0);
        z.le = (int)opt(line, "loop_end=", z.frames - 1);
        if (z.loop && (z.ls < 0 || z.le >= z.frames || z.le - z.ls < 2)) z.loop = 0;
        b->z[b->n++] = z;
    }
    fclose(f);
    if (b && !b->n) { bank_free(b); b = NULL; }
    return b;
}

static int by_name(const void *a, const void *b) { return strcmp(a, b); }

static void *loader(void *arg) {
    Synth *s = arg;
    struct sched_param sp = {0};
    sched_setscheduler(0, SCHED_OTHER, &sp);
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set); CPU_SET(1, &set); CPU_SET(2, &set);
    sched_setaffinity(0, sizeof set, &set);

    int n = 0;
    DIR *d = opendir(s->dir);
    if (d) {
        for (struct dirent *e; n < MAX_PATCHES && (e = readdir(d));) {
            if (e->d_name[0] == '.' || strlen(e->d_name) >= NAME_LEN) continue;
            strcpy(s->names[n++], e->d_name);
        }
        closedir(d);
    }
    qsort(s->names, (size_t)n, NAME_LEN, by_name);
    atomic_store(&s->count, n);
    if (!n) atomic_store(&s->failed, 1);

    int have = -1;
    while (!atomic_load(&s->stop)) {
        bank_free(atomic_exchange(&s->retired, NULL));
        int want = atomic_load(&s->want);
        if (n && want != have) {
            have = want;
            int i = want < 0 ? 0 : want >= n ? n - 1 : want;
            Bank *b = bank_load(s->dir, s->names[i]);
            atomic_store(&s->failed, !b);
            if (b) bank_free(atomic_exchange(&s->pending, b));
            atomic_store(&s->loaded, want);
        }
        nanosleep(&(struct timespec){0, 10000000}, NULL);
    }
    return NULL;
}

/* ---------------------------------------------------------------- audio thread */

static float param(Synth *s, int i) { return atomic_load_explicit(&s->p[i], memory_order_relaxed); }

static float clampf(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }

/* Adds the sample at `pos`, weighted by `w`, wrapping inside the loop. */
static void read_at(const Zone *z, double pos, float w, float out[2]) {
    if (z->loop && pos > z->le) pos = z->ls + fmod(pos - z->ls, z->le - z->ls + 1);
    if (pos < 0 || pos > z->frames - 1) return;
    int i = (int)pos, j = i + 1;
    float f = (float)(pos - i);
    if (z->loop && i >= z->le) j = z->ls;
    if (j >= z->frames) j = i;
    for (int c = 0; c < 2; c++) {
        float a = z->pcm[2 * i + c], b = z->pcm[2 * j + c];
        out[c] += w * (a + (b - a) * f) / 32768.0f;
    }
}

static void note_on(Synth *s, int note, int vel) {
    if (!s->cur) return;
    const Zone *z = NULL;
    for (int i = 0; i < s->cur->n && !z; i++)
        if (note >= s->cur->z[i].lo && note <= s->cur->z[i].hi) z = &s->cur->z[i];
    if (!z) return;
    Voice *v = &s->v[0];
    for (int i = 0; i < VOICES; i++) {
        if (!s->v[i].on) { v = &s->v[i]; break; }
        if (s->v[i].order < v->order) v = &s->v[i];
    }
    memset(v, 0, sizeof *v);
    v->on = v->held = v->attacking = 1;
    v->note = note;
    v->order = ++s->order;
    v->z = z;
    v->vel = vel / 127.0f;
    v->amp = 0.3f + 0.7f * v->vel * v->vel;
    float speed = param(s, P_SPEED) / 100.0f, start = param(s, P_START);
    int end = z->loop ? z->le : z->frames - 1;
    v->head = start * end;
    if (speed < 0) v->head = (1.0f - start) * end; /* reverse starts from the far end */
    v->granular = speed != 1.0f;
    v->g[0] = (Grain){v->head, HOP}; /* starts at the window peak, so the attack is not faded */
    v->g[1] = (Grain){v->head, 0};
}

static void release_note(Synth *s, int note) {
    for (int i = 0; i < VOICES; i++) {
        Voice *v = &s->v[i];
        if (v->on && v->note == note && v->held) {
            v->held = 0;
            if (!s->pedal) v->released = 1;
        }
    }
}

static void on_midi(void *inst, const uint8_t *m, int len, int source) {
    (void)source;
    Synth *s = inst;
    if (!s || len < 2) return;
    int type = m[0] & 0xf0, d1 = m[1] & 127, d2 = len > 2 ? m[2] & 127 : 0;
    if (type == 0x90 && d2) note_on(s, d1, d2);
    else if (type == 0x80 || type == 0x90) release_note(s, d1);
    else if (type == 0xe0) s->bend = ((d2 << 7 | d1) - 8192) / 8192.0f * 2.0f;
    else if (type == 0xb0 && d1 == 1) s->wheel = d2 / 127.0f;
    else if (type == 0xb0 && d1 == 64) {
        s->pedal = d2 >= 64;
        if (!s->pedal)
            for (int i = 0; i < VOICES; i++)
                if (s->v[i].on && !s->v[i].held) s->v[i].released = 1;
    } else if (type == 0xb0 && (d1 == 120 || d1 == 123)) {
        for (int i = 0; i < VOICES; i++) {
            if (d1 == 120) s->v[i].on = 0;
            else { s->v[i].held = 0; s->v[i].released = 1; }
        }
    }
}

static void render_block(void *inst, int16_t *out, int frames) {
    Synth *s = inst;
    memset(out, 0, (size_t)frames * 4);
    if (!s) return;
    if (atomic_load(&s->pending) && !atomic_load(&s->retired)) {
        Bank *next = atomic_exchange(&s->pending, NULL);
        if (next) {
            for (int i = 0; i < VOICES; i++) s->v[i].on = 0;
            atomic_store(&s->retired, s->cur);
            s->cur = next;
        }
    }
    float p[P_COUNT];
    for (int i = 0; i < P_COUNT; i++) p[i] = param(s, i);
    float speed = p[P_SPEED] / 100.0f;
    float k = 2.0f - 1.96f * p[P_RESO];
    float attack = p[P_ATTACK] > 0 ? 1.0f / (p[P_ATTACK] * SR) : 1.0f;
    float decay = expf(-4.6f / (p[P_DECAY] * SR));
    float drive = 8.0f * p[P_DRIVE];
    int filtering = p[P_CUTOFF] < 1 || p[P_ENV] != 0 || p[P_LFO_CUTOFF] > 0 || p[P_VEL_CUTOFF] > 0;

    for (int done = 0; done < frames; done += CTL) {
        int n = frames - done < CTL ? frames - done : CTL;
        float mix[CTL][2] = {{0}};
        float lfo = sinf(6.2831853f * s->lfo_phase);
        s->lfo_phase = fmodf(s->lfo_phase + p[P_LFO_RATE] * n / SR, 1.0f);
        float cents = p[P_TUNE] + 100.0f * s->bend + lfo * (p[P_LFO_PITCH] + 50.0f * s->wheel);

        for (int vi = 0; vi < VOICES; vi++) {
            Voice *v = &s->v[vi];
            if (!v->on) continue;
            const Zone *z = v->z;
            v->ratio = pow(2.0, (v->note - z->root) / 12.0 + cents / 1200.0);
            float rel_s = p[P_RELEASE] > 0 ? p[P_RELEASE] : z->release;
            float rel = expf(-6.9f / (fmaxf(rel_s, 0.005f) * SR));
            if (filtering) {
                float c = p[P_CUTOFF] + p[P_ENV] * v->env + p[P_LFO_CUTOFF] * lfo * 0.5f
                          - p[P_VEL_CUTOFF] * (1.0f - v->vel);
                float hz = 20.0f * powf(900.0f, clampf(c, 0, 1));
                float g = tanf(3.1415927f * hz / SR);
                v->a1 = 1.0f / (1.0f + g * (g + k));
                v->a2 = g * v->a1;
                v->a3 = g * v->a2;
            }
            if (speed != 1.0f && !v->granular) { /* Time moved while the note sounds. */
                v->granular = 1;
                v->g[0] = (Grain){v->head, HOP};
                v->g[1] = (Grain){v->head, 0};
            }
            for (int i = 0; i < n; i++) {
                float x[2] = {0, 0};
                if (!v->granular) {
                    read_at(z, v->head, 1.0f, x);
                    v->head += v->ratio;
                    if (!z->loop && v->head > z->frames - 1) v->on = 0;
                } else {
                    for (int gi = 0; gi < 2; gi++) {
                        Grain *g = &v->g[gi];
                        if (g->age >= GRAIN) *g = (Grain){v->head, 0};
                        float w = sinf(3.1415927f * g->age / GRAIN);
                        read_at(z, g->pos, w * w, x);
                        g->pos += v->ratio;
                        g->age++;
                    }
                    v->head += speed;
                    if (z->loop) {
                        double len = z->le - z->ls + 1;
                        if (speed > 0 && v->head > z->le) v->head -= len;
                        if (speed < 0 && v->head < z->ls) v->head += len;
                    } else if (v->head < 0 || v->head > z->frames - 1) {
                        v->on = 0;
                    }
                }
                if (v->released) v->env *= rel;
                else if (v->attacking) {
                    v->env += attack;
                    if (v->env >= 1.0f) { v->env = 1.0f; v->attacking = 0; }
                } else v->env = p[P_SUSTAIN] + (v->env - p[P_SUSTAIN]) * decay;
                for (int c = 0; c < 2; c++) {
                    float y = x[c];
                    if (filtering) {
                        float v3 = y - v->ic2[c];
                        float v1 = v->a1 * v->ic1[c] + v->a2 * v3;
                        float v2 = v->ic2[c] + v->a2 * v->ic1[c] + v->a3 * v3;
                        v->ic1[c] = 2 * v1 - v->ic1[c];
                        v->ic2[c] = 2 * v2 - v->ic2[c];
                        y = v2;
                    }
                    mix[i][c] += y * v->env * v->amp;
                }
                if (v->released && v->env < 0.0001f) v->on = 0;
                if (!v->on) break;
            }
        }
        for (int i = 0; i < n; i++)
            for (int c = 0; c < 2; c++) {
                float y = mix[i][c] * p[P_GAIN];
                if (drive > 0) y = y * (1 + drive) / (1 + drive * fabsf(y));
                out[2 * (done + i) + c] = (int16_t)(clampf(y, -1, 1) * 32767.0f);
            }
    }
}

/* ---------------------------------------------------------------- parameters */

static void set_one(Synth *s, int i, double x) {
    if (isfinite(x)) atomic_store(&s->p[i], clampf((float)x, PARAMS[i].min, PARAMS[i].max));
}

static void set_preset(Synth *s, double x) {
    if (!isfinite(x)) return;
    atomic_store(&s->want, x < 0 ? 0 : x >= MAX_PATCHES ? MAX_PATCHES - 1 : (int)x);
}

static void set_param(void *inst, const char *key, const char *val) {
    Synth *s = inst;
    if (!s || !key || !val) return;
    if (!strcmp(key, "preset")) set_preset(s, strtod(val, NULL));
    else if (!strcmp(key, "state")) {
        const char *q = strstr(val, "\"preset\":");
        if (q) set_preset(s, strtod(q + 9, NULL));
        for (int i = 0; i < P_COUNT; i++) {
            char tag[32];
            snprintf(tag, sizeof tag, "\"%s\":", PARAMS[i].key);
            if ((q = strstr(val, tag))) set_one(s, i, strtod(q + strlen(tag), NULL));
        }
    } else
        for (int i = 0; i < P_COUNT; i++)
            if (!strcmp(key, PARAMS[i].key)) set_one(s, i, strtod(val, NULL));
}

#define PUT(...) do { if (w < len) w += snprintf(buf + w, (size_t)(len - w), __VA_ARGS__); } while (0)

static int get_param(void *inst, const char *key, char *buf, int len) {
    Synth *s = inst;
    if (!s || !key || !buf || len <= 0) return -1;
    int w = 0, count = atomic_load(&s->count), want = atomic_load(&s->want);
    int cur = want >= count ? count - 1 : want;
    if (!strcmp(key, "preset")) PUT("%d", cur < 0 ? want : cur);
    else if (!strcmp(key, "preset_count")) PUT("%d", count);
    else if (!strcmp(key, "preset_name") || !strcmp(key, "patch_name"))
        PUT("%s", cur >= 0 ? s->names[cur] : "No patches");
    else if (!strcmp(key, "name")) PUT("VXT Lite");
    else if (!strcmp(key, "state")) {
        PUT("{\"preset\":%d", want);
        for (int i = 0; i < P_COUNT; i++) PUT(",\"%s\":%.3f", PARAMS[i].key, param(s, i));
        PUT("}");
    } else if (!strcmp(key, "chain_params")) {
        PUT("[{\"key\":\"preset\",\"name\":\"Patch\",\"type\":\"int\",\"min\":0,"
            "\"max_param\":\"preset_count\",\"default\":0}");
        for (int i = 0; i < P_COUNT; i++) {
            const Param *q = &PARAMS[i];
            PUT(",{\"key\":\"%s\",\"name\":\"%s\",\"type\":\"float\",\"min\":%g,\"max\":%g,"
                "\"default\":%g,\"step\":%g}", q->key, q->name, q->min, q->max, q->def, q->step);
        }
        PUT("]");
    } else if (!strcmp(key, "ui_hierarchy")) {
        PUT("{\"modes\":null,\"levels\":{\"root\":{\"label\":\"VXT Lite\",\"list_param\":\"preset\","
            "\"count_param\":\"preset_count\",\"name_param\":\"preset_name\",\"children\":null,"
            "\"knobs\":[\"speed\",\"start\",\"cutoff\",\"reso\",\"attack\",\"release\",\"lfo_pitch\",\"drive\"],"
            "\"params\":[");
        for (int i = 0; i < P_COUNT; i++)
            PUT("%s{\"key\":\"%s\",\"label\":\"%s\"}", i ? "," : "", PARAMS[i].key, PARAMS[i].name);
        PUT("]}}}");
    } else {
        for (int i = 0; i < P_COUNT; i++)
            if (!strcmp(key, PARAMS[i].key)) { PUT("%.3f", param(s, i)); return w < len ? w : -1; }
        return -1;
    }
    return w < len ? w : -1;
}

static int get_error(void *inst, char *buf, int len) {
    Synth *s = inst;
    if (!s || !atomic_load(&s->failed)) return 0;
    return snprintf(buf, (size_t)len, "No playable patches in instruments/");
}

/* ---------------------------------------------------------------- lifecycle */

static void *create_instance(const char *module_dir, const char *json_defaults) {
    Synth *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    snprintf(s->dir, sizeof s->dir, "%s/instruments", module_dir);
    for (int i = 0; i < P_COUNT; i++) atomic_init(&s->p[i], PARAMS[i].def);
    atomic_init(&s->loaded, -1);
    if (json_defaults) set_param(s, "state", json_defaults);
    if (pthread_create(&s->loader, NULL, loader, s)) { free(s); return NULL; }
    return s;
}

static void destroy_instance(void *inst) {
    Synth *s = inst;
    if (!s) return;
    atomic_store(&s->stop, 1);
    pthread_join(s->loader, NULL);
    bank_free(s->cur);
    bank_free(atomic_load(&s->pending));
    bank_free(atomic_load(&s->retired));
    free(s);
}

static plugin_api_v2_t API = {
    .api_version = 2,
    .create_instance = create_instance,
    .destroy_instance = destroy_instance,
    .on_midi = on_midi,
    .set_param = set_param,
    .get_param = get_param,
    .get_error = get_error,
    .render_block = render_block,
};

__attribute__((visibility("default"))) plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *host) {
    (void)host;
    return &API;
}

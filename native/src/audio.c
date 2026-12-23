// Procedural chill soundtrack for pspkg.
//
// Everything here is synthesised from scratch in the audio callback: a slow
// four-chord D-major ambient pad, soft sub bass, a sparse pentatonic pluck
// melody with a stereo feedback echo, airy noise and a whisper of vinyl
// crackle. No samples, no external files, nothing copyrighted.
#include "audio.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifndef AUDIO_TEST
#include <SDL2/SDL.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    double sr;
    uint64_t frame;
    float* echo_l;
    float* echo_r;
    int echo_len;
    int echo_pos;
    float air_l, air_r;
    float lp_l, lp_r;
    uint32_t rng;
    float crackle;
} music_t;

static music_t g_m;
static int g_music_ready;

/* 4-bar progression: Dmaj9 -> Bm9 -> Gmaj7 -> A7sus4 (MIDI note numbers). */
static const int CHORD[4][5] = {
    {50, 54, 57, 61, 64},
    {47, 50, 54, 57, 61},
    {43, 47, 50, 54, 57},
    {45, 50, 52, 55, 59},
};
static const int CHORD_BASS[4] = {38, 35, 31, 33};

/* 8 bars of eighth-note slots; 0 = rest. D-major pentatonic (D E F# A B). */
static const int MELODY[64] = {
    69, 0, 0, 71, 0, 74, 0, 0,   /* bar 1: A . . B . D5 . . */
    0, 0, 71, 0, 69, 0, 66, 0,   /* bar 2: . . B . A . F# . */
    64, 0, 0, 66, 0, 69, 0, 0,   /* bar 3: E . . F# . A . . */
    0, 71, 0, 0, 69, 0, 0, 0,    /* bar 4: . B . . A . . . */
    66, 0, 69, 0, 71, 0, 74, 0,  /* bar 5: F# . A . B . D5 . */
    0, 0, 71, 0, 0, 69, 0, 0,    /* bar 6: . . B . . A . . */
    66, 0, 0, 64, 0, 66, 0, 69,  /* bar 7: F# . . E . F# . A */
    0, 0, 0, 0, 71, 0, 0, 0,     /* bar 8: . . . . B . . . */
};

static double midi_hz(int midi) { return 440.0 * pow(2.0, (double)(midi - 69) / 12.0); }
static float smoothstep(double x) {
    if (x <= 0.0) return 0.0f;
    if (x >= 1.0) return 1.0f;
    return (float)(x * x * (3.0 - 2.0 * x));
}
static float rng_f(uint32_t* s) {
    *s = *s * 1664525u + 1013904223u;
    return (float)((int32_t)(*s >> 8)) / 8388608.0f; /* roughly -1..1 */
}

static int music_init(music_t* m, double sr) {
    memset(m, 0, sizeof *m);
    m->sr = sr > 8000.0 ? sr : 44100.0;
    m->echo_len = (int)(m->sr * 0.42) + 1;
    m->echo_l = (float*)calloc((size_t)m->echo_len, sizeof(float));
    m->echo_r = (float*)calloc((size_t)m->echo_len, sizeof(float));
    if (!m->echo_l || !m->echo_r) {
        free(m->echo_l);
        free(m->echo_r);
        m->echo_l = m->echo_r = NULL;
        return -1;
    }
    m->echo_pos = 0;
    m->rng = 0x8F3A21C7u;
    m->lp_l = m->lp_r = 0.0f;
    m->air_l = m->air_r = 0.0f;
    m->crackle = 0.0f;
    return 0;
}

static void music_render(music_t* m, int16_t* out, int frames) {
    const double sr = m->sr;
    const double bpm = 66.0;
    const double beat = 60.0 / bpm;
    const double bar = beat * 4.0;
    const double eighth = beat * 0.5;
    const double two_pi = 2.0 * M_PI;
    const double lp_a = 1.0 - exp(-two_pi * 3200.0 / sr);
    const double air_a = 1.0 - exp(-two_pi * 520.0 / sr);
    const int echo_len = m->echo_len > 0 ? m->echo_len : 1;

    for (int i = 0; i < frames; i++) {
        double t = (double)m->frame / sr;
        double bp = fmod(t, bar) / bar;
        double bar_sec = bp * bar;
        int chord_idx = (int)(fmod(t, bar * 4.0) / bar) & 3;
        if (chord_idx < 0) chord_idx = 0;

        /* --- pad: 5 voices, detuned L/R, slow fade in/out each bar --- */
        float pad_l = 0.0f, pad_r = 0.0f;
        {
            double att = bar_sec / 0.9;
            double rel = (bar - bar_sec) / 0.9;
            float cenv = smoothstep(att) * smoothstep(rel);
            for (int v = 0; v < 5; v++) {
                double f = midi_hz(CHORD[chord_idx][v]);
                double lfo = 0.78 + 0.22 * sin(two_pi * 0.07 * t + (double)v * 1.3);
                double p1 = two_pi * f * 0.997 * t + (double)v * 0.7;
                double p2 = two_pi * f * 1.003 * t + (double)v * 0.7;
                float s1 = (float)(sin(p1) + 0.28 * sin(2.0 * p1) + 0.08 * sin(3.0 * p1));
                float s2 = (float)(sin(p2) + 0.28 * sin(2.0 * p2) + 0.08 * sin(3.0 * p2));
                float pan = -0.55f + (float)v * 0.27f;
                if (pan < -0.6f) pan = -0.6f;
                if (pan > 0.6f) pan = 0.6f;
                float a = (float)(0.036 * cenv * lfo);
                float gl = a * (0.75f - 0.25f * pan);
                float gr = a * (0.75f + 0.25f * pan);
                pad_l += s1 * gl;
                pad_r += s2 * gr;
            }
        }

        /* --- sub bass --- */
        float bass = 0.0f;
        {
            double f = midi_hz(CHORD_BASS[chord_idx]);
            double att = bar_sec / 0.25;
            double rel = (bar - bar_sec) / 0.25;
            float cenv = smoothstep(att) * smoothstep(rel);
            double pulse = 0.72 + 0.28 * sin(two_pi * (t / beat) - 1.2);
            double p = two_pi * f * t;
            bass = (float)((sin(p) + 0.18 * sin(2.0 * p)) * 0.105 * cenv * pulse);
        }

        /* --- pluck melody + feedback echo --- */
        float dry = 0.0f;
        {
            double e8f = t / eighth;
            long long e8 = (long long)e8f;
            double in_slot = (e8f - (double)e8) * eighth;
            for (int k = 0; k < 2; k++) {
                long long slot = e8 - k;
                if (slot < 0) continue;
                int note = MELODY[slot % 64];
                if (note <= 0) continue;
                double tl = in_slot + (k == 0 ? 0.0 : eighth);
                if (tl > 2.2) continue;
                double f = midi_hz(note);
                double env = exp(-tl * 2.6) * (1.0 - exp(-tl * 90.0));
                double ph = two_pi * f * tl;
                float s = (float)((sin(ph) + 0.22 * sin(2.0 * ph) * exp(-tl * 5.0)) * env * 0.085);
                dry += s * (k == 0 ? 1.0f : 0.9f);
            }
        }
        float el = m->echo_l[m->echo_pos];
        float er = m->echo_r[m->echo_pos];
        m->echo_l[m->echo_pos] = dry + 0.34f * er;
        m->echo_r[m->echo_pos] = dry * 0.92f + 0.34f * el;
        if (++m->echo_pos >= echo_len) m->echo_pos = 0;

        float echo_l = el * 0.34f;
        float echo_r = er * 0.38f;

        /* --- airy noise bed --- */
        float n = rng_f(&m->rng);
        m->air_l += (float)air_a * (n - m->air_l);
        m->air_r += (float)air_a * (n * 0.8f - m->air_r);

        /* --- sparse vinyl crackle --- */
        m->crackle *= 0.9965f;
        if ((m->rng & 0xFFFFu) < 9u) {
            m->crackle += ((m->rng >> 16) & 1u) ? 0.055f : -0.055f;
        }

        float l = pad_l + bass + dry + echo_l + m->air_l * 0.020f + m->crackle * 0.6f;
        float r = pad_r + bass + dry * 0.92f + echo_r + m->air_r * 0.020f + m->crackle * 0.6f;

        /* gentle master low-pass for warmth */
        m->lp_l += (float)lp_a * (l - m->lp_l);
        m->lp_r += (float)lp_a * (r - m->lp_r);
        l = m->lp_l;
        r = m->lp_r;

        /* fade in over the first two seconds */
        double fade = t < 2.0 ? t / 2.0 : 1.0;
        l = tanhf(l * (float)fade * 1.05f) * 0.82f;
        r = tanhf(r * (float)fade * 1.05f) * 0.82f;

        if (l > 0.98f) l = 0.98f;
        if (l < -0.98f) l = -0.98f;
        if (r > 0.98f) r = 0.98f;
        if (r < -0.98f) r = -0.98f;
        out[i * 2] = (int16_t)(l * 32767.0f);
        out[i * 2 + 1] = (int16_t)(r * 32767.0f);
        m->frame++;
    }
}

#ifndef AUDIO_TEST
static SDL_AudioDeviceID g_dev;

static void SDLCALL audio_callback(void* ud, Uint8* stream, int len) {
    (void)ud;
    int frames = len / (int)(sizeof(int16_t) * 2);
    if (frames > 0 && g_music_ready) music_render(&g_m, (int16_t*)stream, frames);
    else if (len > 0) memset(stream, 0, (size_t)len);
}

int audio_init(void) {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        g_music_ready = 0;
        return -1;
    }
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof want);
    memset(&have, 0, sizeof have);
    want.freq = 44100;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = audio_callback;
    want.userdata = NULL;
    g_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_SAMPLES_CHANGE);
    if (!g_dev) {
        g_music_ready = 0;
        return -1;
    }
    if (have.format != AUDIO_S16SYS || have.channels != 2) {
        /* the synth writes interleaved 16-bit stereo only */
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
        g_music_ready = 0;
        return -1;
    }
    if (music_init(&g_m, have.freq ? (double)have.freq : 44100.0) != 0) {
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
        g_music_ready = 0;
        return -1;
    }
    g_music_ready = 1;
    SDL_PauseAudioDevice(g_dev, 0);
    return 0;
}

void audio_shutdown(void) {
    if (g_dev) {
        SDL_PauseAudioDevice(g_dev, 1);
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
    }
    g_music_ready = 0;
    free(g_m.echo_l);
    free(g_m.echo_r);
    g_m.echo_l = g_m.echo_r = NULL;
}

int audio_ok(void) { return g_music_ready; }
#endif

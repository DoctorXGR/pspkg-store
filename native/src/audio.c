// Procedural doomerwave soundtrack for pspkg.
//
// Everything here is synthesised from scratch in the audio callback: a slow,
// tape-worn A-minor loop (tape wow/flutter, muffled low-pass, cassette hiss,
// vinyl crackle), a warm detuned pad, sub bass, a soft heartbeat kick and
// brushed snare, a sparse decaying arpeggio and a lonely lead line with a long
// feedback echo. No samples, no external files, nothing copyrighted.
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

#define TWO_PI (2.0 * M_PI)

typedef struct {
    double sr;
    uint64_t frame;
    float* echo_l;
    float* echo_r;
    int echo_len;
    int echo_pos;
    float hiss_lp;
    float snare_lp;
    float prev_noise;
    float lp_l, lp_r;
    float dcx_l, dcy_l, dcx_r, dcy_r;
    uint32_t rng;
    float crackle;
} music_t;

static music_t g_m;
static int g_music_ready;

/* 4-bar loop in A minor: Am -> Fmaj7 -> Cmaj7 -> G (MIDI note numbers). */
static const int CHORD[4][5] = {
    {45, 52, 57, 60, 64}, /* Am   : A2 E3 A3 C4 E4 */
    {41, 48, 53, 57, 60}, /* Fmaj7: F2 C3 F3 A3 C4 */
    {36, 48, 52, 55, 59}, /* Cmaj7: C2 C3 E3 G3 B3 */
    {43, 50, 55, 59, 62}, /* G    : G2 D3 G3 B3 D4 */
};
static const int CHORD_BASS[4] = {33, 29, 36, 31}; /* A1 F1 C2 G1 */

/* Per-chord arpeggio note pools (A-minor pentatonic colours). */
static const int ARP_POOL[4][4] = {
    {57, 64, 69, 72}, /* A3 E4 A4 C5 */
    {53, 60, 65, 69}, /* F3 C4 F4 A4 */
    {55, 64, 67, 71}, /* G3 E4 G4 B4 */
    {55, 62, 67, 71}, /* G3 D4 G4 B4 */
};
/* 8 eighth-note slots per bar; -1 = rest. */
static const int ARP[8] = {0, -1, 2, 1, 3, -1, 1, 2};

/* 8 bars (8 eighth-note slots per bar); 0 = rest. A-minor pentatonic. */
static const int LEAD[64] = {
    76, 0, 0, 0, 74, 0, 72, 0,   /* E5 . . . D5 . C5 . */
    69, 0, 0, 0, 0, 0, 71, 0,   /* A4 . . . . . B4 . */
    72, 0, 0, 71, 0, 69, 0, 0,  /* C5 . . B4 . A4 . . */
    67, 0, 0, 0, 0, 0, 0, 0,    /* G4 . . . . . . . */
    76, 0, 0, 0, 79, 0, 0, 0,   /* E5 . . . G5 . . . */
    76, 0, 0, 74, 0, 72, 0, 0,  /* E5 . . D5 . C5 . . */
    69, 0, 0, 71, 0, 72, 0, 74, /* A4 . . B4 . C5 . D5 */
    71, 0, 0, 0, 0, 0, 0, 0,    /* B4 . . . . . . . */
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

/* Slow tape wobble: ~0.4% pitch drift plus a whisper of flutter. */
static double tape_warp(double t) {
    return t + 0.0040 * sin(TWO_PI * 0.21 * t) + 0.0011 * sin(TWO_PI * 5.1 * t) +
           0.0018 * sin(TWO_PI * 0.037 * t);
}

static int music_init(music_t* m, double sr) {
    memset(m, 0, sizeof *m);
    m->sr = sr > 8000.0 ? sr : 44100.0;
    m->echo_len = (int)(m->sr * 0.46) + 1;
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
    m->dcx_l = m->dcy_l = m->dcx_r = m->dcy_r = 0.0f;
    m->hiss_lp = 0.0f;
    m->snare_lp = 0.0f;
    m->prev_noise = 0.0f;
    m->crackle = 0.0f;
    return 0;
}

static void music_render(music_t* m, int16_t* out, int frames) {
    const double sr = m->sr;
    const double bpm = 56.0;
    const double beat = 60.0 / bpm;
    const double bar = beat * 4.0;
    const double eighth = beat * 0.5;
    const double lp_a = 1.0 - exp(-TWO_PI * 2600.0 / sr);
    const double hiss_a = 1.0 - exp(-TWO_PI * 5200.0 / sr);
    const int echo_len = m->echo_len > 0 ? m->echo_len : 1;

    for (int i = 0; i < frames; i++) {
        double t = (double)m->frame / sr;
        double tw = tape_warp(t);
        double bp = fmod(t, bar) / bar;
        double bar_sec = bp * bar;
        int chord_idx = (int)(fmod(t, bar * 4.0) / bar) & 3;
        if (chord_idx < 0) chord_idx = 0;

        float noise = rng_f(&m->rng);
        float dry = 0.0f; /* arpeggio + lead send into the echo */

        /* --- warm, detuned pad: 5 voices, slow fade per bar --- */
        float pad_l = 0.0f, pad_r = 0.0f;
        {
            double att = bar_sec / 1.1;
            double rel = (bar - bar_sec) / 1.1;
            float cenv = smoothstep(att) * smoothstep(rel);
            for (int v = 0; v < 5; v++) {
                double f = midi_hz(CHORD[chord_idx][v]);
                double lfo = 0.72 + 0.28 * sin(TWO_PI * 0.06 * t + (double)v * 1.7);
                double p1 = TWO_PI * f * 0.995 * tw + (double)v * 0.9;
                double p2 = TWO_PI * f * 1.004 * tw + (double)v * 0.9;
                float s1 = (float)(sin(p1) + 0.32 * sin(2.0 * p1) + 0.10 * sin(3.0 * p1));
                float s2 = (float)(sin(p2) + 0.32 * sin(2.0 * p2) + 0.10 * sin(3.0 * p2));
                float pan = -0.5f + (float)v * 0.25f;
                float a = (float)(0.027 * cenv * lfo);
                pad_l += s1 * a * (0.80f - 0.20f * pan);
                pad_r += s2 * a * (0.80f + 0.20f * pan);
            }
        }

        /* --- sub bass --- */
        float bass = 0.0f;
        {
            double f = midi_hz(CHORD_BASS[chord_idx]);
            double att = bar_sec / 0.30;
            double rel = (bar - bar_sec) / 0.30;
            float cenv = smoothstep(att) * smoothstep(rel);
            double pulse = 0.86 + 0.14 * sin(TWO_PI * 0.5 * t);
            double p = TWO_PI * f * tw;
            bass = (float)((sin(p) + 0.22 * sin(2.0 * p) + 0.06 * sin(3.0 * p)) * 0.105 * cenv * pulse);
        }

        /* --- sparse decaying arpeggio --- */
        double e8f = t / eighth;
        long long e8 = (long long)e8f;
        double in_slot = (e8f - (double)e8) * eighth;
        {
            int abar = (int)((e8 / 8) % 4);
            if (abar < 0) abar = 0;
            int astep = (int)(e8 % 8);
            if (astep < 0) astep = 0;
            int ai = ARP[astep];
            if (ai >= 0) {
                double f = midi_hz(ARP_POOL[abar][ai]);
                double env = exp(-in_slot * 2.8) * (1.0 - exp(-in_slot * 160.0));
                double p = TWO_PI * f * in_slot * 0.996;
                dry += (float)((sin(p) + 0.28 * sin(2.0 * p) + 0.12 * sin(3.0 * p)) * env * 0.065);
            }
        }

        /* --- lonely lead synth --- */
        {
            int lslot = (int)(e8 % 64);
            if (lslot < 0) lslot = 0;
            int ln = LEAD[lslot];
            if (ln > 0) {
                double f = midi_hz(ln);
                double env = (1.0 - exp(-in_slot * 9.0)) * (0.35 + 0.65 * exp(-in_slot * 1.1));
                double vib = 1.0 + 0.0035 * sin(TWO_PI * 4.6 * t);
                double p = TWO_PI * f * in_slot * vib * 0.994;
                double q = TWO_PI * f * in_slot * vib * 1.006 + 0.7;
                dry += (float)((sin(p) + 0.20 * sin(2.0 * p) + 0.5 * sin(q)) * env * 0.048);
            }
        }

        /* --- feedback echo (ping-pong) --- */
        float el = m->echo_l[m->echo_pos];
        float er = m->echo_r[m->echo_pos];
        m->echo_l[m->echo_pos] = dry + 0.46f * er;
        m->echo_r[m->echo_pos] = dry * 0.86f + 0.42f * el;
        if (++m->echo_pos >= echo_len) m->echo_pos = 0;
        float echo_l = el * 0.46f;
        float echo_r = er * 0.50f;

        /* --- muffled doomerwave drums --- */
        float drums = 0.0f;
        {
            double bi_d = bar_sec / beat;
            int bi = (int)bi_d & 3;
            double tb = bar_sec - (double)(int)bi_d * beat;
            if (bi == 0 || bi == 2) {
                /* soft heartbeat kick with a short downward pitch sweep */
                double kenv = exp(-tb * 8.0) * (1.0 - exp(-tb * 300.0));
                double kp = TWO_PI * (46.0 * tb + (46.0 / 16.0) * (1.0 - exp(-tb * 16.0)));
                drums += (float)(sin(kp) * kenv * 0.17);
            } else {
                /* brushed low-passed snare */
                double senv = exp(-tb * 16.0) * (1.0 - exp(-tb * 300.0));
                m->snare_lp += 0.35f * (noise - m->snare_lp);
                drums += m->snare_lp * (float)(senv * 0.055);
            }
            /* quiet off-beat hat ticks */
            if (e8 & 1) {
                double henv = exp(-in_slot * 55.0) * (1.0 - exp(-in_slot * 500.0));
                float hp = noise - m->prev_noise;
                drums += hp * (float)(henv * 0.020);
            }
        }

        /* --- cassette hiss + vinyl crackle --- */
        m->hiss_lp += (float)hiss_a * (noise - m->hiss_lp);
        float hiss = m->hiss_lp * 0.018f;
        m->prev_noise = noise;
        m->crackle *= 0.9965f;
        if ((m->rng & 0xFFFFu) < 9u) {
            m->crackle += ((m->rng >> 16) & 1u) ? 0.050f : -0.050f;
        }

        float l = pad_l + bass + dry + echo_l + drums + hiss + m->crackle * 0.6f;
        float r = pad_r + bass + dry * 0.90f + echo_r + drums + hiss + m->crackle * 0.6f;

        /* muffled tape master low-pass */
        m->lp_l += (float)lp_a * (l - m->lp_l);
        m->lp_r += (float)lp_a * (r - m->lp_r);
        l = m->lp_l;
        r = m->lp_r;

        /* fade in over the first two and a half seconds */
        double fade = t < 2.5 ? t / 2.5 : 1.0;
        l = tanhf(l * (float)fade * 1.05f) * 0.84f;
        r = tanhf(r * (float)fade * 1.05f) * 0.84f;

        /* DC blocker (keeps the tape master centred) */
        {
            float yl = l - m->dcx_l + 0.995f * m->dcy_l;
            float yr = r - m->dcx_r + 0.995f * m->dcy_r;
            m->dcx_l = l; m->dcy_l = yl;
            m->dcx_r = r; m->dcy_r = yr;
            l = yl; r = yr;
        }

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

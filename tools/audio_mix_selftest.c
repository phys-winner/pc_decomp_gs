/* Contract check of the native mixer (app/native/host/audio_mix.h): resampling
 * accuracy, linearity, cursor / loop / one-shot semantics, exact passthrough at
 * the output rate, and the cost of one 10 ms chunk. Run on the device by
 * tools/test_audio_mix.py. */
#include "audio_mix.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define OUT 48000u
#define CHUNK 480u

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); ++failures; } } while (0)

static const double PI = 3.14159265358979323846;

/* 16-bit stereo sine with a whole number of cycles over frames (seamless loop). */
static uint8_t *sine16(uint32_t frames, uint32_t rate, double hz, double amp, double phase_r)
{
    int16_t *p = malloc((size_t)frames * 4);
    for (uint32_t k = 0; k < frames; ++k) {
        double t = 2 * PI * hz * k / rate;
        p[2 * k] = (int16_t)lrint(amp * 32767 * sin(t));
        p[2 * k + 1] = (int16_t)lrint(amp * 32767 * sin(t + phase_r));
    }
    return (uint8_t *)p;
}

static void voice(am_voice *v, const uint8_t *pcm, uint32_t frames, uint32_t rate, int channels, int bits, int looping)
{
    memset(v, 0, sizeof *v);
    v->pcm = pcm;
    v->rate = rate;
    v->channels = (uint16_t)channels;
    v->bits = (uint16_t)bits;
    v->size = frames * (uint32_t)channels * (uint32_t)(bits / 8);
    v->gain_l = v->gain_r = 1.0f;
    v->playing = 1;
    v->looping = (uint8_t)looping;
}

static am_voice *chain(am_voice *v, int n)
{
    for (int i = 0; i < n; ++i) v[i].next = i + 1 < n ? &v[i + 1] : NULL;
    return n ? v : NULL;
}

/* A fresh mixer renders frames output frames in CHUNK-sized calls. */
static float *render(am_voice *list, uint32_t frames)
{
    am_mixer *m = am_create(OUT);
    float *out = calloc((size_t)frames * 2, sizeof(float));
    for (uint32_t f = 0; f < frames; f += CHUNK) am_mix(m, list, out + 2 * f, frames - f < CHUNK ? frames - f : CHUNK);
    am_destroy(m);
    return out;
}

/* SNR (dB) of channel c of out[from, to) against amp * sin(2 pi hz n / OUT + phase). */
static double snr(const float *out, int c, uint32_t from, uint32_t to, double hz, double amp, double phase)
{
    double sig = 0, err = 0;
    for (uint32_t n = from; n < to; ++n) {
        double e = amp * sin(2 * PI * hz * n / OUT + phase), d = out[2 * n + c] - e;
        sig += e * e;
        err += d * d;
    }
    return 10 * log10(sig / (err + 1e-30));
}

static void test_resample(void)
{
    static const uint32_t rates[] = {22050, 32000, 44100};
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t rate = rates[i];
        uint8_t *pcm = sine16(rate, rate, 997, 0.5, 1.0);
        am_voice v;
        voice(&v, pcm, rate, rate, 2, 16, 1);
        v.gain_l = 0.8f;
        v.gain_r = 0.6f;
        uint32_t frames = 3 * OUT;
        float *out = render(chain(&v, 1), frames);
        double amp = 0.5 * 32767.0 / 32768.0;
        double l = snr(out, 0, 200, frames, 997, 0.8 * amp, 0), r = snr(out, 1, 200, frames, 997, 0.6 * amp, 1.0);
        printf("resample %u Hz: SNR L %.1f dB, R %.1f dB\n", rate, l, r);
        CHECK(l > 60 && r > 60, "%u Hz sine SNR %.1f / %.1f dB (want > 60, zero delay)", rate, l, r);
        free(out);
        free(pcm);
    }
}

static void test_8bit_mono(void)
{
    uint32_t rate = 22050;
    uint8_t *pcm = malloc(rate);
    for (uint32_t k = 0; k < rate; ++k) pcm[k] = (uint8_t)(128 + lrint(100 * sin(2 * PI * 997 * k / rate)));
    am_voice v;
    voice(&v, pcm, rate, rate, 1, 8, 1);
    float *out = render(chain(&v, 1), OUT);
    double l = snr(out, 0, 200, OUT, 997, 100.0 / 128.0, 0), r = snr(out, 1, 200, OUT, 997, 100.0 / 128.0, 0);
    printf("8-bit mono 22050 Hz: SNR L %.1f dB, R %.1f dB\n", l, r);
    CHECK(l > 35 && r > 35, "8-bit mono SNR %.1f / %.1f dB (want > 35)", l, r);
    free(out);
    free(pcm);
}

static void test_passthrough(void)
{
    uint32_t frames = 4800;
    int16_t *pcm = malloc(frames * 4);
    srand(7);
    for (uint32_t k = 0; k < 2 * frames; ++k) pcm[k] = (int16_t)(rand() % 65536 - 32768);
    am_voice v;
    voice(&v, (const uint8_t *)pcm, frames, OUT, 2, 16, 0);
    v.gain_r = 0.5f;
    am_mixer *m = am_create(OUT);
    uint32_t total = frames + 960;
    float *out = calloc((size_t)total * 2, sizeof(float));
    int ended_call = -1;
    for (uint32_t f = 0, call = 0; f < total; f += CHUNK, ++call) {
        am_mix(m, chain(&v, 1), out + 2 * f, CHUNK);
        if (v.ended && ended_call < 0) ended_call = (int)call;
    }
    am_destroy(m);
    uint32_t bad = 0;
    for (uint32_t n = 0; n < frames; ++n)
        if (out[2 * n] != pcm[2 * n] / 32768.0f || out[2 * n + 1] != pcm[2 * n + 1] / 32768.0f * 0.5f) ++bad;
    for (uint32_t n = frames; n < total; ++n)
        if (out[2 * n] != 0.0f || out[2 * n + 1] != 0.0f) ++bad;
    CHECK(bad == 0, "48 kHz passthrough: %u frames differ from the exact samples", bad);
    CHECK(ended_call == 9 && !v.playing, "48 kHz one-shot of 4800 frames ended in call %d (want 9), playing %d", ended_call, v.playing);
    free(out);
    free(pcm);
}

static void test_linearity(void)
{
    enum { N = 12 };
    uint8_t *pcm[N];
    am_voice all[N], one;
    uint32_t frames = OUT / 2;
    float *sum = calloc((size_t)frames * 2, sizeof(float));
    for (int i = 0; i < N; ++i) {
        pcm[i] = sine16(44100, 44100, 200 + 97 * i, 0.05, 0.3 * i);
        voice(&all[i], pcm[i], 44100, 44100, 2, 16, 1);
        all[i].gain_l = 0.3f + 0.05f * i;
        all[i].gain_r = 1.0f - 0.04f * i;
        one = all[i];
        one.next = NULL;
        float *alone = render(&one, frames);
        for (uint32_t n = 0; n < 2 * frames; ++n) sum[n] += alone[n];
        free(alone);
    }
    float *mixed = render(chain(all, N), frames);
    double worst = 0;
    for (uint32_t n = 0; n < 2 * frames; ++n) worst = fmax(worst, fabs((double)mixed[n] - sum[n]));
    CHECK(worst < 1e-5, "12-voice mix differs from the sum of solo renders by %g", worst);
    free(mixed);
    free(sum);
    for (int i = 0; i < N; ++i) free(pcm[i]);
}

static void test_silent_voice(void)
{
    uint8_t *a = sine16(44100, 44100, 997, 0.5, 0), *b = sine16(44100, 44100, 3001, 0.9, 0);
    am_voice v[2], solo;
    voice(&v[0], a, 44100, 44100, 2, 16, 1);
    voice(&v[1], b, 44100, 44100, 2, 16, 1);
    v[1].gain_l = v[1].gain_r = 0.0f;
    solo = v[0];
    solo.next = NULL;
    float *x = render(chain(v, 2), OUT), *y = render(&solo, OUT);
    CHECK(!memcmp(x, y, (size_t)OUT * 2 * sizeof(float)), "a zero-gain voice changed the mix");
    CHECK(v[1].pos == v[0].pos, "zero-gain voice cursor %u, audible voice %u", v[1].pos, v[0].pos);
    free(x);
    free(y);
    free(a);
    free(b);
}

static void test_cursors(void)
{
    /* A long one-shot measures consumption; loops share the same bus timeline. */
    uint32_t long_frames = 1000000;
    uint8_t *data = calloc((size_t)long_frames, 4);
    am_voice v[3];
    voice(&v[0], data, long_frames, 44100, 2, 16, 0);
    voice(&v[1], data, 100, 44100, 2, 16, 1);
    voice(&v[2], data, 10000, 44100, 2, 16, 1);
    am_mixer *m = am_create(OUT);
    float out[2 * CHUNK];
    int wraps_small = 0, wraps_big = 0;
    for (uint32_t call = 0; call < OUT / CHUNK; ++call) {
        am_mix(m, chain(v, 3), out, CHUNK);
        wraps_small += v[1].wrapped;
        wraps_big += v[2].wrapped;
    }
    uint32_t consumed = v[0].pos;
    CHECK(consumed + 1 >= 44100 && consumed <= 44100 + 32, "1 s at 44.1 kHz consumed %u frames (want 44100 .. 44132)", consumed);
    CHECK(v[1].pos == consumed % 100, "100-frame loop at %u, want %u", v[1].pos, consumed % 100);
    CHECK(v[2].pos == consumed % 10000, "10000-frame loop at %u, want %u", v[2].pos, consumed % 10000);
    CHECK(wraps_small == OUT / CHUNK, "100-frame loop reported a wrap in %d of %u calls", wraps_small, OUT / CHUNK);
    CHECK(wraps_big == (int)(consumed / 10000), "10000-frame loop wrapped in %d calls, want %u", wraps_big, consumed / 10000);
    /* SetCurrentPosition: the owner's cursor is where reading continues. */
    v[0].pos = 0;
    am_mix(m, chain(v, 1), out, CHUNK);
    CHECK(v[0].pos >= 439 && v[0].pos <= 441 + 32, "after a rewind and one chunk the cursor is %u (want ~441)", v[0].pos);
    am_destroy(m);
    free(data);
}

static void test_one_shot(void)
{
    uint8_t *pcm = sine16(1000, 44100, 441, 0.5, 0);
    am_voice v;
    voice(&v, pcm, 1000, 44100, 2, 16, 0);
    am_mixer *m = am_create(OUT);
    float out[2 * 4 * CHUNK];
    int ended_call = -1;
    for (uint32_t call = 0; call < 4; ++call) {
        am_mix(m, &v, out + 2 * CHUNK * call, CHUNK);
        if (v.ended) {
            CHECK(ended_call < 0, "ended reported again in call %u", call);
            ended_call = (int)call;
        }
    }
    CHECK(ended_call == 2 && !v.playing, "1000-frame one-shot ended in call %d (want 2), playing %d", ended_call, v.playing);
    double s = snr(out, 0, 200, 1050, 441, 0.5 * 32767.0 / 32768.0, 0);
    CHECK(s > 50, "one-shot body SNR %.1f dB (want > 50)", s);
    uint32_t tail = 0;
    for (uint32_t n = 1120; n < 4 * CHUNK; ++n) if (out[2 * n] != 0.0f || out[2 * n + 1] != 0.0f) ++tail;
    CHECK(tail == 0, "%u non-zero frames after the one-shot's end + filter tail", tail);
    /* Replay from the start: the owner rewinds and plays again. */
    v.pos = 0;
    v.playing = 1;
    am_mix(m, &v, out, CHUNK);
    float peak = 0;
    for (uint32_t n = 0; n < CHUNK; ++n) peak = fmaxf(peak, fabsf(out[2 * n]));
    CHECK(peak > 0.3f, "replayed one-shot peak %.3f in its first chunk", peak);
    am_destroy(m);
    free(pcm);
}

static void test_cost(void)
{
    enum { N = 48 };
    uint8_t *pcm[N];
    am_voice v[N];
    for (int i = 0; i < N; ++i) {
        pcm[i] = sine16(44100, 44100, 100 + 31 * i, 0.02, 0);
        voice(&v[i], pcm[i], 44100, 44100, 2, 16, 1);
        v[i].gain_l = 0.5f;
        v[i].gain_r = 0.7f;
    }
    am_mixer *m = am_create(OUT);
    float out[2 * CHUNK];
    double sink = 0;
    for (int warm = 0; warm < 50; ++warm) am_mix(m, chain(v, N), out, CHUNK);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int call = 0; call < 1000; ++call) {
        am_mix(m, chain(v, N), out, CHUNK);
        sink += out[call % (2 * CHUNK)];
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double us = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 1000.0 / 1000.0;
    printf("cost: %.1f us per 10 ms chunk with %d voices at 44.1 kHz (sink %g)\n", us, N, sink);
    CHECK(us < 200.0, "mixing a 10 ms chunk of %d voices took %.1f us (want < 200)", N, us);
    am_destroy(m);
    for (int i = 0; i < N; ++i) free(pcm[i]);
}

int main(void)
{
    test_resample();
    test_8bit_mono();
    test_passthrough();
    test_linearity();
    test_silent_voice();
    test_cursors();
    test_one_shot();
    test_cost();
    printf(failures ? "audio_mix selftest: %d FAILED\n" : "audio_mix selftest: OK\n", failures);
    return failures ? 1 : 0;
}

/* One bus per source rate. Voices of a rate are summed at that rate into a
 * stereo FIFO (each source frame read once); the FIFO is resampled to the
 * output rate with one 32-tap Kaiser-windowed sinc. A bus at the output rate
 * is a direct copy. The phase accumulator is integer, so n * rate / out_rate
 * never drifts. See audio_mix.h. */
#include "audio_mix.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define AM_BUSES 8u
#define RS_TAPS 32u
#define RS_HALF 16u          /* kernel offsets are -(RS_HALF-1) .. +RS_HALF */
#define RS_LEFT 15           /* centre - 15 */
#define RS_RIGHT 16          /* centre + 16 */
#define RS_PHASES 256u
#define RS_CUTOFF 0.92
#define RS_BETA 9.0
#define AM_SEGMENT 2048u

typedef struct am_bus {
    uint32_t rate;
    uint32_t live;
    uint64_t stamp;
    uint64_t center;         /* floor(source position) of the next output frame */
    uint64_t acc;            /* fractional numerator, 0 <= acc < out_rate */
    uint64_t produced;       /* source frames written, absolute */
    uint64_t head;           /* absolute index of fifo frame 0 */
    uint32_t count;
    uint32_t cap;
    float *fifo;             /* interleaved stereo */
} am_bus;

struct am_mixer {
    uint32_t out_rate;
    uint64_t stamp;
    float table[RS_PHASES + 1][RS_TAPS];
    am_bus bus[AM_BUSES];
};

static double bessel_i0(double x)
{
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 64 && term > sum * 1e-12; ++k) {
        double half = x / (2.0 * k);
        term *= half * half;
        sum += term;
    }
    return sum;
}

static void rs_build(am_mixer *m)
{
    const double pi = 3.14159265358979323846;
    for (uint32_t p = 0; p <= RS_PHASES; ++p) {
        double t = (double)p / RS_PHASES, h[RS_TAPS], sum = 0.0;
        for (uint32_t k = 0; k < RS_TAPS; ++k) {
            double x = (double)k - (double)(RS_HALF - 1) - t, u = x / RS_HALF;
            double w = u * u < 1.0 ? bessel_i0(RS_BETA * sqrt(1.0 - u * u)) / bessel_i0(RS_BETA) : 0.0;
            double s = x == 0.0 ? 1.0 : sin(pi * RS_CUTOFF * x) / (pi * RS_CUTOFF * x);
            h[k] = RS_CUTOFF * s * w;
            sum += h[k];
        }
        for (uint32_t k = 0; k < RS_TAPS; ++k) m->table[p][k] = (float)(h[k] / sum);
    }
}

am_mixer *am_create(uint32_t out_rate)
{
    if (!out_rate) return NULL;
    am_mixer *m = (am_mixer *)calloc(1, sizeof *m);
    if (!m) return NULL;
    m->out_rate = out_rate;
    rs_build(m);
    return m;
}

void am_destroy(am_mixer *m)
{
    if (!m) return;
    for (uint32_t i = 0; i < AM_BUSES; ++i) free(m->bus[i].fifo);
    free(m);
}

static uint32_t voice_total(const am_voice *v)
{
    uint32_t bpf = ((uint32_t)v->channels * (uint32_t)v->bits) >> 3;
    return bpf ? v->size / bpf : 0;
}

static int voice_ok(const am_voice *v)
{
    if (!v->playing || !v->pcm || !v->rate) return 0;
    if (v->channels != 1 && v->channels != 2) return 0;
    if (v->bits != 8 && v->bits != 16) return 0;
    return voice_total(v) > 0;
}

/* Add one contiguous run of `run` frames starting at v->pos. No bounds checks.
 * dst and pcm do not alias; restrict lets the 16-bit loops vectorize. */
static void mix_run(float *__restrict dst, const am_voice *v, uint32_t run, float gl, float gr)
{
    if (v->bits == 16 && v->channels == 2) {
        const int16_t *__restrict s = (const int16_t *)v->pcm + (size_t)v->pos * 2;
        float sl = gl * (1.0f / 32768.0f), sr = gr * (1.0f / 32768.0f);
        uint32_t i = 0;
        for (; i + 3 < run; i += 4) {
            dst[2 * i] += (float)s[2 * i] * sl;
            dst[2 * i + 1] += (float)s[2 * i + 1] * sr;
            dst[2 * i + 2] += (float)s[2 * i + 2] * sl;
            dst[2 * i + 3] += (float)s[2 * i + 3] * sr;
            dst[2 * i + 4] += (float)s[2 * i + 4] * sl;
            dst[2 * i + 5] += (float)s[2 * i + 5] * sr;
            dst[2 * i + 6] += (float)s[2 * i + 6] * sl;
            dst[2 * i + 7] += (float)s[2 * i + 7] * sr;
        }
        for (; i < run; ++i) {
            dst[2 * i] += (float)s[2 * i] * sl;
            dst[2 * i + 1] += (float)s[2 * i + 1] * sr;
        }
        return;
    }
    if (v->bits == 16 && v->channels == 1) {
        const int16_t *__restrict s = (const int16_t *)v->pcm + v->pos;
        float sl = gl * (1.0f / 32768.0f), sr = gr * (1.0f / 32768.0f);
        for (uint32_t i = 0; i < run; ++i) {
            float x = (float)s[i];
            dst[2 * i] += x * sl;
            dst[2 * i + 1] += x * sr;
        }
        return;
    }
    if (v->bits == 8 && v->channels == 1) {
        const uint8_t *__restrict s = v->pcm + v->pos;
        float sl = gl * (1.0f / 128.0f), sr = gr * (1.0f / 128.0f);
        for (uint32_t i = 0; i < run; ++i) {
            float x = (float)((int)s[i] - 128);
            dst[2 * i] += x * sl;
            dst[2 * i + 1] += x * sr;
        }
        return;
    }
    const uint8_t *__restrict s = v->pcm + (size_t)v->pos * 2;
    float sl = gl * (1.0f / 128.0f), sr = gr * (1.0f / 128.0f);
    for (uint32_t i = 0; i < run; ++i) {
        dst[2 * i] += (float)((int)s[2 * i] - 128) * sl;
        dst[2 * i + 1] += (float)((int)s[2 * i + 1] - 128) * sr;
    }
}

/* Consume n source frames from v, adding them at dst when dst != NULL and the
 * gain is not zero. dst is interleaved stereo. */
static void voice_consume(am_voice *v, float *dst, uint32_t n)
{
    uint32_t total = voice_total(v);
    int silent = v->gain_l == 0.0f && v->gain_r == 0.0f;
    if (!total) return;
    if (v->pos >= total) {
        if (!v->looping) {
            v->pos = total;
            v->ended = 1;
            v->playing = 0;
            return;
        }
        v->pos %= total;
        v->wrapped = 1;
    }
    while (n) {
        uint32_t run = total - v->pos;
        if (run > n) run = n;
        if (!silent && dst) mix_run(dst, v, run, v->gain_l, v->gain_r);
        if (dst) dst += (size_t)run * 2;
        v->pos += run;
        n -= run;
        if (v->pos == total) {
            if (v->looping) {
                v->pos = 0;
                v->wrapped = 1;
            } else {
                v->ended = 1;
                v->playing = 0;
                return;
            }
        }
    }
}

static void phase_ahead(const am_bus *b, uint32_t out_rate, uint32_t ahead, uint64_t *center, uint64_t *acc)
{
    uint64_t span = b->acc + (uint64_t)ahead * b->rate;
    *center = b->center + span / out_rate;
    *acc = span % out_rate;
}

static void bus_discard(am_bus *b, uint64_t keep)
{
    if (keep <= b->head) return;
    if (keep >= b->produced) {
        b->head = b->produced;
        b->count = 0;
        return;
    }
    uint32_t drop = (uint32_t)(keep - b->head);
    memmove(b->fifo, b->fifo + (size_t)drop * 2, (size_t)(b->count - drop) * 2 * sizeof(float));
    b->head = keep;
    b->count -= drop;
}

static int bus_extend(am_bus *b, uint64_t end)
{
    if (end <= b->produced) return 1;
    uint64_t need = end - b->head;
    if (need > 0x1000000u) return 0;
    if (need > b->cap) {
        uint32_t cap = b->cap ? b->cap : 256u;
        while (cap < need) {
            if (cap > 0x08000000u) return 0;
            cap *= 2u;
        }
        float *p = (float *)realloc(b->fifo, (size_t)cap * 2 * sizeof(float));
        if (!p) return 0;
        b->fifo = p;
        b->cap = cap;
    }
    uint32_t extra = (uint32_t)(end - b->produced);
    memset(b->fifo + (size_t)b->count * 2, 0, (size_t)extra * 2 * sizeof(float));
    b->count += extra;
    b->produced = end;
    return 1;
}

static am_bus *bus_for(am_mixer *m, uint32_t rate)
{
    am_bus *free_slot = NULL, *oldest = NULL;
    for (uint32_t i = 0; i < AM_BUSES; ++i) {
        am_bus *b = &m->bus[i];
        if (b->live && b->rate == rate) {
            b->stamp = ++m->stamp;
            return b;
        }
        if (!b->live) {
            if (!free_slot) free_slot = b;
        } else if (!oldest || b->stamp < oldest->stamp) {
            oldest = b;
        }
    }
    am_bus *b = free_slot ? free_slot : oldest;
    if (!b) return NULL;
    b->live = 1;
    b->rate = rate;
    b->stamp = ++m->stamp;
    b->center = 0;
    b->acc = 0;
    b->produced = 0;
    b->head = 0;
    b->count = 0;
    return b;
}

static void bus_render(am_mixer *m, am_bus *b, am_voice *list, float *out, uint32_t frames)
{
    uint64_t first = b->center, last, ignored;
    phase_ahead(b, m->out_rate, frames - 1, &last, &ignored);
    (void)ignored;
    uint64_t keep = first > (uint64_t)RS_LEFT ? first - (uint64_t)RS_LEFT : 0;
    uint64_t need = last + (uint64_t)RS_RIGHT + 1;
    bus_discard(b, keep);
    uint64_t begin = b->produced;
    if (need > begin) {
        if (!bus_extend(b, need)) {
            uint64_t span = b->acc + (uint64_t)frames * b->rate;
            b->center += span / m->out_rate;
            b->acc = span % m->out_rate;
            return;
        }
        float *dst = b->fifo + (size_t)(begin - b->head) * 2;
        uint32_t n = (uint32_t)(need - begin);
        for (am_voice *v = list; v; v = v->next)
            if (v->rate == b->rate && voice_ok(v)) voice_consume(v, dst, n);
    }
    /* rate = whole * out_rate + rem, so each output frame advances the source
     * cursor with an add and at most one carry. No per-frame division. */
    uint32_t out_rate = m->out_rate;
    uint32_t whole = b->rate / out_rate;
    uint32_t rem = b->rate - whole * out_rate;
    uint64_t center = b->center;
    uint64_t acc = b->acc;
    double pscale = (double)RS_PHASES / (double)out_rate;
    for (uint32_t i = 0; i < frames; ++i) {
        float position = (float)((double)acc * pscale);
        uint32_t phase = (uint32_t)position;
        if (phase >= RS_PHASES) phase = RS_PHASES - 1;
        float a = position - (float)phase;
        const float *h0 = m->table[phase], *h1 = m->table[phase + 1];
        float sl = 0.0f, sr = 0.0f;
        int64_t left = (int64_t)center - RS_LEFT;
        if (left >= (int64_t)b->head && center + RS_RIGHT < b->produced) {
            const float *s = b->fifo + (size_t)((uint64_t)left - b->head) * 2;
            for (uint32_t k = 0; k < RS_TAPS; ++k) {
                float h = h0[k] + a * (h1[k] - h0[k]);
                sl += h * s[2 * k];
                sr += h * s[2 * k + 1];
            }
        } else {
            for (uint32_t k = 0; k < RS_TAPS; ++k) {
                int64_t idx = (int64_t)center + (int32_t)k - RS_LEFT;
                float h = h0[k] + a * (h1[k] - h0[k]);
                if (idx < 0) continue;
                uint64_t u = (uint64_t)idx;
                if (u < b->head || u >= b->produced) continue;
                const float *s = b->fifo + (size_t)(u - b->head) * 2;
                sl += h * s[0];
                sr += h * s[1];
            }
        }
        out[2 * i] += sl;
        out[2 * i + 1] += sr;
        center += whole;
        acc += rem;
        if (acc >= out_rate) {
            acc -= out_rate;
            center += 1;
        }
    }
    b->center = center;
    b->acc = acc;
}

static void mix_segment(am_mixer *m, am_voice *list, float *out, uint32_t frames)
{
    for (am_voice *v = list; v; v = v->next) {
        if (!voice_ok(v)) continue;
        if (v->rate == m->out_rate) voice_consume(v, out, frames);
        else bus_for(m, v->rate);
    }
    for (uint32_t i = 0; i < AM_BUSES; ++i)
        if (m->bus[i].live) bus_render(m, &m->bus[i], list, out, frames);
}

void am_mix(am_mixer *m, am_voice *list, float *out, uint32_t frames)
{
    if (out && frames) memset(out, 0, sizeof(float) * 2u * frames);
    for (am_voice *v = list; v; v = v->next) {
        v->wrapped = 0;
        v->ended = 0;
    }
    if (!m || !m->out_rate || !out || !frames) return;
    uint32_t done = 0;
    while (done < frames) {
        uint32_t n = frames - done;
        if (n > AM_SEGMENT) n = AM_SEGMENT;
        mix_segment(m, list, out + (size_t)done * 2, n);
        done += n;
    }
}

/* Native software mixer: voices are plain PCM cursors, summed per source-rate
 * bus at their own rate; each bus is resampled once to the output rate with
 * the 32-tap Kaiser-windowed sinc (cost independent of the voice count).
 * Contract checked by tools/audio_mix_selftest.c (tools/test_audio_mix.py). */
#ifndef AUDIO_MIX_H
#define AUDIO_MIX_H

#include <stdint.h>

typedef struct am_voice {
    struct am_voice *next;      /* owner's list, walked by am_mix */
    const uint8_t *pcm;         /* interleaved little-endian PCM; may be refilled behind pos */
    uint32_t size;              /* bytes; total frames = size / (channels * bits / 8) */
    uint32_t rate;              /* source frames per second */
    uint16_t channels;          /* 1 or 2 (mono feeds both sides) */
    uint16_t bits;              /* 16 (signed, value s / 32768.0f) or 8 (unsigned, (u - 128) / 128.0f) */
    float gain_l, gain_r;       /* linear; the sample value is multiplied by the gain */
    uint8_t playing;            /* owner sets; the engine clears it when a one-shot voice ends */
    uint8_t looping;            /* wrap to frame 0 at the end instead of ending */
    uint8_t wrapped;            /* engine: a looping voice wrapped during the last am_mix call */
    uint8_t ended;              /* engine: a one-shot voice reached its end during the last am_mix call */
    uint32_t pos;               /* next source frame to read; the owner may rewrite it at any time */
    uint32_t reserved[4];       /* engine-private, zero when the owner creates the voice */
} am_voice;

typedef struct am_mixer am_mixer;

am_mixer *am_create(uint32_t out_rate);
void am_destroy(am_mixer *m);

/* Overwrite out[0 .. 2 * frames) with the interleaved stereo float mix of every
 * playing voice in list (1.0 = full scale; no clipping). Voices with an
 * unsupported format, rate 0 or no whole frame are skipped. Each source frame
 * is read once, at most 32 frames ahead of the output position. A voice whose
 * rate equals out_rate is copied without filtering (exact). For other rates,
 * output frame n of a voice playing since the mixer's first call is the
 * band-limited source at frame position n * rate / out_rate (no added delay).
 * A one-shot voice ends (ended = 1, playing = 0, pos = total frames) in the
 * call in which its cursor reaches its frame count; a looping voice wraps pos
 * to 0 there instead (wrapped = 1). wrapped/ended are reset for every listed
 * voice at the start of each call. */
void am_mix(am_mixer *m, am_voice *list, float *out, uint32_t frames);

#endif

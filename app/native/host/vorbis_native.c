/* stb_vorbis behind vorbis_native.h. Included here so the host glob of
 * app/native/host C files does not compile the vendored file a second time. */
#include "vorbis_native.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#include "../third_party/stb_vorbis/stb_vorbis.c"
#pragma clang diagnostic pop

/* stb leaves a few one-letter macros defined. */
#undef L
#undef C
#undef R
#undef TRUE
#undef FALSE
#undef CHECK

struct vn_file {
    stb_vorbis *dec;
    uint8_t *data;
    int channels;
    int rate;
    int64_t pcm_total;
    int64_t position; /* seek target plus frames returned since that seek */
};

static vn_file *open_fail(uint8_t *data, stb_vorbis *dec, int *error, int code)
{
    if (dec) stb_vorbis_close(dec);
    free(data);
    if (error) *error = code;
    return NULL;
}

vn_file *vn_open(uint8_t *data, size_t size, int *error)
{
    if (!data || size == 0 || size > (size_t)INT_MAX)
        return open_fail(data, NULL, error, VN_EINVAL);
    int stb_error = 0;
    stb_vorbis *dec = stb_vorbis_open_memory(data, (int)size, &stb_error, NULL);
    if (!dec)
        return open_fail(data, NULL, error, stb_error ? -stb_error : VN_EINVAL);
    stb_vorbis_info info = stb_vorbis_get_info(dec);
    /* The 32-bit length walks the last page and only restores the cursor, so
     * resync to frame 0 before any sample is returned. */
    unsigned total = stb_vorbis_stream_length_in_samples(dec);
    (void)stb_vorbis_get_error(dec);
    if (info.channels < 1 || info.channels > STB_VORBIS_MAX_CHANNELS || info.sample_rate <= 0 ||
        !stb_vorbis_seek_start(dec))
        return open_fail(data, dec, error, VN_EINVAL);
    vn_file *file = calloc(1, sizeof *file);
    if (!file) return open_fail(data, dec, error, VN_EINVAL);
    file->dec = dec;
    file->data = data;
    file->channels = info.channels;
    file->rate = (int)info.sample_rate;
    file->pcm_total = (int64_t)total;
    file->position = 0;
    if (error) *error = 0;
    return file;
}

int vn_channels(const vn_file *f) { return f ? f->channels : 0; }
int vn_rate(const vn_file *f) { return f ? f->rate : 0; }
int64_t vn_pcm_total(const vn_file *f) { return f ? f->pcm_total : 0; }

double vn_time_tell(const vn_file *f)
{
    if (!f || f->rate <= 0) return 0.0;
    return (double)f->position / (double)f->rate;
}

int vn_read(vn_file *f, int16_t *dst, int bytes)
{
    if (!f || !dst || bytes <= 0 || f->channels < 1) return 0;
    int block = f->channels * 2;
    if (bytes < block) return 0;
    int64_t remain = f->pcm_total - f->position;
    if (remain <= 0) return 0;
    int frames = bytes / block;
    if ((int64_t)frames > remain) frames = (int)remain;
    int got = stb_vorbis_get_samples_short_interleaved(f->dec, f->channels, dst, frames * f->channels);
    if (got < 0) got = 0;
    if (got > frames) got = frames;
    f->position += got;
    return got * block;
}

/* stb_vorbis_seek missed. Pump from the start and drop frames until `target`. */
static int discard_to(vn_file *f, int64_t target)
{
    if (!stb_vorbis_seek_start(f->dec)) return 0;
    int16_t scratch[2048];
    int cap = (int)(sizeof scratch / sizeof scratch[0]) / f->channels;
    int64_t left = target;
    while (left > 0) {
        int frames = left > cap ? cap : (int)left;
        int got = stb_vorbis_get_samples_short_interleaved(f->dec, f->channels, scratch, frames * f->channels);
        if (got <= 0) return 0;
        if (got > frames) got = frames;
        left -= got;
    }
    return 1;
}

int vn_time_seek(vn_file *f, double seconds)
{
    if (!f || !(seconds >= 0.0) || seconds > 1.0e12 || f->rate <= 0 || f->pcm_total <= 0)
        return VN_EINVAL;
    /* Not less than the stream length, and not a frame at or past pcm_total.
     * Truncating seconds * rate can land one frame under the length, so both
     * checks are required. */
    double limit = (double)f->pcm_total / (double)f->rate;
    if (!(seconds < limit)) return VN_EINVAL;
    int64_t target = (int64_t)(seconds * (double)f->rate);
    if (target < 0 || target >= f->pcm_total) return VN_EINVAL;
    int sought = 0;
    if (target <= (int64_t)UINT_MAX)
        sought = stb_vorbis_seek(f->dec, (unsigned)target);
    if (!sought && !discard_to(f, target)) return VN_EINVAL;
    f->position = target;
    return 0;
}

void vn_close(vn_file *f)
{
    if (!f) return;
    if (f->dec) stb_vorbis_close(f->dec);
    free(f->data);
    free(f);
}

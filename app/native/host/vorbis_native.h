/* Native Ogg Vorbis decoder (stb_vorbis) behind the game's libvorbisfile entry
 * points: ov_open_callbacks 0x5D21E0, ov_info 0x5D4000, ov_read 0x5D4040,
 * ov_time_seek 0x5D3E10, ov_time_tell 0x5D3F10, ov_clear 0x5D20E0.
 *
 * This header is the contract between the host hooks (grief_vorbis.c) and
 * the decoder core (vorbis_native.c); tools/vorbis_native_selftest.c tests
 * the core against libvorbis output. The core does not touch guest memory.
 *
 * One vn_file is used by one thread at a time; different files may be
 * decoded on different threads at once (BGM stream thread, voice loader). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define VN_EINVAL (-131)   /* libvorbisfile OV_EINVAL */

typedef struct vn_file vn_file;

/* Open a complete Ogg Vorbis file held in memory. The decoder takes
 * ownership of `data` (malloc'ed); it is freed by vn_close, or before
 * returning NULL when the open fails. On failure *error (if not NULL) gets a
 * negative value. */
vn_file *vn_open(uint8_t *data, size_t size, int *error);

int vn_channels(const vn_file *f);      /* 1 or 2 */
int vn_rate(const vn_file *f);          /* Hz */
int64_t vn_pcm_total(const vn_file *f); /* frames in the stream (libvorbisfile ov_pcm_total) */

/* ov_read(vf, dst, bytes, 0, 2, 1, &bitstream): interleaved signed 16-bit
 * little-endian PCM in the file's channel count. Returns the number of bytes
 * written: a whole number of frames, at most `bytes`, and greater than 0
 * while frames remain and `bytes` holds at least one frame; 0 at the end of
 * the stream. A short count before the end is allowed. */
int vn_read(vn_file *f, int16_t *dst, int bytes);

/* ov_time_seek: the next frame read is (int64_t)(seconds * rate), sample
 * exact. Returns 0, or VN_EINVAL with the position unchanged when seconds is
 * negative or not less than the stream length in seconds. */
int vn_time_seek(vn_file *f, double seconds);

/* ov_time_tell: (frames already returned since the last seek, plus the seek
 * target) / rate. */
double vn_time_tell(const vn_file *f);

void vn_close(vn_file *f);

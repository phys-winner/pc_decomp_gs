#ifndef GRIEF_AAUDIO_COMPAT_H
#define GRIEF_AAUDIO_COMPAT_H
#include <jni.h>
#include <stdint.h>

void *aaudio_compat_open(JavaVM *vm);
void aaudio_compat_close(void *stream);
int32_t aaudio_compat_write(void *stream, const int16_t *frames, int32_t count);
int32_t aaudio_compat_capacity(void *stream);
int32_t aaudio_compat_burst(void *stream);
uint32_t aaudio_compat_available(void *stream);
int64_t aaudio_compat_frames_written(void *stream);
int32_t aaudio_compat_xrun_count(void *stream);
int aaudio_compat_timestamp(void *stream, int64_t *frame_position, int64_t *time_ns);
/* out: share, perf, rate, format, channels, burst, size, capacity. */
int aaudio_compat_describe(void *stream, int32_t out[8]);

#endif

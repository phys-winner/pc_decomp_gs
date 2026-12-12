#ifndef GRIEF_AUDIO_LATENCY_H
#define GRIEF_AUDIO_LATENCY_H
#include <stdint.h>

/* Log-gated play -> mix -> AAudio presentation probes.
 * Off unless VOID_AUDIO_LATENCY=1. The ops table is a strong definition in
 * audio_latency.c; grief_audio.c keeps a weak zero table so host selftests that
 * include grief_audio.c do not need this TU. */
typedef struct audio_lat_ops {
    void (*arm)(uint32_t *id, int primary, int was_playing, int looping, uint32_t size);
    void (*queue)(uint32_t id);
    void (*begin)(uint32_t frames);
    void (*abort)(void);
    void (*commit)(int64_t stream_frame, uint32_t written, int ts_ok,
                   int64_t frame_pos, int64_t time_ns, int32_t rate, int32_t xrun);
    void (*info)(int32_t share, int32_t perf, int32_t rate, int32_t format, int32_t channels,
                 int32_t burst, int32_t size, int32_t cap);
} audio_lat_ops;

extern audio_lat_ops grief_audio_lat;
audio_lat_ops *grief_audio_lat_ops(void);

/* Menu probes buffer audio-thread results; only drain logs, on the menu thread. */
void menu_lat_touch(int action, int64_t event_ms);
void menu_lat_accept(void);
void menu_lat_guest(int kind);
void menu_lat_se(int id);
void menu_lat_se_end(void);
void menu_lat_drain(void);
void menu_lat_write_done(void);

#endif

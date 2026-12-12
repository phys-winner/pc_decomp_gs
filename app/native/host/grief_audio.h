#ifndef GRIEF_AUDIO_H
#define GRIEF_AUDIO_H
#include <stdint.h>

/* Guest-visible sound objects are poison cells. Hooked sites call the
 * functions below with a guest handle; they do not enter a COM vtable. */
uint32_t grief_audio_trap_total(void);
/* Mixer wake size in frames. The default is 5 ms. The output opens with a
 * shorter burst on a low-latency stream and calls this so a wake cannot
 * be longer than half the device buffer. */
void grief_audio_set_output_quantum(int frames);
uint32_t grief_audio_query(uint32_t guest, uint32_t riid, uint32_t out);
uint32_t grief_audio_addref(uint32_t guest);
uint32_t grief_audio_release(uint32_t guest);
uint32_t grief_audio_create_buffer(uint32_t desc, uint32_t out);
int grief_audio_live_buffers(void);
/* Test-only: free tombstone guest headers after a release cycle. The game
 * keeps those headers so a later vtable load still sees the poison table. */
void grief_audio_test_reclaim(void);

#endif

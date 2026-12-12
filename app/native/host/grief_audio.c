/* Native sound engine. Guest objects are 8-byte poison cells (vtable + slot).
 * Hooked sites call the grief_audio_* / audio_m_* functions directly. A vcall
 * the lifter missed enters audio_trap, which logs and counts. */
#define _GNU_SOURCE
#include "grief_audio.h"
#include "audio_mix.h"
#include "audio_latency.h"
#include "host.h"
#include <errno.h>
#include <math.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define DS_OK 0u
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_INVALIDCALL 0x88780032u
#define DSERR_UNSUPPORTED 0x80004001u
#define E_NOINTERFACE_ 0x80004002u
#define E_OUTOFMEMORY_ 0x8007000Eu

#define DSBCAPS_PRIMARYBUFFER 0x1u
#define DSBCAPS_CTRL3D 0x10u
#define DSBSTATUS_PLAYING 0x1u
#define DSBSTATUS_LOOPING 0x4u
#define DSBPLAY_LOOPING 0x1u

#define MIX_RATE 48000
/* 5 ms wake unless the device buffer is shorter. The play->mix probe waits
 * for the next mixer chunk. */
#define MIX_PERIOD_MS 5
#define MIX_CHUNK (MIX_RATE * MIX_PERIOD_MS / 1000)
#define MIX_CATCHUP 8
static int mix_quantum = MIX_CHUNK;

static int current_quantum(void)
{
    int q = __atomic_load_n(&mix_quantum, __ATOMIC_RELAXED);
    if (q < 48 || q > MIX_CHUNK) return MIX_CHUNK;
    return q;
}

static long quantum_period_ns(int q)
{
    return (long)((int64_t)q * 1000000000LL / MIX_RATE);
}

void grief_audio_set_output_quantum(int frames)
{
    if (frames < 48) frames = 48;
    if (frames > MIX_CHUNK) frames = MIX_CHUNK;
    int prev = __atomic_exchange_n(&mix_quantum, frames, __ATOMIC_RELAXED);
    if (prev != frames)
        void_log("[audio] mix quantum %d frames (%.2f ms)", frames, frames * 1000.0 / MIX_RATE);
}

#define AK_DEVICE 0
#define AK_BUFFER 1
#define AK_3D 2
#define AK_LISTENER 3
#define AK_NOTIFY 4
#define AK_COUNT 5
#define MAX_SLOTS 8192

static const uint8_t IID_IUnknown[16] = {0,0,0,0,0,0,0,0,0xC0,0,0,0,0,0,0,0x46};
static const uint8_t IID_IDirectSound8[16] = {0x93,0x7E,0x0A,0xC5,0x95,0xF3,0x34,0x48,0x9E,0xF6,0x7F,0xA9,0x9D,0xE5,0x09,0x66};
static const uint8_t IID_IDirectSound[16] = {0x83,0xFA,0x9A,0x27,0x81,0x49,0xCE,0x11,0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
static const uint8_t IID_IDirectSoundBuffer[16] = {0x85,0xFA,0x9A,0x27,0x81,0x49,0xCE,0x11,0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
static const uint8_t IID_IDirectSoundBuffer8[16] = {0x49,0xA4,0x25,0x68,0x24,0x75,0x82,0x4D,0x92,0x0F,0x50,0xE3,0x6A,0xB3,0xAB,0x1E};
static const uint8_t IID_IDirectSound3DBuffer[16] = {0x86,0xFA,0x9A,0x27,0x81,0x49,0xCE,0x11,0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
static const uint8_t IID_IDirectSound3DListener[16] = {0x84,0xFA,0x9A,0x27,0x81,0x49,0xCE,0x11,0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
static const uint8_t IID_IDirectSoundNotify[16] = {0x83,0x07,0x21,0xB0,0xCD,0x89,0xD0,0x11,0xAF,0x08,0x00,0xA0,0xC9,0x25,0xCD,0x16};

typedef struct audio_slot audio_slot;
typedef struct dsbuf dsbuf_t;

struct dsbuf {
    uint32_t guest;
    audio_slot *slot;
    audio_slot *facet_3d;
    audio_slot *facet_notify;
    int primary;
    uint32_t flags;
    uint32_t data, size;
    uint32_t channels, rate, bits, block;
    uint32_t frequency;
    int32_t volume, pan;
    uint32_t play_pos;
    int playing, looping;
    uint32_t notify_count;
    uint32_t notify_offset[64], notify_event[64];
    uint32_t locks, last_status;
    uint32_t lat_id;
    uint32_t unlocks, live_unlocks, wrap_unlocks, unchanged_wraps, wrap_seen;
    uint64_t lock_ns, max_refill_ns;
    float pos[3], min_distance, max_distance;
    uint32_t mode3d;
    dsbuf_t *next;
    am_voice voice;
};

struct audio_slot {
    int kind;
    int refs;
    uint32_t guest;
    dsbuf_t *buf;
    audio_slot *owner;
};

static am_mixer *mixer;
static pthread_mutex_t mix_lock = PTHREAD_MUTEX_INITIALIZER;
static dsbuf_t *buffers;
static float listener_pos[3], listener_front[3] = {0, 0, 1}, listener_top[3] = {0, 1, 0};
static float rolloff = 1.0f, distance_factor = 1.0f;
static pthread_t mixer_thread;
static int mixer_running;
static int master_volume = 100;
static int dstrace;
static audio_slot slots[MAX_SLOTS];
static uint32_t poison_vt[AK_COUNT];
static uint32_t trap_total;

#define DUMP_FRAMES (MIX_RATE * 180u)
static FILE *dump;
static uint32_t dump_frames;

void void_dsound_master_volume(int value)
{
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    __atomic_store_n(&master_volume, value, __ATOMIC_RELEASE);
}

int void_dsound_master_volume_get(void)
{
    return __atomic_load_n(&master_volume, __ATOMIC_ACQUIRE);
}

static void dump_header(FILE *f, uint32_t frames)
{
    uint32_t data = frames * 4u;
    uint8_t h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
                      0,0,0,0, 0,0,0,0, 4,0, 16,0, 'd','a','t','a', 0,0,0,0 };
    uint32_t riff = 36u + data, rate = MIX_RATE, bytes = MIX_RATE * 4u;
    memcpy(h + 4, &riff, 4); memcpy(h + 24, &rate, 4); memcpy(h + 28, &bytes, 4); memcpy(h + 40, &data, 4);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
}

static void dump_open(void)
{
    static int tried;
    char path[1200];
    if (tried) return;
    tried = 1;
    snprintf(path, sizeof path, "%s/audio_dump", void_data_dir());
    FILE *flag = fopen(path, "r");
    if (!flag) return;
    fclose(flag);
    snprintf(path, sizeof path, "%s/audio_dump.wav", void_data_dir());
    FILE *f = fopen(path, "wb");
    if (f) dump_header(f, 0);
    void_log("[audio] dumping the mix to %s: %s", path, f ? "on" : "failed");
    pthread_mutex_lock(&mix_lock);
    dump_frames = 0;
    dump = f;
    pthread_mutex_unlock(&mix_lock);
}

static void dump_write(const int16_t *pcm, uint32_t frames)
{
    if (dump_frames + frames > DUMP_FRAMES) frames = DUMP_FRAMES - dump_frames;
    fwrite(pcm, 4, frames, dump);
    dump_frames += frames;
    if (dump_frames >= DUMP_FRAMES) {
        dump_header(dump, dump_frames);
        fclose(dump);
        dump = NULL;
        void_log("[audio] mix dump finished: %u frames", dump_frames);
    }
}

#define DSTRACE(...) do { if (dstrace) void_log("[audio] " __VA_ARGS__); } while (0)

__attribute__((weak)) uint32_t void_audio_output(const int16_t *frames, uint32_t count)
{
    (void)frames; (void)count; return 0;
}

audio_lat_ops grief_audio_lat __attribute__((weak));

__attribute__((weak)) uint32_t void_gsr_caller(const void *pc)
{
    (void)pc;
    uint32_t stacked = MEM32(g_esp);
    return stacked ? stacked : 0xDEAD0000u;
}

static void signal_event(uint32_t handle)
{
    void_object *o = void_handle_get(handle, VOID_OBJ_EVENT);
    if (o) void_object_signal(o);
}

static void notify_passed(dsbuf_t *b, uint32_t from, uint32_t to, int wrapped)
{
    for (uint32_t i = 0; i < b->notify_count; ++i) {
        uint32_t off = b->notify_offset[i];
        if (off == 0xFFFFFFFFu) continue;
        int hit = wrapped ? (off >= from || off < to) : (off >= from && off < to);
        if (hit) signal_event(b->notify_event[i]);
    }
}

static void mix_chunk(float *mix, uint32_t frames)
{
    if (!mixer) mixer = am_create(MIX_RATE);
    am_voice *head = NULL, **tail = &head;
    for (dsbuf_t *b = buffers; b; b = b->next) {
        if (b->primary || !b->playing || !b->size || !b->block) continue;
        uint32_t total = b->size / b->block;
        if (!total) continue;
        float vol = b->volume <= -10000 ? 0.0f : powf(10.0f, (float)b->volume / 2000.0f);
        float pan = (float)b->pan / 10000.0f;
        float gl = vol * (pan > 0 ? powf(10.0f, -pan * 5.0f) : 1.0f);
        float gr = vol * (pan < 0 ? powf(10.0f, pan * 5.0f) : 1.0f);
        if (b->flags & DSBCAPS_CTRL3D && b->mode3d != 2) {
            float d[3];
            float dist = 0.0f;
            for (int k = 0; k < 3; ++k) {
                d[k] = b->mode3d == 1 ? b->pos[k] : (b->pos[k] - listener_pos[k]);
                dist += d[k] * d[k];
            }
            dist = sqrtf(dist) * distance_factor;
            float atten = 1.0f;
            if (dist > b->min_distance && b->min_distance > 0.0f) {
                float dd = dist > b->max_distance ? b->max_distance : dist;
                atten = b->min_distance / (b->min_distance + rolloff * (dd - b->min_distance));
            }
            float right[3] = {
                listener_top[1] * listener_front[2] - listener_top[2] * listener_front[1],
                listener_top[2] * listener_front[0] - listener_top[0] * listener_front[2],
                listener_top[0] * listener_front[1] - listener_top[1] * listener_front[0] };
            float side = 0.0f;
            if (dist > 0.0001f) side = (d[0] * right[0] + d[1] * right[1] + d[2] * right[2]) / (dist / distance_factor);
            gl *= atten * (side > 0 ? 1.0f - 0.5f * side : 1.0f);
            gr *= atten * (side < 0 ? 1.0f + 0.5f * side : 1.0f);
        }
        am_voice *v = &b->voice;
        v->pcm = (const uint8_t *)GPTR(b->data);
        v->size = b->size;
        v->rate = b->frequency;
        v->channels = (uint16_t)b->channels;
        v->bits = (uint16_t)b->bits;
        v->gain_l = gl;
        v->gain_r = gr;
        v->playing = 1;
        v->looping = (uint8_t)(b->looping ? 1 : 0);
        v->pos = b->play_pos / b->block;
        if (b->lat_id && grief_audio_lat.queue) {
            grief_audio_lat.queue(b->lat_id);
            b->lat_id = 0;
        }
        *tail = v;
        tail = &v->next;
    }
    *tail = NULL;
    if (mixer) am_mix(mixer, head, mix, frames);
    else memset(mix, 0, sizeof(float) * 2 * frames);
    for (am_voice *v = head; v; v = v->next) {
        dsbuf_t *b = (dsbuf_t *)((char *)v - offsetof(dsbuf_t, voice));
        uint32_t start = b->play_pos;
        int wrapped = v->wrapped;
        if (dstrace && wrapped && b->live_unlocks) {
            if (b->wrap_seen && b->wrap_unlocks == b->unlocks) ++b->unchanged_wraps;
            b->wrap_unlocks = b->unlocks;
            b->wrap_seen = 1;
        }
        if (v->ended) {
            DSTRACE("buffer %08X reached its end (%u bytes)", b->guest, b->size);
            b->playing = 0;
            b->play_pos = 0;
            for (uint32_t k = 0; k < b->notify_count; ++k)
                if (b->notify_offset[k] == 0xFFFFFFFFu) signal_event(b->notify_event[k]);
        } else {
            b->play_pos = v->pos * b->block;
        }
        notify_passed(b, start, v->ended ? b->size : b->play_pos, wrapped);
    }
}

static void mixer_priority(void)
{
    int nice = getpriority(PRIO_PROCESS, 0);
    if (nice > -16 && setpriority(PRIO_PROCESS, 0, -16) && nice > -10) setpriority(PRIO_PROCESS, 0, -10);
}

static void mixer_cores(void)
{
    cpu_set_t all;
    CPU_ZERO(&all);
    long cores = sysconf(_SC_NPROCESSORS_CONF);
    for (long i = 0; i < cores && i < CPU_SETSIZE; ++i) CPU_SET(i, &all);
    if (cores > 0) sched_setaffinity(0, sizeof all, &all);
}

static void *mixer_main(void *arg)
{
    (void)arg;
    float mix[2 * MIX_CHUNK];
    int16_t out[2 * MIX_CHUNK];
    struct timespec next;
    uint32_t ticks = 0, wakes = 0;
    mixer_cores();
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (mixer_running) {
        if (wakes++ % 100 == 0) mixer_priority();
        int q = current_quantum();
        long period = quantum_period_ns(q);
        next.tv_nsec += period;
        if (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {}
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t late = ((int64_t)now.tv_sec - (int64_t)next.tv_sec) * 1000000000LL + now.tv_nsec - next.tv_nsec;
        if (late >= period)
            next = now;
        uint32_t wanted = (uint32_t)q;
        for (unsigned chunk = 0; chunk <= MIX_CATCHUP && wanted >= (uint32_t)q && mixer_running; ++chunk) {
            q = current_quantum();
            pthread_mutex_lock(&mix_lock);
            mix_chunk(mix, (uint32_t)q);
            if (dstrace && ++ticks % 500 == 0)
                for (dsbuf_t *b = buffers; b; b = b->next)
                    if (b->playing) DSTRACE("tick %u: buffer %08X at %u of %u, %u Hz x %u bytes, ring %.3f s, unlocks %u live %u unchanged-laps %u max-refill %.1f ms",
                        ticks, b->guest, b->play_pos, b->size, b->frequency, b->block,
                        b->frequency && b->block ? b->size / ((double)b->frequency * b->block) : 0.0,
                        b->unlocks, b->live_unlocks, b->unchanged_wraps, (double)b->max_refill_ns / 1000000.0);
            pthread_mutex_unlock(&mix_lock);
            for (int i = 0; i < 2 * q; ++i) {
                float v = mix[i] * 32767.0f * __atomic_load_n(&master_volume, __ATOMIC_ACQUIRE) / 100.0f;
                out[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)v);
            }
            if (dump) dump_write(out, (uint32_t)q);
            if (grief_audio_lat.begin) grief_audio_lat.begin((uint32_t)q);
            wanted = void_audio_output(out, (uint32_t)q);
            int q2 = current_quantum();
            if (q2 != q) {
                /* The output just learned a shorter device buffer. Pace the
                 * next wake to that quantum so the buffer cannot drain dry. */
                clock_gettime(CLOCK_MONOTONIC, &next);
                long p2 = quantum_period_ns(q2);
                next.tv_nsec += p2;
                if (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
                break;
            }
        }
    }
    return NULL;
}

static void start_mixer(void)
{
    if (mixer_running) return;
    mixer_running = 1;
    if (!pthread_create(&mixer_thread, NULL, mixer_main, NULL)) pthread_setname_np(mixer_thread, "audio mixer");
}

static int guid_eq(uint32_t guid_va, const uint8_t guid[16])
{
    return guid_va && !memcmp(GPTR(guid_va), guid, 16);
}

static const char *iface_name(int iface)
{
    static const char *names[AK_COUNT] = {
        "IDirectSound8", "IDirectSoundBuffer8", "IDirectSound3DBuffer",
        "IDirectSound3DListener", "IDirectSoundNotify"
    };
    return (iface >= 0 && iface < AK_COUNT) ? names[iface] : "audio";
}

static void audio_pop(uint32_t hr, int nargs)
{
    g_eax = hr;
    g_esp += 4u + 4u * (uint32_t)nargs;
}

static void audio_trap(int iface, uint32_t offset, int nargs, const void *pc)
{
    uint32_t caller = void_gsr_caller(pc);
    ++trap_total;
    static struct { int iface; uint32_t off, caller; } seen[64];
    static int nseen;
    int found = 0;
    for (int i = 0; i < nseen; ++i)
        if (seen[i].iface == iface && seen[i].off == offset && seen[i].caller == caller) found = 1;
    if (!found && nseen < 64) {
        seen[nseen].iface = iface;
        seen[nseen].off = offset;
        seen[nseen].caller = caller;
        ++nseen;
        void_log("[audio] TRAP %s+0x%02X from %08X", iface_name(iface), offset, caller);
    }
    audio_pop(DSERR_UNSUPPORTED, nargs);
}

#define P(id, iface, slot, nargs) \
    static void p_##id(void) { audio_trap(iface, (slot) * 4u, nargs, __builtin_return_address(0)); }

P(d0, 0, 0, 3) P(d1, 0, 1, 1) P(d2, 0, 2, 1) P(d3, 0, 3, 4) P(d4, 0, 4, 2) P(d5, 0, 5, 3)
P(d6, 0, 6, 3) P(d7, 0, 7, 1) P(d8, 0, 8, 2) P(d9, 0, 9, 2) P(d10, 0, 10, 2) P(d11, 0, 11, 2)
P(b0, 1, 0, 3) P(b1, 1, 1, 1) P(b2, 1, 2, 1) P(b3, 1, 3, 2) P(b4, 1, 4, 3) P(b5, 1, 5, 4)
P(b6, 1, 6, 2) P(b7, 1, 7, 2) P(b8, 1, 8, 2) P(b9, 1, 9, 2) P(b10, 1, 10, 3) P(b11, 1, 11, 8)
P(b12, 1, 12, 4) P(b13, 1, 13, 2) P(b14, 1, 14, 2) P(b15, 1, 15, 2) P(b16, 1, 16, 2) P(b17, 1, 17, 2)
P(b18, 1, 18, 1) P(b19, 1, 19, 5) P(b20, 1, 20, 1) P(b21, 1, 21, 4) P(b22, 1, 22, 4) P(b23, 1, 23, 5)
P(t0, 2, 0, 3) P(t1, 2, 1, 1) P(t2, 2, 2, 1) P(t3, 2, 3, 2) P(t4, 2, 4, 3) P(t5, 2, 5, 2)
P(t6, 2, 6, 2) P(t7, 2, 7, 2) P(t8, 2, 8, 2) P(t9, 2, 9, 2) P(t10, 2, 10, 2) P(t11, 2, 11, 2)
P(t12, 2, 12, 3) P(t13, 2, 13, 4) P(t14, 2, 14, 5) P(t15, 2, 15, 3) P(t16, 2, 16, 3) P(t17, 2, 17, 3)
P(t18, 2, 18, 3) P(t19, 2, 19, 5) P(t20, 2, 20, 5)
P(l0, 3, 0, 3) P(l1, 3, 1, 1) P(l2, 3, 2, 1) P(l3, 3, 3, 2) P(l4, 3, 4, 2) P(l5, 3, 5, 2)
P(l6, 3, 6, 3) P(l7, 3, 7, 2) P(l8, 3, 8, 2) P(l9, 3, 9, 2) P(l10, 3, 10, 3) P(l11, 3, 11, 3)
P(l12, 3, 12, 3) P(l13, 3, 13, 8) P(l14, 3, 14, 5) P(l15, 3, 15, 3) P(l16, 3, 16, 5) P(l17, 3, 17, 1)
P(n0, 4, 0, 3) P(n1, 4, 1, 1) P(n2, 4, 2, 1) P(n3, 4, 3, 3)

static uint32_t build_poison(const char *iface, const void_fn *fns, int count)
{
    uint32_t vt = void_galloc((uint32_t)count * 4u);
    for (int i = 0; i < count; ++i) {
        char *name = (char *)malloc(96);
        snprintf(name, 96, "%s#%d", iface, i);
        MEM32(vt + (uint32_t)i * 4u) = void_thunk(fns[i], name);
    }
    return vt;
}

static void audio_poison_init(void)
{
    static int once;
    if (once) return;
    once = 1;
    static const void_fn device[] = {
        p_d0, p_d1, p_d2, p_d3, p_d4, p_d5, p_d6, p_d7, p_d8, p_d9, p_d10, p_d11 };
    static const void_fn buffer[] = {
        p_b0, p_b1, p_b2, p_b3, p_b4, p_b5, p_b6, p_b7, p_b8, p_b9, p_b10, p_b11,
        p_b12, p_b13, p_b14, p_b15, p_b16, p_b17, p_b18, p_b19, p_b20, p_b21, p_b22, p_b23 };
    static const void_fn d3[] = {
        p_t0, p_t1, p_t2, p_t3, p_t4, p_t5, p_t6, p_t7, p_t8, p_t9, p_t10, p_t11,
        p_t12, p_t13, p_t14, p_t15, p_t16, p_t17, p_t18, p_t19, p_t20 };
    static const void_fn listener[] = {
        p_l0, p_l1, p_l2, p_l3, p_l4, p_l5, p_l6, p_l7, p_l8, p_l9, p_l10, p_l11,
        p_l12, p_l13, p_l14, p_l15, p_l16, p_l17 };
    static const void_fn notify[] = { p_n0, p_n1, p_n2, p_n3 };
    poison_vt[AK_DEVICE] = build_poison("IDirectSound8", device, 12);
    poison_vt[AK_BUFFER] = build_poison("IDirectSoundBuffer8", buffer, 24);
    poison_vt[AK_3D] = build_poison("IDirectSound3DBuffer", d3, 21);
    poison_vt[AK_LISTENER] = build_poison("IDirectSound3DListener", listener, 18);
    poison_vt[AK_NOTIFY] = build_poison("IDirectSoundNotify", notify, 4);
    void_log("[audio] poison vtables");
}

uint32_t grief_audio_trap_total(void) { return trap_total; }

static audio_slot *slot_from(uint32_t guest)
{
    if (!guest || !void_vm_readable(guest, 8)) return NULL;
    uint32_t index = MEM32(guest + 4);
    if (!index || index >= MAX_SLOTS) return NULL;
    audio_slot *s = &slots[index];
    if (s->guest != guest) return NULL;
    return s;
}

static audio_slot *slot_owner(audio_slot *s)
{
    if (!s) return NULL;
    if (s->kind == AK_3D || s->kind == AK_LISTENER || s->kind == AK_NOTIFY) return s->owner;
    return s;
}

static audio_slot *slot_alloc(int kind)
{
    audio_poison_init();
    for (uint32_t i = 1; i < MAX_SLOTS; ++i) {
        if (slots[i].guest) continue;
        uint32_t guest = void_galloc(8);
        if (!guest) return NULL;
        MEM32(guest) = poison_vt[kind];
        MEM32(guest + 4) = i;
        slots[i].kind = kind;
        slots[i].refs = 0;
        slots[i].guest = guest;
        slots[i].buf = NULL;
        slots[i].owner = NULL;
        return &slots[i];
    }
    void_log("[audio] slot table full");
    return NULL;
}

static void tombstone_facet(audio_slot *facet)
{
    if (!facet) return;
    facet->buf = NULL;
}

static void free_voice(audio_slot *own)
{
    dsbuf_t *b = own->buf;
    if (!b) return;
    pthread_mutex_lock(&mix_lock);
    for (dsbuf_t **p = &buffers; *p; p = &(*p)->next)
        if (*p == b) { *p = b->next; break; }
    b->playing = 0;
    b->next = NULL;
    pthread_mutex_unlock(&mix_lock);
    tombstone_facet(b->facet_3d);
    tombstone_facet(b->facet_notify);
    if (b->data) { void_gfree(b->data); b->data = 0; }
    b->size = 0;
    free(b);
    own->buf = NULL;
}

uint32_t grief_audio_addref(uint32_t guest)
{
    audio_slot *own = slot_owner(slot_from(guest));
    if (!own || own->refs <= 0) return 0;
    if (own->kind == AK_BUFFER && !own->buf) return 0;
    return (uint32_t)++own->refs;
}

uint32_t grief_audio_release(uint32_t guest)
{
    audio_slot *own = slot_owner(slot_from(guest));
    if (!own || own->refs <= 0) return 0;
    if (--own->refs > 0) return (uint32_t)own->refs;
    if (own->kind == AK_BUFFER) free_voice(own);
    return 0;
}

static audio_slot *ensure_facet(dsbuf_t *b, int kind)
{
    audio_slot **slot = kind == AK_NOTIFY ? &b->facet_notify : &b->facet_3d;
    if (*slot && (*slot)->guest) return *slot;
    audio_slot *facet = slot_alloc(kind);
    if (!facet) return NULL;
    facet->owner = b->slot;
    facet->buf = b;
    *slot = facet;
    return facet;
}

static uint32_t buffer_query(dsbuf_t *b, uint32_t riid, uint32_t out)
{
    if (!out) return DSERR_INVALIDPARAM;
    if (guid_eq(riid, IID_IDirectSoundBuffer) || guid_eq(riid, IID_IDirectSoundBuffer8) || guid_eq(riid, IID_IUnknown)) {
        ++b->slot->refs;
        MEM32(out) = b->guest;
        return DS_OK;
    }
    int kind = -1;
    if (guid_eq(riid, IID_IDirectSound3DBuffer) && (b->flags & DSBCAPS_CTRL3D) && !b->primary) kind = AK_3D;
    else if (guid_eq(riid, IID_IDirectSound3DListener) && b->primary) kind = AK_LISTENER;
    else if (guid_eq(riid, IID_IDirectSoundNotify) && !b->primary) kind = AK_NOTIFY;
    if (kind >= 0) {
        audio_slot *facet = ensure_facet(b, kind);
        if (!facet) return E_OUTOFMEMORY_;
        ++b->slot->refs;
        MEM32(out) = facet->guest;
        return DS_OK;
    }
    MEM32(out) = 0;
    return E_NOINTERFACE_;
}

uint32_t grief_audio_query(uint32_t guest, uint32_t riid, uint32_t out)
{
    audio_slot *s = slot_from(guest);
    audio_slot *own = slot_owner(s);
    if (!own || own->refs <= 0 || !out) {
        if (out) MEM32(out) = 0;
        return DSERR_INVALIDCALL;
    }
    if (own->kind == AK_DEVICE) {
        if (guid_eq(riid, IID_IDirectSound8) || guid_eq(riid, IID_IDirectSound) || guid_eq(riid, IID_IUnknown)) {
            ++own->refs;
            MEM32(out) = own->guest;
            return DS_OK;
        }
        MEM32(out) = 0;
        return E_NOINTERFACE_;
    }
    if (!own->buf) {
        MEM32(out) = 0;
        return DSERR_INVALIDCALL;
    }
    return buffer_query(own->buf, riid, out);
}

/* Create failed before the guest was told the address. Drop the cell. A
 * published object stays, so a later vtable load still sees poison. */
static void slot_abandon(audio_slot *s)
{
    if (!s) return;
    if (s->buf) {
        if (s->buf->data) void_gfree(s->buf->data);
        free(s->buf);
    }
    if (s->guest) void_gfree(s->guest);
    memset(s, 0, sizeof *s);
}

static uint32_t buffer_write_cursor(const dsbuf_t *b)
{
    if (!b->playing || !b->size) return b->play_pos;
    uint64_t lead = (uint64_t)b->frequency * (uint32_t)current_quantum() / MIX_RATE * b->block;
    return (uint32_t)(((uint64_t)b->play_pos + lead) % b->size);
}

static dsbuf_t *live_buf(uint32_t guest)
{
    audio_slot *own = slot_owner(slot_from(guest));
    if (!own || own->refs <= 0) return NULL;
    return own->buf;
}

static uint32_t buf_get_caps(dsbuf_t *b, uint32_t c)
{
    if (!c) return DSERR_INVALIDPARAM;
    MEM32(c + 4) = b->flags | 0x8u;
    MEM32(c + 8) = b->primary ? 65536u : b->size;
    MEM32(c + 12) = 0;
    MEM32(c + 16) = 0;
    return DS_OK;
}

static uint32_t buf_get_position(dsbuf_t *b, uint32_t play_ptr, uint32_t write_ptr)
{
    pthread_mutex_lock(&mix_lock);
    uint32_t play = b->play_pos, write = buffer_write_cursor(b);
    pthread_mutex_unlock(&mix_lock);
    if (play_ptr) MEM32(play_ptr) = play;
    if (write_ptr) MEM32(write_ptr) = write;
    return DS_OK;
}

static uint32_t buf_get_status(dsbuf_t *b, uint32_t out)
{
    uint32_t status = (b->playing ? DSBSTATUS_PLAYING : 0) | (b->playing && b->looping ? DSBSTATUS_LOOPING : 0);
    if (dstrace && status != b->last_status) {
        DSTRACE("buffer %08X status %X at %u of %u", b->guest, status, b->play_pos, b->size);
        b->last_status = status;
    }
    if (out) MEM32(out) = status;
    return DS_OK;
}

static uint32_t buf_lock(dsbuf_t *b, uint32_t offset, uint32_t bytes, uint32_t p1, uint32_t n1, uint32_t p2, uint32_t n2, uint32_t flags)
{
    if (b->primary || !b->size) return DSERR_INVALIDCALL;
    if (flags & 1u) {
        pthread_mutex_lock(&mix_lock);
        offset = buffer_write_cursor(b);
        pthread_mutex_unlock(&mix_lock);
    }
    if (flags & 2u) bytes = b->size;
    if (offset >= b->size || bytes > b->size) return DSERR_INVALIDPARAM;
    if (dstrace && (b->locks < 4 || !(b->locks & 63)))
        DSTRACE("buffer %08X lock #%u offset %u bytes %u flags %X (play %u)", b->guest, b->locks, offset, bytes, flags, b->play_pos);
    ++b->locks;
    uint32_t first = bytes <= b->size - offset ? bytes : b->size - offset;
    if (p1) MEM32(p1) = b->data + offset;
    if (n1) MEM32(n1) = first;
    if (p2) MEM32(p2) = first < bytes ? b->data : 0;
    if (n2) MEM32(n2) = bytes - first;
    if (dstrace) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        b->lock_ns = (uint64_t)now.tv_sec * 1000000000u + now.tv_nsec;
    }
    return DS_OK;
}

static uint32_t buf_play(dsbuf_t *b, uint32_t flags)
{
    pthread_mutex_lock(&mix_lock);
    int was = b->playing;
    if (!was) b->wrap_seen = 0;
    b->playing = 1;
    b->looping = (flags & DSBPLAY_LOOPING) != 0;
    if (!was && grief_audio_lat.arm)
        grief_audio_lat.arm(&b->lat_id, b->primary, was, b->looping, b->size);
    pthread_mutex_unlock(&mix_lock);
    DSTRACE("buffer %08X play flags %X at %u of %u, %u Hz", b->guest, flags, b->play_pos, b->size, b->frequency);
    start_mixer();
    return DS_OK;
}

static uint32_t buf_set_pos(dsbuf_t *b, uint32_t pos)
{
    pthread_mutex_lock(&mix_lock);
    b->play_pos = b->size ? (pos % b->size) / (b->block ? b->block : 1) * (b->block ? b->block : 1) : 0;
    b->wrap_seen = 0;
    pthread_mutex_unlock(&mix_lock);
    DSTRACE("buffer %08X position %u", b->guest, pos);
    return DS_OK;
}

static uint32_t buf_set_volume(dsbuf_t *b, int32_t volume)
{
    /* The game passes raw hundredths of a decibel. Silence is applied in the mixer. */
    b->volume = volume;
    return DS_OK;
}

static uint32_t buf_stop(dsbuf_t *b)
{
    pthread_mutex_lock(&mix_lock);
    int was = b->playing;
    b->playing = 0;
    pthread_mutex_unlock(&mix_lock);
    DSTRACE("buffer %08X stop (was %d) at %u of %u", b->guest, was, b->play_pos, b->size);
    if (was) for (uint32_t k = 0; k < b->notify_count; ++k)
        if (b->notify_offset[k] == 0xFFFFFFFFu) signal_event(b->notify_event[k]);
    return DS_OK;
}

static uint32_t buf_unlock(dsbuf_t *b, uint32_t n1, uint32_t n2)
{
    if (dstrace && (n1 || n2)) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t elapsed = (uint64_t)now.tv_sec * 1000000000u + now.tv_nsec - b->lock_ns;
        pthread_mutex_lock(&mix_lock);
        ++b->unlocks;
        if (b->playing) ++b->live_unlocks;
        if (elapsed > b->max_refill_ns) b->max_refill_ns = elapsed;
        pthread_mutex_unlock(&mix_lock);
    }
    return DS_OK;
}

static float fval(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

uint32_t grief_audio_create_buffer(uint32_t desc, uint32_t out)
{
    if (!out || !void_vm_writable(out, 4)) return DSERR_INVALIDPARAM;
    MEM32(out) = 0;
    if (!desc || !void_vm_readable(desc, 20)) return DSERR_INVALIDPARAM;
    uint32_t flags = MEM32(desc + 4), bytes = MEM32(desc + 8), wfx = MEM32(desc + 16);
#ifndef HOMM5_LEGACY_UI
    if (wfx && (MEM16(wfx) != 1 || (MEM16(wfx + 2) != 1 && MEM16(wfx + 2) != 2) ||
        (MEM16(wfx + 14) != 8 && MEM16(wfx + 14) != 16) ||
        MEM16(wfx + 12) != MEM16(wfx + 2) * (MEM16(wfx + 14) / 8) ||
        MEM32(wfx + 4) < 100 || MEM32(wfx + 4) > 200000)) return DSERR_INVALIDPARAM;
#endif
    audio_slot *s = slot_alloc(AK_BUFFER);
    if (!s) return E_OUTOFMEMORY_;
    dsbuf_t *b = (dsbuf_t *)calloc(1, sizeof *b);
    if (!b) { slot_abandon(s); return E_OUTOFMEMORY_; }
    b->slot = s;
    b->guest = s->guest;
    s->buf = b;
    s->refs = 1;
    b->flags = flags;
    b->primary = (flags & DSBCAPS_PRIMARYBUFFER) != 0;
    b->min_distance = 1.0f;
    b->max_distance = 1e9f;
    if (wfx) {
        b->channels = MEM16(wfx + 2); b->rate = MEM32(wfx + 4); b->block = MEM16(wfx + 12); b->bits = MEM16(wfx + 14);
    } else {
        b->channels = 2; b->rate = 44100; b->bits = 16; b->block = 4;
    }
    b->frequency = b->rate;
    if (!b->primary) {
        if (!bytes || !b->block) { slot_abandon(s); return DSERR_INVALIDPARAM; }
        b->size = bytes - bytes % b->block;
#ifndef HOMM5_LEGACY_UI
        if (!b->size) { slot_abandon(s); return DSERR_INVALIDPARAM; }
#endif
        b->data = void_galloc(b->size);
#ifndef HOMM5_LEGACY_UI
        if (!b->data) { slot_abandon(s); return E_OUTOFMEMORY_; }
        if (b->bits == 8) memset(GPTR(b->data), 128, b->size);
#endif
    }
    pthread_mutex_lock(&mix_lock);
    b->next = buffers;
    buffers = b;
    pthread_mutex_unlock(&mix_lock);
    MEM32(out) = s->guest;
    if (dstrace || void_verbose)
        void_log("[audio] buffer %08X flags %08X %u bytes %u Hz %u ch %u bit", s->guest, flags, b->size, b->rate, b->channels, b->bits);
    return DS_OK;
}

static uint32_t device_get_caps(uint32_t c)
{
    if (!c) return DSERR_INVALIDPARAM;
    uint32_t size = MEM32(c);
    memset(GPTR(c + 4), 0, size > 4 ? size - 4 : 0);
    MEM32(c + 4) = 0x0F5Fu;
    MEM32(c + 8) = 100;
    MEM32(c + 12) = 200000;
    MEM32(c + 20) = 64;
    MEM32(c + 24) = 64;
    MEM32(c + 28) = 64;
    return DS_OK;
}

static void trace_init(void)
{
    const char *trace = getenv("VOID_DSOUND_TRACE");
    dstrace = trace && *trace == '1';
    if (!dstrace) {
        char path[1200];
        snprintf(path, sizeof path, "%s/audio_trace", void_data_dir());
        FILE *flag = fopen(path, "r");
        if (flag) { dstrace = 1; fclose(flag); }
    }
    dump_open();
}

uint32_t dsound_cocreate(uint32_t outer, uint32_t riid, uint32_t out)
{
    (void)riid;
    if (!out || !void_vm_writable(out, 4)) return DSERR_INVALIDPARAM;
    MEM32(out) = 0;
    if (outer) return 0x80040110u;
    audio_slot *s = slot_alloc(AK_DEVICE);
    if (!s) return E_OUTOFMEMORY_;
    s->refs = 1;
    trace_init();
    MEM32(out) = s->guest;
    void_log("[audio] native device %08X trace=%d", s->guest, dstrace);
    return DS_OK;
}

int grief_audio_live_buffers(void)
{
    int n = 0;
    for (dsbuf_t *b = buffers; b; b = b->next) ++n;
    return n;
}

void grief_audio_test_reclaim(void)
{
    for (uint32_t i = 1; i < MAX_SLOTS; ++i) {
        audio_slot *s = &slots[i];
        if (!s->guest) continue;
        audio_slot *own = slot_owner(s);
        if (own && own->refs > 0) continue;
        if (s->buf) continue;
        void_gfree(s->guest);
        memset(s, 0, sizeof *s);
    }
}

static uint32_t need_buf(uint32_t guest, dsbuf_t **out)
{
    dsbuf_t *b = live_buf(guest);
    if (!b) return DSERR_INVALIDCALL;
    *out = b;
    return DS_OK;
}

void audio_m_cocreate(void)
{
    (void)ARG(0);
    (void)ARG(2);
    audio_pop(dsound_cocreate(ARG(1), ARG(3), ARG(4)), 5);
}

void audio_m_ds_QueryInterface(void) { audio_pop(grief_audio_query(ARG(0), ARG(1), ARG(2)), 3); }
void audio_m_ds_AddRef(void) { audio_pop(grief_audio_addref(ARG(0)), 1); }
void audio_m_ds_Release(void) { audio_pop(grief_audio_release(ARG(0)), 1); }
void audio_m_ds_CreateSoundBuffer(void)
{
    audio_slot *s = slot_from(ARG(0));
    uint32_t hr = (!s || s->kind != AK_DEVICE || s->refs <= 0) ? DSERR_INVALIDCALL
        : grief_audio_create_buffer(ARG(1), ARG(2));
    (void)ARG(3);
    audio_pop(hr, 4);
}
void audio_m_ds_GetCaps(void)
{
    audio_slot *s = slot_from(ARG(0));
    uint32_t hr = (!s || s->kind != AK_DEVICE || s->refs <= 0) ? DSERR_INVALIDCALL : device_get_caps(ARG(1));
    audio_pop(hr, 2);
}
void audio_m_ds_DuplicateSoundBuffer(void) { (void)ARG(0); audio_pop(DSERR_UNSUPPORTED, 3); }
void audio_m_ds_SetCooperativeLevel(void) { (void)ARG(0); audio_pop(DS_OK, 3); }
void audio_m_ds_Initialize(void) { (void)ARG(0); audio_pop(DS_OK, 2); }
void audio_m_ds_VerifyCertification(void)
{
    if (ARG(1)) MEM32(ARG(1)) = 0;
    audio_pop(DS_OK, 2);
}

void audio_m_dsb_QueryInterface(void) { audio_pop(grief_audio_query(ARG(0), ARG(1), ARG(2)), 3); }
void audio_m_dsb_AddRef(void) { audio_pop(grief_audio_addref(ARG(0)), 1); }
void audio_m_dsb_Release(void) { audio_pop(grief_audio_release(ARG(0)), 1); }
void audio_m_dsb_GetCaps(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) hr = buf_get_caps(b, ARG(1));
    audio_pop(hr, 2);
}
void audio_m_dsb_GetCurrentPosition(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) hr = buf_get_position(b, ARG(1), ARG(2));
    audio_pop(hr, 3);
}
void audio_m_dsb_GetFormat(void) { audio_pop(DS_OK, 4); }
void audio_m_dsb_GetVolume(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr && ARG(1)) MEM32(ARG(1)) = (uint32_t)b->volume;
    audio_pop(hr, 2);
}
void audio_m_dsb_GetPan(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr && ARG(1)) MEM32(ARG(1)) = (uint32_t)b->pan;
    audio_pop(hr, 2);
}
void audio_m_dsb_GetFrequency(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr && ARG(1)) MEM32(ARG(1)) = b->frequency;
    audio_pop(hr, 2);
}
void audio_m_dsb_GetStatus(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) hr = buf_get_status(b, ARG(1));
    audio_pop(hr, 2);
}
void audio_m_dsb_Initialize(void) { audio_pop(DS_OK, 3); }
void audio_m_dsb_Lock(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) hr = buf_lock(b, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7));
    audio_pop(hr, 8);
}
void audio_m_dsb_Play(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    (void)ARG(1);
    (void)ARG(2);
    if (!hr) hr = buf_play(b, ARG(3));
    audio_pop(hr, 4);
}
void audio_m_dsb_SetCurrentPosition(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) hr = buf_set_pos(b, ARG(1));
    audio_pop(hr, 2);
}
void audio_m_dsb_SetFormat(void) { audio_pop(DS_OK, 2); }
void audio_m_dsb_SetVolume(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) hr = buf_set_volume(b, (int32_t)ARG(1));
    audio_pop(hr, 2);
}
void audio_m_dsb_SetPan(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) b->pan = (int32_t)ARG(1);
    audio_pop(hr, 2);
}
void audio_m_dsb_SetFrequency(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (hr) { audio_pop(hr, 2); return; }
    pthread_mutex_lock(&mix_lock);
#ifndef HOMM5_LEGACY_UI
    if (ARG(1) && (ARG(1) < 100 || ARG(1) > 200000)) {
        pthread_mutex_unlock(&mix_lock);
        audio_pop(DSERR_INVALIDPARAM, 2);
        return;
    }
#endif
    b->frequency = ARG(1) ? ARG(1) : b->rate;
    pthread_mutex_unlock(&mix_lock);
    if (dstrace && b->frequency != b->rate) DSTRACE("buffer %08X frequency %u (rate %u)", b->guest, b->frequency, b->rate);
    audio_pop(DS_OK, 2);
}
void audio_m_dsb_Stop(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) hr = buf_stop(b);
    audio_pop(hr, 1);
}
void audio_m_dsb_Unlock(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) hr = buf_unlock(b, ARG(2), ARG(4));
    audio_pop(hr, 5);
}

void audio_m_d3b_Release(void) { audio_pop(grief_audio_release(ARG(0)), 1); }
void audio_m_d3b_SetMaxDistance(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) b->max_distance = fval(ARG(1));
    (void)ARG(2);
    audio_pop(hr, 3);
}
void audio_m_d3b_SetMinDistance(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) b->min_distance = fval(ARG(1));
    (void)ARG(2);
    audio_pop(hr, 3);
}
void audio_m_d3b_SetPosition(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    if (!hr) { b->pos[0] = fval(ARG(1)); b->pos[1] = fval(ARG(2)); b->pos[2] = fval(ARG(3)); }
    (void)ARG(4);
    audio_pop(hr, 5);
}

void audio_m_lst_Release(void) { audio_pop(grief_audio_release(ARG(0)), 1); }
void audio_m_lst_SetDistanceFactor(void)
{
    distance_factor = fval(ARG(1));
    (void)ARG(0);
    (void)ARG(2);
    audio_pop(DS_OK, 3);
}
void audio_m_lst_SetOrientation(void)
{
    listener_front[0] = fval(ARG(1)); listener_front[1] = fval(ARG(2)); listener_front[2] = fval(ARG(3));
    listener_top[0] = fval(ARG(4)); listener_top[1] = fval(ARG(5)); listener_top[2] = fval(ARG(6));
    (void)ARG(0);
    (void)ARG(7);
    audio_pop(DS_OK, 8);
}
void audio_m_lst_SetPosition(void)
{
    listener_pos[0] = fval(ARG(1)); listener_pos[1] = fval(ARG(2)); listener_pos[2] = fval(ARG(3));
    (void)ARG(0);
    (void)ARG(4);
    audio_pop(DS_OK, 5);
}
void audio_m_lst_CommitDeferredSettings(void) { (void)ARG(0); audio_pop(DS_OK, 1); }

void audio_m_ntf_Release(void) { audio_pop(grief_audio_release(ARG(0)), 1); }
void audio_m_ntf_SetNotificationPositions(void)
{
    dsbuf_t *b = NULL;
    uint32_t hr = need_buf(ARG(0), &b);
    uint32_t count = ARG(1), list = ARG(2);
    if (!hr) {
        if (count > 64) hr = DSERR_INVALIDPARAM;
        else {
            pthread_mutex_lock(&mix_lock);
            b->notify_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                b->notify_offset[i] = MEM32(list + 8 * i);
                b->notify_event[i] = MEM32(list + 8 * i + 4);
            }
            pthread_mutex_unlock(&mix_lock);
        }
    }
    audio_pop(hr, 3);
}

WINAPI_ORDINAL("dsound.dll", DirectSoundCreate8, 11, 3)
{
    (void)ARG(0);
    void_log("[dsound] FATAL legacy entry DirectSoundCreate8");
    return DSERR_UNSUPPORTED;
}
WINAPI_ORDINAL("dsound.dll", DirectSoundCreate, 1, 3)
{
    (void)ARG(0);
    void_log("[dsound] FATAL legacy entry DirectSoundCreate");
    return DSERR_UNSUPPORTED;
}
WINAPI_ORDINAL("dsound.dll", DirectSoundEnumerateA, 2, 2)
{
    void_log("[dsound] FATAL legacy entry DirectSoundEnumerateA");
    return DSERR_UNSUPPORTED;
}

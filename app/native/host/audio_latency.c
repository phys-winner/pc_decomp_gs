/* Play-call to first mixed sample to AAudio presentation.
 * VOID_AUDIO_LATENCY=1 (void_env.txt). Silent otherwise. */
#include "audio_latency.h"
#include "host.h"
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>

enum { LAT_MAX = 512, LAT_QUEUE = 128 };
enum { LAT_EMPTY = 0, LAT_ARMED = 1, LAT_QUEUED = 2, LAT_COMMIT = 3, LAT_DONE = 4 };

typedef struct {
    uint32_t id;
    uint32_t bytes;
    uint8_t kind;                  /* 1 SE, 2 BGM */
    uint8_t stage;
    int64_t play_ns;
    int64_t mix_ns;
    int64_t stream_frame;
    uint32_t menu;
} lat_ev;

static lat_ev ev[LAT_MAX];
static uint32_t next_id = 1;
static uint32_t q[LAT_QUEUE];
static uint32_t qn;
static uint32_t chunk_ids[LAT_QUEUE];
static uint32_t chunk_n;
static int chunk_open;
static int enabled = -1;
static int announced;
static uint64_t written_total;
static uint64_t next_tick;
static int64_t t0_mono;
static pthread_mutex_t lat_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    uint32_t seq;
    int se, done, xrun;
    int64_t down, up, entry_down, entry_up, guest, se_ns, play, mix, write, present;
} menu_ev;
static menu_ev me[LAT_MAX], touch, candidate;
static uint32_t menu_seq, menu_next;
static int64_t menu_guest[2];
static _Thread_local uint32_t menu_current;
static _Thread_local int64_t menu_write_ns;
static int menu_enabled = -1;
static int menu_desc[8], menu_info_pending;

static int menu_on(void)
{
    int on = __atomic_load_n(&menu_enabled, __ATOMIC_RELAXED);
    if (on < 0) {
        const char *s = getenv("VOID_MENU_LATENCY");
        on = s && s[0] == '1' && !s[1];
        __atomic_store_n(&menu_enabled, on, __ATOMIC_RELAXED);
    }
    return on;
}
static int probes_on(void);

static int lat_on(void)
{
    if (enabled < 0) {
        const char *e = getenv("VOID_AUDIO_LATENCY");
        enabled = (e && e[0] == '1' && e[1] == 0) ? 1 : 0;
    }
    return enabled;
}

static int64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int probes_on(void) { return lat_on() || menu_on(); }

void menu_lat_touch(int action, int64_t event_ms)
{
    if (!menu_on() || (action != 0 && action != 1 && action != 3)) return;
    int64_t now = mono_ns();
    pthread_mutex_lock(&lat_lock);
    if (action == 0) {
        memset(&candidate, 0, sizeof candidate);
        candidate.seq = ++menu_seq;
        candidate.down = event_ms * 1000000LL;
        candidate.entry_down = now;
    } else if (action == 1 && candidate.seq == touch.seq) {
        touch.up = event_ms * 1000000LL;
        touch.entry_up = now;
        for (int i = 0; i < LAT_MAX; ++i) if (me[i].seq == touch.seq) {
            me[i].up = touch.up;
            me[i].entry_up = now;
        }
    } else if (action == 3 && candidate.seq == touch.seq) {
        touch.seq = 0; menu_guest[0] = menu_guest[1] = 0;
    }
    pthread_mutex_unlock(&lat_lock);
}

void menu_lat_accept(void)
{
    if (!menu_on()) return;
    pthread_mutex_lock(&lat_lock);
    touch = candidate;
    menu_guest[0] = menu_guest[1] = 0;
    pthread_mutex_unlock(&lat_lock);
}

void menu_lat_guest(int kind)
{
    if (!menu_on()) return;
    pthread_mutex_lock(&lat_lock);
    menu_guest[kind != 0] = mono_ns();
    pthread_mutex_unlock(&lat_lock);
}

void menu_lat_se(int id)
{
    if (!menu_on() || id < 0 || id > 1) return;
    pthread_mutex_lock(&lat_lock);
    if (touch.seq && menu_guest[id]) {
        uint32_t slot = menu_next++ % LAT_MAX;
        me[slot] = touch;
        me[slot].se = id;
        me[slot].guest = menu_guest[id];
        me[slot].se_ns = mono_ns();
        menu_current = slot + 1;
        /* A confirm can only consume a tap once. Navigation can emit several SE0s. */
        if (id == 1) menu_guest[0] = menu_guest[1] = 0;
    }
    pthread_mutex_unlock(&lat_lock);
}
void menu_lat_se_end(void) { if (menu_on()) menu_current = 0; }
void menu_lat_write_done(void) { if (menu_on()) menu_write_ns = mono_ns(); }

static double delta(int64_t a, int64_t b) { return a && b ? (a - b) / 1e6 : -1.0; }
void menu_lat_drain(void)
{
    if (!menu_on()) return;
    int64_t now = mono_ns();
    int desc[8], info;
    pthread_mutex_lock(&lat_lock);
    info = menu_info_pending;
    menu_info_pending = 0;
    memcpy(desc, menu_desc, sizeof desc);
    pthread_mutex_unlock(&lat_lock);
    if (info) void_log("[mlat] info share=%d perf=%d rate=%d fmt=%d ch=%d burst=%d size=%d cap=%d",
        desc[0], desc[1], desc[2], desc[3], desc[4], desc[5], desc[6], desc[7]);
    for (int i = 0; i < LAT_MAX; ++i) {
        menu_ev e;
        pthread_mutex_lock(&lat_lock);
        e = me[i];
        /* Missing buffers, stopped voices and output failures still get one record. */
        if (e.seq && !e.done && now - e.se_ns > 3000000000LL) e.done = 1;
        if (!e.seq) e.done = 0;
        if (e.done && !e.up && e.seq == touch.seq) e.done = 0;
        if (e.done) me[i].seq = 0;
        pthread_mutex_unlock(&lat_lock);
        if (!e.done) continue;
        int64_t ref = e.se ? e.up : e.down;
        int64_t entry = e.se ? e.entry_up : e.entry_down;
        void_log("[mlat] seq=%u kind=%s se=%d dwell_ms=%.3f event_native_ms=%.3f native_guest_ms=%.3f guest_se_ms=%.3f se_play_ms=%.3f play_mix_ms=%.3f mix_write_ms=%.3f write_present_ms=%.3f total_ms=%.3f xrun=%d",
            e.seq, e.se ? "confirm" : "select", e.se, delta(e.up,e.down), delta(entry,ref),
            delta(e.guest,entry), delta(e.se_ns,e.guest), delta(e.play,e.se_ns),
            delta(e.mix,e.play), delta(e.write,e.mix), delta(e.present,e.write), delta(e.present,ref), e.xrun);
    }
}

static int64_t realtime_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static lat_ev *find_id(uint32_t id)
{
    for (int i = 0; i < LAT_MAX; ++i)
        if (ev[i].id == id && ev[i].stage != LAT_EMPTY && ev[i].stage != LAT_DONE) return &ev[i];
    return NULL;
}

static lat_ev *alloc_slot(void)
{
    for (int i = 0; i < LAT_MAX; ++i)
        if (ev[i].stage == LAT_EMPTY || ev[i].stage == LAT_DONE) return &ev[i];
    return &ev[0];
}

static void log_ev(const lat_ev *e, int64_t present_ns)
{
    double mix_ms = (double)(e->mix_ns - e->play_ns) / 1e6;
    double present_ms = present_ns < 0 ? -1.0 : (double)(present_ns - e->mix_ns) / 1e6;
    double total_ms = present_ns < 0 ? -1.0 : (double)(present_ns - e->play_ns) / 1e6;
    void_log("[alat] ev kind=%s bytes=%u mix_ms=%.3f present_ms=%.3f total_ms=%.3f",
             e->kind == 2 ? "BGM" : "SE", e->bytes, mix_ms, present_ms, total_ms);
}

static void try_present(int ts_ok, int64_t frame_pos, int64_t time_ns, int32_t rate)
{
    int64_t now = mono_ns();
    for (int i = 0; i < LAT_MAX; ++i) {
        lat_ev *e = &ev[i];
        if (e->stage != LAT_COMMIT) continue;
        if (ts_ok && rate > 0) {
            int64_t ahead = e->stream_frame - frame_pos;
            int64_t present = time_ns + ahead * 1000000000LL / rate;
            if (lat_on()) log_ev(e, present);
            if (e->menu) { me[e->menu - 1].present = present; me[e->menu - 1].done = 1; }
            e->stage = LAT_DONE;
        } else if (now - e->mix_ns > 1000000000LL) {
            if (lat_on()) log_ev(e, -1);
            if (e->menu) me[e->menu - 1].done = 1;
            e->stage = LAT_DONE;
        }
    }
}

static void maybe_tick(int32_t xrun)
{
    if (!t0_mono) t0_mono = mono_ns();
    if (written_total < next_tick) return;
    void_log("[alat] tick unix_ms=%lld mono_ms=%lld xrun=%d written=%llu",
             (long long)realtime_ms(), (long long)((mono_ns() - t0_mono) / 1000000LL),
             (int)xrun, (unsigned long long)written_total);
    next_tick = written_total + 48000ull * 10ull;
}

static void arm_impl(uint32_t *id, int primary, int was_playing, int looping, uint32_t size)
{
    if (!id || !probes_on() || primary || was_playing || (!lat_on() && !menu_current)) return;
    if (lat_on() && !announced) {
        announced = 1;
        void_log("[alat] on");
    }
    pthread_mutex_lock(&lat_lock);
    lat_ev *e = alloc_slot();
    uint32_t n = next_id++;
    if (!n) n = next_id++;
    e->id = n;
    e->bytes = size;
    e->kind = (looping && size >= 0x80000u) ? 2 : 1;
    e->stage = LAT_ARMED;
    e->play_ns = mono_ns();
    e->mix_ns = 0;
    e->stream_frame = 0;
    e->menu = menu_current;
    if (e->menu) me[e->menu - 1].play = e->play_ns;
    *id = n;
    pthread_mutex_unlock(&lat_lock);
}

static void queue_impl(uint32_t id)
{
    if (!probes_on() || !id) return;
    pthread_mutex_lock(&lat_lock);
    lat_ev *e = find_id(id);
    if (e && e->stage == LAT_ARMED && qn < LAT_QUEUE) {
        e->stage = LAT_QUEUED;
        q[qn++] = id;
        if (e->menu) me[e->menu - 1].mix = mono_ns();
    }
    pthread_mutex_unlock(&lat_lock);
}

static void begin_impl(uint32_t frames)
{
    (void)frames;
    if (!probes_on()) return;
    pthread_mutex_lock(&lat_lock);
    if (chunk_open) {
        for (uint32_t i = 0; i < chunk_n; ++i) {
            lat_ev *e = find_id(chunk_ids[i]);
            if (e && e->stage == LAT_QUEUED) e->stage = LAT_EMPTY;
        }
    }
    chunk_n = qn < LAT_QUEUE ? qn : LAT_QUEUE;
    for (uint32_t i = 0; i < chunk_n; ++i) chunk_ids[i] = q[i];
    qn = 0;
    chunk_open = 1;
    pthread_mutex_unlock(&lat_lock);
}

static void abort_impl(void)
{
    if (!probes_on()) return;
    pthread_mutex_lock(&lat_lock);
    if (chunk_open) {
        for (uint32_t i = 0; i < chunk_n; ++i) {
            lat_ev *e = find_id(chunk_ids[i]);
            if (e && e->stage == LAT_QUEUED) e->stage = LAT_EMPTY;
        }
        chunk_open = 0;
        chunk_n = 0;
    }
    pthread_mutex_unlock(&lat_lock);
}

static void commit_impl(int64_t stream_frame, uint32_t written, int ts_ok,
                        int64_t frame_pos, int64_t time_ns, int32_t rate, int32_t xrun)
{
    if (!probes_on()) return;
    pthread_mutex_lock(&lat_lock);
    int64_t now = mono_ns();
    if (chunk_open) {
        for (uint32_t i = 0; i < chunk_n; ++i) {
            lat_ev *e = find_id(chunk_ids[i]);
            if (!e || e->stage != LAT_QUEUED) continue;
            e->mix_ns = now;
            e->stream_frame = stream_frame;
            e->stage = LAT_COMMIT;
            if (e->menu) {
                menu_ev *m = &me[e->menu - 1];
                m->write = menu_write_ns ? menu_write_ns : now;
                m->xrun = xrun;
            }
        }
        chunk_open = 0;
        chunk_n = 0;
    }
    if (written) written_total += written;
    try_present(ts_ok, frame_pos, time_ns, rate);
    if (lat_on()) maybe_tick(xrun);
    pthread_mutex_unlock(&lat_lock);
}

static void info_impl(int32_t share, int32_t perf, int32_t rate, int32_t format, int32_t channels,
                      int32_t burst, int32_t size, int32_t cap)
{
    if (menu_on()) {
        int desc[] = {share, perf, rate, format, channels, burst, size, cap};
        pthread_mutex_lock(&lat_lock);
        memcpy(menu_desc, desc, sizeof desc);
        menu_info_pending = 1;
        pthread_mutex_unlock(&lat_lock);
    }
    if (!lat_on()) return;
    void_log("[alat] info share=%d perf=%d rate=%d fmt=%d ch=%d burst=%d size=%d cap=%d",
             (int)share, (int)perf, (int)rate, (int)format, (int)channels,
             (int)burst, (int)size, (int)cap);
}

audio_lat_ops grief_audio_lat = {
    arm_impl, queue_impl, begin_impl, abort_impl, commit_impl, info_impl,
};

audio_lat_ops *grief_audio_lat_ops(void)
{
    return &grief_audio_lat;
}

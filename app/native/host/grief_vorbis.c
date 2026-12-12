/* Direct hooks for the six libvorbisfile entries the game actually calls.
 * See work/relay-2026-11-26/run-vorbis-re/result.md sections 1, 2 and 5.
 * RECOMP_CALL leaves a dummy return at [g_esp] and cdecl args at [g_esp+4].
 * The caller pops the args; each hook pops only the return (g_esp += 4). */
#include "host.h"
#include "vorbis_native.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../generated/game-x86/recomp_funcs.h"

#ifndef RECOMP_X87_WINDOW
#error native vorbis hooks need RECOMP_X87_WINDOW so fp_push matches the lifted fstp
#endif

enum {
    VORBIS_SLOTS = 64,
    VORBIS_CHUNK = 64 * 1024,
    VORBIS_VF_BYTES = 0x2D0,
    VORBIS_INFO_AT = 0x100,
    VORBIS_CAPTURE_MAX = 16
};

typedef struct {
    uint32_t vf;
    vn_file *file;
} vorbis_slot;

static vorbis_slot slots[VORBIS_SLOTS];
static pthread_mutex_t slots_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned capture_serial;

/* Callers of 0x4D1F40 and 0x4C3970 fstp st(0) immediately (fp_pop). The lifted
 * ov_time_tell leaves that value with fld, which is fp_push on this runtime. */
static void cdecl_ret(uint32_t eax)
{
    g_eax = eax;
    g_esp += 4;
}

static void cdecl_ret_double(double value)
{
    fp_push(value);
    g_eax = 0;
    g_esp += 4;
}

static int use_lifted(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("VOID_LIFTED_VORBIS");
        cached = env && strcmp(env, "1") == 0;
    }
    return cached;
}

static double stack_double(uint32_t addr)
{
    uint64_t bits = MEM64(addr);
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

/* The file/package read callbacks run as guest code and may use x87. The
 * caller's st(0)..st(7) have to survive ov_open_callbacks. */
typedef struct {
    double st[8];
    int64_t st_i64[8];
    int sp;
    int top;
} x87_snap;

static void x87_save(x87_snap *snap)
{
    snap->sp = g_fp_sp;
    snap->top = g_fp_top;
    memcpy(snap->st, g_st, sizeof snap->st);
    memcpy(snap->st_i64, g_st_i64, sizeof snap->st_i64);
}

static void x87_load(const x87_snap *snap)
{
    g_fp_sp = snap->sp;
    g_fp_top = snap->top;
    memcpy(g_st, snap->st, sizeof snap->st);
    memcpy(g_st_i64, snap->st_i64, sizeof snap->st_i64);
}

/* read(ptr, 1, n, datasource) until it returns 0. The host buffer is malloc'ed. */
static uint8_t *slurp_stream(uint32_t read_cb, uint32_t datasource, size_t *out_size)
{
    *out_size = 0;
    if (!read_cb) return NULL;
    uint32_t scratch = void_galloc(VORBIS_CHUNK);
    if (!scratch) return NULL;
    uint8_t *data = NULL;
    size_t size = 0, cap = 0;
    int failed = 0;
    x87_snap saved;
    x87_save(&saved);
    for (;;) {
        uint32_t args[4] = { scratch, 1u, (uint32_t)VORBIS_CHUNK, datasource };
        uint32_t got = void_call_guest(read_cb, 4, args, 0);
        if (got == 0) break;
        if (got > (uint32_t)VORBIS_CHUNK || size + got < size) { failed = 1; break; }
        if (size + got > cap) {
            size_t ncap = cap ? cap * 2 : (size_t)VORBIS_CHUNK;
            while (ncap < size + got) {
                if (ncap > SIZE_MAX / 2) { ncap = size + got; break; }
                ncap *= 2;
            }
            uint8_t *next = realloc(data, ncap ? ncap : 1);
            if (!next) { failed = 1; break; }
            data = next;
            cap = ncap;
        }
        memcpy(data + size, GPTR(scratch), got);
        size += got;
    }
    x87_load(&saved);
    void_gfree(scratch);
    if (failed || size == 0) { free(data); return NULL; }
    *out_size = size;
    return data;
}

static vn_file *slot_get(uint32_t vf)
{
    pthread_mutex_lock(&slots_mu);
    vn_file *file = NULL;
    for (int i = 0; i < VORBIS_SLOTS; ++i)
        if (slots[i].file && slots[i].vf == vf) { file = slots[i].file; break; }
    pthread_mutex_unlock(&slots_mu);
    return file;
}

/* Install `file`, replacing any decoder already keyed by vf. Returns the
 * previous decoder (caller closes it) or `file` itself when the table is full. */
static vn_file *slot_put(uint32_t vf, vn_file *file)
{
    pthread_mutex_lock(&slots_mu);
    int free_at = -1, existing = -1;
    for (int i = 0; i < VORBIS_SLOTS; ++i) {
        if (slots[i].file && slots[i].vf == vf) existing = i;
        else if (!slots[i].file && free_at < 0) free_at = i;
    }
    int at = existing >= 0 ? existing : free_at;
    vn_file *old = NULL;
    if (at < 0) {
        old = file;
    } else {
        old = slots[at].file;
        slots[at].vf = vf;
        slots[at].file = file;
    }
    pthread_mutex_unlock(&slots_mu);
    return old;
}

static vn_file *slot_take(uint32_t vf)
{
    pthread_mutex_lock(&slots_mu);
    vn_file *file = NULL;
    for (int i = 0; i < VORBIS_SLOTS; ++i) {
        if (slots[i].file && slots[i].vf == vf) {
            file = slots[i].file;
            slots[i].file = NULL;
            slots[i].vf = 0;
            break;
        }
    }
    pthread_mutex_unlock(&slots_mu);
    return file;
}

static void maybe_capture(const uint8_t *data, size_t size)
{
    char path[1200];
    snprintf(path, sizeof path, "%s/vorbis_capture", void_data_dir());
    FILE *flag = fopen(path, "rb");
    if (!flag) return;
    fclose(flag);
    pthread_mutex_lock(&slots_mu);
    unsigned index = capture_serial;
    if (index < VORBIS_CAPTURE_MAX) ++capture_serial;
    pthread_mutex_unlock(&slots_mu);
    if (index >= VORBIS_CAPTURE_MAX) return;
    snprintf(path, sizeof path, "%s/vorbis_%03u.ogg", void_data_dir(), index);
    FILE *out = fopen(path, "wb");
    if (!out) return;
    fwrite(data, 1, size, out);
    fclose(out);
}

void void_grief_ov_open_callbacks(void)
{
    if (use_lifted()) { sub_005D21E0(); return; }
    uint32_t datasource = ARG(0), vf = ARG(1), read_cb = ARG(4);
    size_t size = 0;
    uint8_t *data = slurp_stream(read_cb, datasource, &size);
    if (!data || !vf || !void_vm_writable(vf, VORBIS_VF_BYTES)) {
        free(data);
        cdecl_ret((uint32_t)-1);
        return;
    }
    int error = 0;
    vn_file *file = vn_open(data, size, &error);
    if (!file) {
        cdecl_ret((uint32_t)(error < 0 ? error : -1));
        return;
    }
    vn_file *old = slot_put(vf, file);
    if (old == file) {
        vn_close(file);
        cdecl_ret((uint32_t)-1);
        return;
    }
    if (old) vn_close(old);
    memset(GPTR(vf), 0, VORBIS_VF_BYTES);
    MEM32(vf) = datasource;
    MEM32(vf + 4) = 1;
    MEM64(vf + 0x10) = (uint64_t)size;
    void_log("[vorbis] open vf %08X: %u bytes, %d ch, %d Hz, %lld frames",
             vf, (unsigned)size, vn_channels(file), vn_rate(file), (long long)vn_pcm_total(file));
    maybe_capture(data, size);
    cdecl_ret(0);
}

void void_grief_ov_info(void)
{
    if (use_lifted()) { sub_005D4000(); return; }
    uint32_t vf = ARG(0);
    vn_file *file = slot_get(vf);
    if (!file || !vf || !void_vm_writable(vf + VORBIS_INFO_AT, 32)) {
        cdecl_ret(0);
        return;
    }
    uint32_t info = vf + VORBIS_INFO_AT;
    memset(GPTR(info), 0, 32);
    MEM32(info + 4) = (uint32_t)vn_channels(file);
    MEM32(info + 8) = (uint32_t)vn_rate(file);
    cdecl_ret(info);
}

void void_grief_ov_read(void)
{
    if (use_lifted()) { sub_005D4040(); return; }
    uint32_t vf = ARG(0), buf = ARG(1), len = ARG(2);
    int32_t bigendian = (int32_t)ARG(3), word = (int32_t)ARG(4), sgned = (int32_t)ARG(5);
    uint32_t bitstream = ARG(6);
    vn_file *file = slot_get(vf);
    if (!file || bigendian != 0 || word != 2 || sgned != 1) {
        cdecl_ret((uint32_t)VN_EINVAL);
        return;
    }
    if (bitstream) {
        if (!void_vm_writable(bitstream, 4)) {
            cdecl_ret((uint32_t)VN_EINVAL);
            return;
        }
        MEM32(bitstream) = 0;
    }
    if (len == 0) { cdecl_ret(0); return; }
    if (!buf || len > 0x7fffffffu || !void_vm_writable(buf, len)) {
        cdecl_ret((uint32_t)VN_EINVAL);
        return;
    }
    /* One vf is not decoded from two threads. Drop the table lock first so the
     * voice loader and the BGM stream can decode different files together. */
    int n = vn_read(file, GPTR(buf), (int)len);
    if (n < 0) n = 0;
    cdecl_ret((uint32_t)n);
}

void void_grief_ov_time_seek(void)
{
    if (use_lifted()) { sub_005D3E10(); return; }
    uint32_t vf = ARG(0);
    double seconds = stack_double(g_esp + 8);
    vn_file *file = slot_get(vf);
    if (!file) {
        cdecl_ret((uint32_t)VN_EINVAL);
        return;
    }
    cdecl_ret((uint32_t)vn_time_seek(file, seconds));
}

void void_grief_ov_time_tell(void)
{
    if (use_lifted()) { sub_005D3F10(); return; }
    vn_file *file = slot_get(ARG(0));
    cdecl_ret_double(file ? vn_time_tell(file) : -131.0);
}

void void_grief_ov_clear(void)
{
    if (use_lifted()) { sub_005D20E0(); return; }
    uint32_t vf = ARG(0);
    vn_file *file = slot_take(vf);
    if (file) vn_close(file);
    if (vf && void_vm_writable(vf, VORBIS_VF_BYTES))
        memset(GPTR(vf), 0, VORBIS_VF_BYTES);
    cdecl_ret(0);
}

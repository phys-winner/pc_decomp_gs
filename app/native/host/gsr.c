/* COM-free GLES batcher. S1 is exercised only by gsr_selftest.
 * Programs, VAOs, VBOs, IBOs, FBOs and samplers are created on the render
 * context only. A context switch does not drop those names while that
 * context still lives. A loader thread uploads the texture and nothing else. */
#include "gsr.h"
#include "host.h"
#include <EGL/egl.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int g_gsr_native;
/* 1 when the EGL context changed and context-local objects must be rebuilt.
 * gsr ignores that as a reason to drop objects; see ensure_gl. */
extern int d3d_gl_gsr_sync(GLuint *fbo, int *w, int *h, int migrate);
extern int d3d_gl_gsr_begin(void);
extern void d3d_gl_gsr_end(int how);
extern void d3d_gl_forget_program(void);

/* Legacy texture uploads make_current and release iff that call attached.
 * A selftest or the legacy device already holds a context: leave it. */
static int tex_begin(void)
{
    if (!g_gsr_native) return 1;
    return d3d_gl_gsr_begin();
}

static void tex_end(int how)
{
    if (g_gsr_native) d3d_gl_gsr_end(how);
}

#include "gsr_shaders.inc"

#define GSR_STAGES 8
#define GSR_RS_COUNT 210
#define GSR_SS_COUNT 14
#define GSR_TSS_COUNT 33
#define GSR_TEX_MAX 1024
#define GSR_MAX_VERTS 4096
#define GSR_MAX_INDEX (GSR_MAX_VERTS * 3)
#define GSR_SLOTS 16
#define GSR_RING_BYTES (1u << 20)
#define GSR_BATCH_ALIGN 80u

enum { SAMP_POINT_CLAMP, SAMP_POINT_WRAP, SAMP_LINEAR_CLAMP, SAMP_LINEAR_WRAP, SAMP_COUNT };

typedef struct {
    float x, y, z, rhw;
    uint32_t color;
    float u, v;
} gsr_fvf144;

typedef struct {
    float x, y, z, rhw;
    uint32_t color;
    float u, v;
    float slot, at_on, at_ref;
} gsr_gpu_vert;

typedef struct {
    GLuint name, fbo;
    int w, h;
    uint32_t format;
    int live, rt;
    uint32_t generation;
    int alpha_used; /* 1 once an upload stored a texel with alpha != 255 */
    GLsync fence;
    EGLContext fence_ctx;
} gsr_tex;

typedef struct {
    uint32_t rt, blend, src, dst, op;
    uint32_t sep, src_a, dst_a, op_a;
    gsr_filter filter;
} gsr_key;

typedef struct {
    uint32_t id;
    int x, y, w, h;
    uint8_t *data;
    uint32_t size;
    int src_bgra; /* 1 BGRA, 0 RGBA, -1 compressed */
    uint32_t internal;
} pending_up;

_Static_assert(sizeof(gsr_fvf144) == 28, "FVF 0x144 is 28 bytes");
_Static_assert(sizeof(gsr_gpu_vert) == 40, "gpu vertex packing");
_Static_assert(offsetof(gsr_gpu_vert, color) == 16, "color offset");
_Static_assert(offsetof(gsr_gpu_vert, u) == 20, "uv offset");
_Static_assert(offsetof(gsr_gpu_vert, slot) == 28, "slot offset");

static int state_ready, gl_ready, bgra_ext, bgra_known, no_batch;
static uint32_t rs[GSR_RS_COUNT];
static uint32_t ss[GSR_STAGES][GSR_SS_COUNT];
static uint32_t tss[GSR_STAGES][GSR_TSS_COUNT];
static uint32_t stage_tex[GSR_STAGES];
static uint32_t current_rt, next_generation;
static gsr_filter filter_state = {0, {0,0,0,0}, {1,1,1,1}};
static gsr_tex textures[GSR_TEX_MAX];
static uint32_t free_ids[GSR_TEX_MAX];
static int free_count, tex_live, fbo_live;
static gsr_stats stats;
static uint32_t stats_bb_flush, stats_rt_flush;
static GLuint program, vao, vbo, ibo, fallback_tex, samplers[SAMP_COUNT];
static GLint loc_rt, loc_tex[GSR_SLOTS], loc_filter, loc_filter_blend, loc_filter_diffuse;
static GLuint bb_fbo;
static int bb_w, bb_h;
static EGLContext render_ctx = EGL_NO_CONTEXT;
static uint32_t render_tid;
static int render_locked, in_ensure, draining;

static gsr_key batch_key;
static int batch_open;
static gsr_gpu_vert batch_verts[GSR_MAX_VERTS];
static uint16_t batch_index[GSR_MAX_INDEX];
static uint32_t batch_vcount, batch_icount;
static GLuint slot_name[GSR_SLOTS], slot_samp[GSR_SLOTS];
static uint32_t slot_id[GSR_SLOTS];
static int slot_count;
static int slot_limit = GSR_SLOTS;
/* 0: exact-size orphan of the merged batch. 1: one orphan per frame, then SubData.
 * 2: one orphan per frame, then an unsynchronized map. On Adreno 9.70, map and
 * sub were ~10 ms/frame at the title; orphan of the merged batch was 2.7.
 * Default is 0. VOID_GSR_RING=map or =sub selects the others. */
static int ring_mode = 0;
static int shadow_on = 1;
static int force_sync;
static int need_sync = 1;
static int batch_kind; /* 0 empty, 1 quads (static ibo), 2 indexed */
static uint32_t batch_ring_at;
static uint32_t ring_used, ring_epoch, ring_stored_epoch;
static int ring_storage, ring_fresh;
static uint8_t *ring_ptr;
static uint32_t ring_map_off;
static GLuint quad_ibo, dyn_ibo;

typedef struct {
    int ready;
    GLuint fbo;
    int vp_w, vp_h;
    int blend;
    GLenum bs, bd, bsa, bda, eq, eqa;
    uint32_t blend_color;
    int mask;
    GLuint program_name;
    float uni_w, uni_h;
    gsr_filter filter;
    int filter_valid;
    GLuint tex[GSR_SLOTS];
    GLuint samp[GSR_SLOTS];
    GLuint vao_name;
    GLuint elem;
    uint32_t attr_off;
    int attr_set;
    int fixed;
} gsr_shadow;
static gsr_shadow shad;

static pending_up *pending;
static int pending_n, pending_cap;
static uint32_t *pending_free;
static int pending_free_n, pending_free_cap;

static pthread_mutex_t gsr_mu;
static pthread_once_t gsr_mu_once = PTHREAD_ONCE_INIT;

static void gsr_mu_init(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&gsr_mu, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void gsr_lock(void)
{
    pthread_once(&gsr_mu_once, gsr_mu_init);
    pthread_mutex_lock(&gsr_mu);
}

static void gsr_unlock(void) { pthread_mutex_unlock(&gsr_mu); }

/* VOID_GSR_CTX=1. One line when (site, context, thread) changes. */
static void log_ctx(const char *where)
{
    static int on = -1;
    if (on < 0) {
        const char *env = getenv("VOID_GSR_CTX");
        on = env && env[0] == '1' && env[1] == 0;
    }
    if (!on) return;
    static EGLContext slot_ctx[3];
    static int slot_tid[3], slot_on[3], lines;
    int slot = where[0] == 'e' ? 0 : where[0] == 'f' ? 1 : 2;
    EGLContext cur = eglGetCurrentContext();
    int tid = (int)gettid();
    if (slot_on[slot] && slot_ctx[slot] == cur && slot_tid[slot] == tid) return;
    if (lines >= 48) return;
    slot_on[slot] = 1;
    slot_ctx[slot] = cur;
    slot_tid[slot] = tid;
    ++lines;
    void_log("[gsr] ctx %s tid %d egl %p render %p", where, tid, (void *)cur, (void *)render_ctx);
}

static int key_rs(uint32_t d3drs)
{
    return d3drs == GSR_RS_ALPHABLENDENABLE || d3drs == GSR_RS_SRCBLEND ||
        d3drs == GSR_RS_DESTBLEND || d3drs == GSR_RS_BLENDOP ||
        d3drs == GSR_RS_SEPARATEALPHABLENDENABLE || d3drs == GSR_RS_SRCBLENDALPHA ||
        d3drs == GSR_RS_DESTBLENDALPHA || d3drs == GSR_RS_BLENDOPALPHA ||
        d3drs == GSR_RS_COLORWRITEENABLE || d3drs == GSR_RS_BLENDFACTOR;
}

static void ensure_state(void)
{
    if (state_ready) return;
    state_ready = 1;
    const char *env = getenv("VOID_GSR_NO_BATCH");
    no_batch = env && env[0] == '1' && env[1] == 0;
    const char *ring = getenv("VOID_GSR_RING");
    if (ring && strcmp(ring, "map") == 0) ring_mode = 2;
    else if (ring && strcmp(ring, "sub") == 0) ring_mode = 1;
    else ring_mode = 0;
    const char *shenv = getenv("VOID_GSR_SHADOW");
    shadow_on = !(shenv && shenv[0] == '0' && shenv[1] == 0);
    const char *sync = getenv("VOID_GSR_SYNC");
    force_sync = sync && sync[0] == '1' && sync[1] == 0;
    const char *slots = getenv("VOID_GSR_SLOTS");
    if (slots) {
        int n = atoi(slots);
        if (n >= 1 && n <= GSR_SLOTS) slot_limit = n;
    }
    rs[GSR_RS_SRCBLEND] = GSR_BLEND_ONE;
    rs[GSR_RS_DESTBLEND] = GSR_BLEND_ZERO;
    rs[GSR_RS_ALPHAFUNC] = 8; /* D3DCMP_ALWAYS */
    rs[GSR_RS_BLENDOP] = GSR_BLENDOP_ADD;
    rs[GSR_RS_COLORWRITEENABLE] = 0xF;
    rs[GSR_RS_SRCBLENDALPHA] = GSR_BLEND_ONE;
    rs[GSR_RS_DESTBLENDALPHA] = GSR_BLEND_ZERO;
    rs[GSR_RS_BLENDOPALPHA] = GSR_BLENDOP_ADD;
    rs[GSR_RS_BLENDFACTOR] = 0xFFFFFFFFu;
    for (int s = 0; s < GSR_STAGES; ++s) {
        ss[s][GSR_SAMP_ADDRESSU] = GSR_ADDR_WRAP;
        ss[s][GSR_SAMP_ADDRESSV] = GSR_ADDR_WRAP;
        ss[s][GSR_SAMP_ADDRESSW] = GSR_ADDR_WRAP;
        ss[s][GSR_SAMP_MAGFILTER] = GSR_FILTER_LINEAR;
        ss[s][GSR_SAMP_MINFILTER] = GSR_FILTER_LINEAR;
        tss[s][1] = s == 0 ? 4u : 1u; /* COLOROP MODULATE / DISABLE */
        tss[s][2] = 2;                 /* COLORARG1 TEXTURE */
        tss[s][3] = 1;                 /* COLORARG2 CURRENT */
        tss[s][4] = s == 0 ? 4u : 1u;  /* ALPHAOP, stored; S1 renders MODULATE */
        tss[s][5] = 2;
        tss[s][6] = 1;
    }
    for (uint32_t i = 0; i < GSR_TEX_MAX; ++i) free_ids[free_count++] = GSR_TEX_MAX - i;
}

static gsr_tex *tex_at(uint32_t id)
{
    if (!id || id > GSR_TEX_MAX || !textures[id - 1].live) return NULL;
    return &textures[id - 1];
}

static gsr_tex *tex_by_name(GLuint name)
{
    if (!name) return NULL;
    for (int i = 0; i < GSR_TEX_MAX; ++i)
        if (textures[i].live && textures[i].name == name) return &textures[i];
    return NULL;
}

static gsr_key capture_key(void)
{
    gsr_key k;
    k.rt = current_rt;
    k.filter = filter_state;
    k.blend = rs[GSR_RS_ALPHABLENDENABLE];
    k.src = rs[GSR_RS_SRCBLEND];
    k.dst = rs[GSR_RS_DESTBLEND];
    k.op = rs[GSR_RS_BLENDOP];
    k.sep = rs[GSR_RS_SEPARATEALPHABLENDENABLE];
    k.src_a = rs[GSR_RS_SRCBLENDALPHA];
    k.dst_a = rs[GSR_RS_DESTBLENDALPHA];
    k.op_a = rs[GSR_RS_BLENDOPALPHA];
    return k;
}

static int key_diff(gsr_key a, gsr_key b)
{
    /* Sampler and alpha-test are per slot / per vertex, not part of this key. */
    return a.rt != b.rt || a.blend != b.blend || a.src != b.src || a.dst != b.dst || a.op != b.op ||
        a.sep != b.sep || a.src_a != b.src_a || a.dst_a != b.dst_a || a.op_a != b.op_a || a.filter.mode != b.filter.mode ||
        (a.filter.mode && memcmp(&a.filter, &b.filter, sizeof a.filter));
}

static void flush_locked(void);
static void draw_batch(void);
static int on_render_thread(void);

void gsr_set_filter(const gsr_filter *filter)
{
    gsr_lock();
    ensure_state();
    filter_state = *filter;
    gsr_unlock();
}

void gsr_get_filter(gsr_filter *filter)
{
    gsr_lock();
    *filter = filter_state;
    gsr_unlock();
}

void gsr_set_pixel_shader(uint32_t mode, const float blend[4])
{
    gsr_lock();
    ensure_state();
    filter_state.mode = mode;
    if (mode) memcpy(filter_state.blend, blend, 16);
    gsr_unlock();
}
void gsr_set_pixel_constants(const float blend[4])
{
    gsr_lock();
    memcpy(filter_state.blend, blend, 16);
    gsr_unlock();
}
uint32_t gsr_texture_generation(uint32_t id)
{
    gsr_tex *t = tex_at(id);
    return t ? t->generation : 0;
}
void gsr_capture_masked(gsr_saved_state *s, const gsr_state_mask *m)
{
    gsr_lock();
    ensure_state();
    for (unsigned i = 0; i < GSR_RS_COUNT; ++i) if (m->rs[i]) s->rs[i] = rs[i];
    for (unsigned a = 0; a < GSR_STAGES; ++a) {
        for (unsigned i = 0; i < GSR_SS_COUNT; ++i) if (m->ss[a][i]) s->ss[a][i] = ss[a][i];
        for (unsigned i = 0; i < GSR_TSS_COUNT; ++i) if (m->tss[a][i]) s->tss[a][i] = tss[a][i];
        if (m->tex[a]) { s->tex[a] = stage_tex[a]; s->tex_generation[a] = gsr_texture_generation(stage_tex[a]); }
    }
    if (m->filter) s->filter = filter_state;
    gsr_unlock();
}
void gsr_apply_masked(const gsr_saved_state *s, const gsr_state_mask *m)
{
    gsr_lock();
    ensure_state();
    for (unsigned i = 0; i < GSR_RS_COUNT; ++i) if (m->rs[i]) gsr_set_rs(i, s->rs[i]);
    for (unsigned a = 0; a < GSR_STAGES; ++a) {
        for (unsigned i = 0; i < GSR_SS_COUNT; ++i) if (m->ss[a][i]) gsr_set_ss(a, i, s->ss[a][i]);
        for (unsigned i = 0; i < GSR_TSS_COUNT; ++i) if (m->tss[a][i]) gsr_set_tss(a, i, s->tss[a][i]);
        if (m->tex[a]) gsr_set_texture(a, s->tex_generation[a] && s->tex_generation[a] == gsr_texture_generation(s->tex[a]) ? s->tex[a] : 0);
    }
    if (m->filter) filter_state = s->filter;
    gsr_unlock();
}

void gsr_capture_state(gsr_saved_state *s)
{
    gsr_lock();
    ensure_state();
    memcpy(s->rs, rs, sizeof rs);
    memcpy(s->ss, ss, sizeof ss);
    memcpy(s->tss, tss, sizeof tss);
    memcpy(s->tex, stage_tex, sizeof stage_tex);
    for (unsigned i = 0; i < GSR_STAGES; ++i) s->tex_generation[i] = gsr_texture_generation(stage_tex[i]);
    s->rt = current_rt;
    s->filter = filter_state;
    gsr_unlock();
}

void gsr_apply_state(const gsr_saved_state *s)
{
    gsr_lock();
    ensure_state();
    flush_locked();
    memcpy(rs, s->rs, sizeof rs);
    memcpy(ss, s->ss, sizeof ss);
    memcpy(tss, s->tss, sizeof tss);
    for (unsigned i = 0; i < GSR_STAGES; ++i)
        stage_tex[i] = s->tex_generation[i] && s->tex_generation[i] == gsr_texture_generation(s->tex[i]) ? s->tex[i] : 0;
    current_rt = s->rt;
    filter_state = s->filter;
    shad.ready = 0;
    gsr_unlock();
}

void gsr_set_rs(uint32_t d3drs, uint32_t v)
{
    gsr_lock();
    ensure_state();
    if (d3drs >= GSR_RS_COUNT || rs[d3drs] == v) { gsr_unlock(); return; }
    if (key_rs(d3drs)) flush_locked();
    rs[d3drs] = v;
    gsr_unlock();
}

void gsr_set_blend(uint32_t op, uint32_t src, uint32_t dst)
{
    gsr_lock();
    ensure_state();
    if (rs[GSR_RS_BLENDOP] != op || rs[GSR_RS_SRCBLEND] != src ||
        rs[GSR_RS_DESTBLEND] != dst) {
        /* The pending batch uses the old blend state. Apply the new tuple
         * under the same lock after that batch has been submitted. */
        flush_locked();
        rs[GSR_RS_BLENDOP] = op;
        rs[GSR_RS_SRCBLEND] = src;
        rs[GSR_RS_DESTBLEND] = dst;
    }
    gsr_unlock();
}

uint32_t gsr_get_rs(uint32_t d3drs)
{
    gsr_lock();
    ensure_state();
    uint32_t v = d3drs < GSR_RS_COUNT ? rs[d3drs] : 0;
    gsr_unlock();
    return v;
}

void gsr_set_ss(uint32_t stage, uint32_t type, uint32_t v)
{
    gsr_lock();
    ensure_state();
    if (stage < GSR_STAGES && type < GSR_SS_COUNT && ss[stage][type] != v) ss[stage][type] = v;
    gsr_unlock();
}

uint32_t gsr_get_ss(uint32_t stage, uint32_t type)
{
    gsr_lock();
    ensure_state();
    uint32_t v = stage < GSR_STAGES && type < GSR_SS_COUNT ? ss[stage][type] : 0;
    gsr_unlock();
    return v;
}

void gsr_set_tss(uint32_t stage, uint32_t type, uint32_t v)
{
    gsr_lock();
    ensure_state();
    if (stage < GSR_STAGES && type < GSR_TSS_COUNT && tss[stage][type] != v) tss[stage][type] = v;
    gsr_unlock();
}

uint32_t gsr_get_tss(uint32_t stage, uint32_t type)
{
    gsr_lock();
    ensure_state();
    uint32_t v = stage < GSR_STAGES && type < GSR_TSS_COUNT ? tss[stage][type] : 0;
    gsr_unlock();
    return v;
}

void gsr_set_texture(uint32_t stage, uint32_t id)
{
    gsr_lock();
    ensure_state();
    if (stage < GSR_STAGES && stage_tex[stage] != id) stage_tex[stage] = id;
    gsr_unlock();
}

uint32_t gsr_get_texture(uint32_t stage)
{
    gsr_lock();
    ensure_state();
    uint32_t id = stage < GSR_STAGES ? stage_tex[stage] : 0;
    gsr_unlock();
    return id;
}

uint32_t gsr_get_render_target(void)
{
    gsr_lock();
    ensure_state();
    uint32_t id = current_rt;
    gsr_unlock();
    return id;
}

void gsr_set_render_target(uint32_t id)
{
    gsr_lock();
    ensure_state();
    if (current_rt == id) { gsr_unlock(); return; }
    if (id && (!tex_at(id) || !tex_at(id)->rt)) {
        void_log("[gsr] render target %u is not a render-target texture", id);
        gsr_unlock();
        return;
    }
    flush_locked();
    current_rt = id;
    gsr_unlock();
}

void gsr_set_backbuffer(GLuint fbo, int w, int h)
{
    gsr_lock();
    ensure_state();
    if (bb_fbo == fbo && bb_w == w && bb_h == h) { gsr_unlock(); return; }
    if (current_rt == GSR_BACKBUFFER && batch_vcount && !in_ensure) flush_locked();
    bb_fbo = fbo;
    bb_w = w;
    bb_h = h;
    gsr_unlock();
}

/* VOID_GSR_GLERR=1 also asks the driver for KHR_debug messages (the exact
 * reason behind an error). Diagnostics only; off by default. */
typedef void (GL_APIENTRY *gsr_dbg_cb)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar *, const void *);
typedef void (GL_APIENTRY *gsr_dbg_set)(gsr_dbg_cb, const void *);
static void GL_APIENTRY gsr_debug_msg(GLenum source, GLenum type, GLuint id, GLenum severity,
    GLsizei len, const GLchar *msg, const void *user)
{
    static int count;
    (void)source; (void)len; (void)user;
    if (count < 60) {
        ++count;
        void_log("[gsr] gl debug type %04X id %u sev %04X: %s", type, id, severity, msg ? msg : "");
    }
}

static void gsr_debug_hook(void)
{
    const char *env = getenv("VOID_GSR_GLERR");
    if (!(env && env[0] == '1' && env[1] == 0)) return;
    gsr_dbg_set set = (gsr_dbg_set)eglGetProcAddress("glDebugMessageCallback");
    if (!set) set = (gsr_dbg_set)eglGetProcAddress("glDebugMessageCallbackKHR");
    void_log("[gsr] gl debug hook %s", set ? "on" : "unavailable");
    if (!set) return;
    glEnable(0x92E0); /* GL_DEBUG_OUTPUT */
    glEnable(0x8242); /* GL_DEBUG_OUTPUT_SYNCHRONOUS */
    set(gsr_debug_msg, NULL);
}

/* glGetError flushes the Adreno command stream. A call on every batch turned
 * Thread-35 kernel time into the whole frame. Probe only, off by default. */
static void note_gl(const char *where)
{
    static int on = -1;
    if (on < 0) {
        const char *env = getenv("VOID_GSR_GLERR");
        on = env && env[0] == '1' && env[1] == 0;
    }
    if (!on) return;
    GLenum err;
    while ((err = glGetError()) != GL_NO_ERROR)
        void_log("[gsr] gl %04X at %s", err, where);
}

static int has_ext(const char *name)
{
    const char *all = (const char *)glGetString(GL_EXTENSIONS);
    if (all) return strstr(all, name) != NULL;
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; ++i) {
        const char *one = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (one && strcmp(one, name) == 0) return 1;
    }
    return 0;
}

static GLuint compile_one(GLenum type, const char *src, const char *what)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        void_log("[gsr] %s compile failed: %s", what, log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static void ensure_bgra(void)
{
    if (bgra_known) return;
    bgra_known = 1;
    bgra_ext = 0;
    if (has_ext("GL_EXT_texture_format_BGRA8888")) {
        GLuint probe = 0;
        uint8_t px[4] = { 0, 0, 255, 255 };
        GLint active = 0, bound = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        glGenTextures(1, &probe);
        glBindTexture(GL_TEXTURE_2D, probe);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        while (glGetError() != GL_NO_ERROR) {}
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_BGRA_EXT, GL_UNSIGNED_BYTE, px);
        bgra_ext = glGetError() == GL_NO_ERROR;
        glDeleteTextures(1, &probe);
        glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
        glActiveTexture((GLenum)active);
    }
    void_log("[gsr] upload path %s", bgra_ext ? "GL_BGRA_EXT" : "RGBA swizzle");
}

/* VAO and FBO names are per context. Buffers they reference are shared.
 * The quad index buffer is static. Vertex bytes stream through `vbo`. */
static void ensure_quad_index(void)
{
    if (quad_ibo) return;
    uint32_t quads = GSR_MAX_VERTS / 4u;
    uint16_t *idx = (uint16_t *)malloc((size_t)quads * 6u * sizeof(uint16_t));
    if (!idx) return;
    for (uint32_t q = 0; q < quads; ++q) {
        uint16_t b = (uint16_t)(q * 4u);
        uint16_t *p = idx + (size_t)q * 6u;
        /* D3D triangle strip of 4: (0,1,2) then the swapped (2,1,3). */
        p[0] = b;
        p[1] = (uint16_t)(b + 1u);
        p[2] = (uint16_t)(b + 2u);
        p[3] = (uint16_t)(b + 2u);
        p[4] = (uint16_t)(b + 1u);
        p[5] = (uint16_t)(b + 3u);
    }
    glGenBuffers(1, &quad_ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, quad_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(quads * 6u * sizeof(uint16_t)), idx, GL_STATIC_DRAW);
    free(idx);
}

static void bind_batch_attribs(uint32_t byte_off)
{
    if (shadow_on && shad.attr_set && shad.attr_off == byte_off) return;
    GLsizei stride = (GLsizei)sizeof(gsr_gpu_vert);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)(byte_off + 0u));
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, (void *)(uintptr_t)(byte_off + 16u));
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)(byte_off + 20u));
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)(byte_off + 28u));
    glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)(byte_off + 32u));
    glVertexAttribPointer(5, 1, GL_FLOAT, GL_FALSE, stride, (void *)(uintptr_t)(byte_off + 36u));
    shad.attr_off = byte_off;
    shad.attr_set = 1;
}

static void ensure_vao(void)
{
    if (vao) return;
    if (!vbo) glGenBuffers(1, &vbo);
    ensure_quad_index();
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, GSR_RING_BYTES, NULL, GL_STREAM_DRAW);
    ring_storage = 1;
    ring_stored_epoch = ring_epoch;
    ring_used = 0;
    ring_fresh = 1;
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glEnableVertexAttribArray(3);
    glEnableVertexAttribArray(4);
    glEnableVertexAttribArray(5);
    shad.attr_set = 0;
    bind_batch_attribs(0);
    if (quad_ibo) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, quad_ibo);
    glBindVertexArray(0);
    shad.ready = 0;
}

/* Programs, buffers and samplers are shared. VAOs and FBOs are not.
 * Context-local objects are created on the first draw, which locks the
 * render context. A clear before that (the boot thread) is stashed and
 * replayed once the color FBO exists. Abandoning an FBO or VAO name from
 * another context would leak it: those names cannot be deleted here. */
static int clear_pending;
static uint32_t clear_argb, clear_rt;
static void replay_clear_locked(void);

static void maybe_selftest(int drawing)
{
    static int done;
    if (!drawing || done || !render_locked || !gl_ready || !bb_fbo) return;
    done = 1;
    gsr_selftest();
}

static int ensure_gl(int drawing)
{
    ensure_state();
    if (in_ensure) return program != 0;
    if (!force_sync && !need_sync && drawing && render_locked && gl_ready && program && vao && on_render_thread()) {
        maybe_selftest(1);
        return 1;
    }
    in_ensure = 1;
    if (g_gsr_native) {
        if (!render_locked && !drawing) {
            in_ensure = 0;
            return 0;
        }
        GLuint fbo = 0;
        int w = 0, h = 0;
        int adopt = !render_locked;
        int st = d3d_gl_gsr_sync(&fbo, &w, &h, adopt);
        log_ctx("ensure");
        if (st < 0) { in_ensure = 0; return 0; }
        EGLContext cur = eglGetCurrentContext();
        if (cur == EGL_NO_CONTEXT) { in_ensure = 0; return 0; }
        if (!render_locked) {
            render_ctx = cur;
            render_tid = void_thread_id();
            render_locked = 1;
            void_log("[gsr] render context tid %d egl %p", (int)gettid(), (void *)cur);
        } else if (cur != render_ctx) {
            static int logged;
            if (logged < 4) {
                ++logged;
                void_log("[gsr] skip GL on tid %d egl %p render %p", (int)gettid(), (void *)cur, (void *)render_ctx);
            }
            in_ensure = 0;
            return 0;
        }
        if (w > 0 && h > 0 && fbo) gsr_set_backbuffer(fbo, w, h);
        if (!fbo && !bb_fbo) { in_ensure = 0; return 0; }
    } else if (render_ctx == EGL_NO_CONTEXT) {
        render_ctx = eglGetCurrentContext();
        render_tid = void_thread_id();
        if (drawing) render_locked = 1;
    } else if (drawing) {
        render_locked = 1;
    }
    if (gl_ready) {
        ensure_vao();
        replay_clear_locked();
        in_ensure = 0;
        need_sync = 0;
        maybe_selftest(drawing);
        return program != 0 && vao != 0;
    }
    while (glGetError() != GL_NO_ERROR) {}
    ensure_bgra();
    GLuint vs = compile_one(GL_VERTEX_SHADER, gsr_src_vert, "vertex");
    GLuint fs = compile_one(GL_FRAGMENT_SHADER, gsr_src_frag, "fragment");
    if (!vs || !fs) { glDeleteShader(vs); glDeleteShader(fs); in_ensure = 0; return 0; }
    program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(program, sizeof log, NULL, log);
        void_log("[gsr] link failed: %s", log);
        glDeleteProgram(program);
        program = 0;
        in_ensure = 0;
        return 0;
    }
    loc_rt = glGetUniformLocation(program, "u_rt");
    loc_filter = glGetUniformLocation(program, "u_filter");
    loc_filter_blend = glGetUniformLocation(program, "u_filter_blend");
    loc_filter_diffuse = glGetUniformLocation(program, "u_filter_diffuse");
    static const char *names[GSR_SLOTS] = {
        "u_tex0", "u_tex1", "u_tex2", "u_tex3", "u_tex4", "u_tex5", "u_tex6", "u_tex7",
        "u_tex8", "u_tex9", "u_tex10", "u_tex11", "u_tex12", "u_tex13", "u_tex14", "u_tex15" };
    glUseProgram(program);
    d3d_gl_forget_program();
    for (int i = 0; i < GSR_SLOTS; ++i) {
        loc_tex[i] = glGetUniformLocation(program, names[i]);
        if (loc_tex[i] >= 0) glUniform1i(loc_tex[i], i);
    }
    GLint units = GSR_SLOTS;
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
    if (units < slot_limit) slot_limit = units > 0 ? units : 1;
    void_log("[gsr] slots %d ring %s shadow %d", slot_limit,
        ring_mode == 2 ? "map" : ring_mode == 1 ? "sub" : "orphan", shadow_on);
    static const int point[SAMP_COUNT] = { 1, 1, 0, 0 };
    static const int wrap[SAMP_COUNT] = { 0, 1, 0, 1 };
    for (int i = 0; i < SAMP_COUNT; ++i) {
        glGenSamplers(1, &samplers[i]);
        GLint filter = point[i] ? GL_NEAREST : GL_LINEAR;
        GLint address = wrap[i] ? GL_REPEAT : GL_CLAMP_TO_EDGE;
        glSamplerParameteri(samplers[i], GL_TEXTURE_MIN_FILTER, filter);
        glSamplerParameteri(samplers[i], GL_TEXTURE_MAG_FILTER, filter);
        glSamplerParameteri(samplers[i], GL_TEXTURE_WRAP_S, address);
        glSamplerParameteri(samplers[i], GL_TEXTURE_WRAP_T, address);
        glSamplerParameterf(samplers[i], GL_TEXTURE_MIN_LOD, 0.f);
        glSamplerParameterf(samplers[i], GL_TEXTURE_MAX_LOD, 0.f);
    }
    uint8_t white[4] = { 255, 255, 255, 255 };
    GLint active = 0, bound = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glGenTextures(1, &fallback_tex);
    glBindTexture(GL_TEXTURE_2D, fallback_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
    glActiveTexture((GLenum)active);
    gsr_debug_hook();
    ensure_vao();
    gl_ready = 1;
    note_gl("init");
    replay_clear_locked();
    in_ensure = 0;
    need_sync = 0;
    maybe_selftest(drawing);
    return 1;
}

static void tex_params(void)
{
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
}

static int batch_uses(uint32_t id)
{
    if (!batch_vcount) return 0;
    if (batch_key.rt == id) return 1;
    gsr_tex *t = tex_at(id);
    if (!t) return 0;
    for (int i = 0; i < slot_count; ++i) if (slot_name[i] == t->name) return 1;
    return 0;
}

static int on_render_thread(void)
{
    return render_locked && render_tid != 0 && void_thread_id() == render_tid;
}

uint32_t gsr_tex_create(int w, int h, uint32_t d3dfmt, uint32_t flags)
{
    gsr_lock();
    ensure_state();
    if (d3dfmt == GSR_FMT_DXT1 || d3dfmt == GSR_FMT_DXT5) {
        void_log("[gsr] format %s is not supported", d3dfmt == GSR_FMT_DXT1 ? "DXT1" : "DXT5");
        gsr_unlock();
        return 0;
    }
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
        (d3dfmt != GSR_FMT_A8R8G8B8 && d3dfmt != GSR_FMT_X8R8G8B8 && d3dfmt != GSR_FMT_A1R5G5B5)) {
        void_log("[gsr] texture create rejected %dx%d format %u", w, h, d3dfmt);
        gsr_unlock();
        return 0;
    }
    int how = tex_begin();
    /* Texture names are shared. The render-target FBO is not: bind_rt creates
     * it on the render context. Do not build the program or the VAO here. */
    if (!how || !free_count) {
        if (how) tex_end(how);
        void_log("[gsr] texture create failed");
        gsr_unlock();
        return 0;
    }
    uint32_t id = free_ids[--free_count];
    gsr_tex *t = &textures[id - 1];
    memset(t, 0, sizeof *t);
    t->w = w;
    t->h = h;
    t->format = d3dfmt;
    t->live = 1;
    t->generation = ++next_generation;
    t->rt = (flags & GSR_TEX_RENDERTARGET) != 0;
    GLint active = 0, bound = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glGenTextures(1, &t->name);
    glBindTexture(GL_TEXTURE_2D, t->name);
    /* One immutable level. A mutable glTexImage2D of the 1876-wide title is
     * complete for ReadPixels and incomplete for texture() on this Adreno. */
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
    tex_params();
    /* X8 has no alpha: sampling returns 1 even where blending into the target
     * stored less. Without this a composited target is attenuated twice. */
    if (d3dfmt == GSR_FMT_X8R8G8B8) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
    glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
    glActiveTexture((GLenum)active);
    ++tex_live;
    stats.tex_live = (uint32_t)tex_live;
    note_gl("tex_create");
    /* Storage has to be visible to the render context before it samples or
     * uploads. Sync objects are not shared, so a foreign context finishes. */
    if (!render_locked || eglGetCurrentContext() != render_ctx) glFinish();
    tex_end(how);
    gsr_unlock();
    return id;
}

static uint8_t *expand_1555(const uint8_t *src, int w, int h, int pitch)
{
    uint8_t *dst = (uint8_t *)malloc((size_t)w * h * 4);
    if (!dst) return NULL;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint16_t s;
            memcpy(&s, src + (size_t)y * pitch + (size_t)x * 2, 2);
            uint32_t r = (s >> 10) & 31, g = (s >> 5) & 31, b = s & 31, a = s >> 15;
            r = (r << 3) | (r >> 2);
            g = (g << 3) | (g >> 2);
            b = (b << 3) | (b >> 2);
            uint8_t *o = dst + ((size_t)y * w + x) * 4;
            o[0] = (uint8_t)r;
            o[1] = (uint8_t)g;
            o[2] = (uint8_t)b;
            o[3] = a ? 255 : 0;
        }
    }
    return dst;
}

static uint8_t *pack_rows(const uint8_t *src, int w, int h, int pitch, int force_opaque)
{
    uint8_t *dst = (uint8_t *)malloc((size_t)w * h * 4);
    if (!dst) return NULL;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const uint8_t *p = src + (size_t)y * pitch + (size_t)x * 4;
            uint8_t *o = dst + ((size_t)y * w + x) * 4;
            o[0] = p[0];
            o[1] = p[1];
            o[2] = p[2];
            o[3] = force_opaque ? 255 : p[3];
        }
    }
    return dst;
}

static void swap_rb(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i += 4) {
        uint8_t b = p[i];
        p[i] = p[i + 2];
        p[i + 2] = b;
    }
}

static void publish_upload(gsr_tex *t)
{
    EGLContext cur = eglGetCurrentContext();
    if (t->fence && t->fence_ctx == cur) glDeleteSync(t->fence);
    t->fence = 0;
    /* Same context: the next draw on it is ordered after this upload once
     * the fence is waited. A different context cannot wait on the fence
     * (sync objects are not shared), so finish here instead. */
    if (render_ctx != EGL_NO_CONTEXT && cur == render_ctx) {
        t->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        t->fence_ctx = cur;
        glFlush();
    } else {
        glFinish();
    }
}

/* Caller holds the lock and a context. Touches the texture only. */
static void upload_packed(gsr_tex *t, int x, int y, int w, int h, uint8_t *packed, int src_bgra)
{
    ensure_bgra();
    log_ctx("upload");
    GLenum gl_fmt;
    if (bgra_ext) {
        gl_fmt = GL_BGRA_EXT;
        if (!src_bgra) swap_rb(packed, (size_t)w * h * 4);
    } else {
        gl_fmt = GL_RGBA;
        if (src_bgra) swap_rb(packed, (size_t)w * h * 4);
    }
    GLint active = 0, bound = 0, unpack = 4;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, t->name);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, gl_fmt, GL_UNSIGNED_BYTE, packed);
    glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
    glPixelStorei(GL_UNPACK_ALIGNMENT, unpack);
    glActiveTexture((GLenum)active);
    free(packed);
    publish_upload(t);
    note_gl("tex_upload");
}

static void discard_pending(uint32_t id)
{
    int n = 0;
    for (int i = 0; i < pending_n; ++i) {
        if (pending[i].id == id) free(pending[i].data);
        else pending[n++] = pending[i];
    }
    pending_n = n;
}

static int queue_pending(pending_up item)
{
    if (pending_n >= pending_cap) {
        int cap = pending_cap ? pending_cap * 2 : 64;
        pending_up *grown = (pending_up *)realloc(pending, (size_t)cap * sizeof *grown);
        if (!grown) return 0;
        pending = grown;
        pending_cap = cap;
    }
    pending[pending_n++] = item;
    return 1;
}

static int queue_free(uint32_t id)
{
    if (pending_free_n >= pending_free_cap) {
        int cap = pending_free_cap ? pending_free_cap * 2 : 64;
        uint32_t *grown = (uint32_t *)realloc(pending_free, (size_t)cap * sizeof *grown);
        if (!grown) return 0;
        pending_free = grown;
        pending_free_cap = cap;
    }
    pending_free[pending_free_n++] = id;
    return 1;
}

static void upload_now(gsr_tex *t, int x, int y, int w, int h, uint8_t *packed, int src_bgra,
    const void *compressed, uint32_t comp_size, uint32_t internal)
{
    uint32_t id = (uint32_t)(t - textures) + 1;
    /* ensure_gl on a loader context refuses the draw and would drop the batch.
     * The render thread flushes first (drain_uploads) before applying. */
    if ((render_tid == 0 || on_render_thread()) && (batch_uses(id) || current_rt == id)) draw_batch();
    int how = tex_begin();
    if (!how) {
        free(packed);
        if (w >= 1000 || h >= 700) void_log("[gsr] upload no gl id %u %dx%d", id, w, h);
        return;
    }
    if (compressed) {
        log_ctx("upload");
        GLint active = 0, bound = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        glBindTexture(GL_TEXTURE_2D, t->name);
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, internal, t->w, t->h, 0, (GLsizei)comp_size, compressed);
        GLenum err = glGetError();
        if (err) void_log("[gsr] compressed %ux%u internal %04X gl %04X", t->w, t->h, internal, err);
        glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
        glActiveTexture((GLenum)active);
        publish_upload(t);
    } else {
        upload_packed(t, x, y, w, h, packed, src_bgra);
        packed = NULL;
    }
    tex_end(how);
    (void)packed;
}

static void apply_pending(void)
{
    if (!pending_n && !pending_free_n) return;
    int how = tex_begin();
    if (!how) return;
    while (pending_free_n) {
        uint32_t id = pending_free[--pending_free_n];
        gsr_tex *t = tex_at(id);
        if (!t) continue;
        if (batch_uses(id) || current_rt == id) {
            if (current_rt == id) current_rt = GSR_BACKBUFFER;
            draw_batch();
        }
        if (t->fbo && eglGetCurrentContext() == render_ctx) {
            glDeleteFramebuffers(1, &t->fbo);
            if (fbo_live > 0) --fbo_live;
        }
        if (t->fence && t->fence_ctx == eglGetCurrentContext()) glDeleteSync(t->fence);
        if (t->name) glDeleteTextures(1, &t->name);
        memset(t, 0, sizeof *t);
        free_ids[free_count++] = id;
        --tex_live;
        stats.tex_live = (uint32_t)tex_live;
    }
    for (int i = 0; i < pending_n; ++i) {
        pending_up *p = &pending[i];
        gsr_tex *t = tex_at(p->id);
        if (!t) { free(p->data); continue; }
        if (p->src_bgra < 0)
            upload_now(t, 0, 0, 0, 0, NULL, 0, p->data, p->size, p->internal);
        else
            upload_packed(t, p->x, p->y, p->w, p->h, p->data, p->src_bgra);
        if (p->src_bgra < 0) free(p->data);
    }
    pending_n = 0;
    tex_end(how);
}

static void drain_uploads(void)
{
    if (draining || (!pending_n && !pending_free_n)) return;
    /* Bytes stay queued until the draw thread owns the context. Applying them
     * on the boot thread would publish a fence that thread cannot wait on. */
    if (render_tid != 0 && !on_render_thread()) return;
    draining = 1;
    int hit = 0;
    for (int i = 0; i < pending_free_n && !hit; ++i)
        if (batch_uses(pending_free[i]) || current_rt == pending_free[i]) hit = 1;
    for (int i = 0; i < pending_n && !hit; ++i)
        if (batch_uses(pending[i].id)) hit = 1;
    if (hit) draw_batch();
    apply_pending();
    draining = 0;
}

/* Alpha lives in byte 3 for both the BGRA pack and the RGBA pack. A full
 * replace records the scan; a sub-rect only raises the bit. X8 uploads are
 * forced to 255, so they stay opaque. */
static void note_alpha(gsr_tex *t, const uint8_t *packed, int x, int y, int w, int h)
{
    if (!t || !packed || w <= 0 || h <= 0) return;
    size_t n = (size_t)w * (size_t)h;
    int used = 0;
    for (size_t i = 0; i < n; ++i) {
        if (packed[i * 4u + 3u] != 255) { used = 1; break; }
    }
    if (x == 0 && y == 0 && w == t->w && h == t->h) t->alpha_used = used;
    else if (used) t->alpha_used = 1;
}

static void defer_or_upload(gsr_tex *t, int x, int y, int w, int h, uint8_t *packed, int src_bgra,
    const void *compressed, uint32_t comp_size, uint32_t internal)
{
    uint32_t id = (uint32_t)(t - textures) + 1;
    if (packed && !compressed) note_alpha(t, packed, x, y, w, h);
    if (render_tid == 0 || on_render_thread()) {
        upload_now(t, x, y, w, h, packed, src_bgra, compressed, comp_size, internal);
        return;
    }
    /* Loader thread: do not flush, do not ensure_gl, do not touch batch state.
     * The render thread flushes a batch that still samples this texture, then
     * applies the bytes, before the next draw. */
    pending_up item;
    memset(&item, 0, sizeof item);
    item.id = id;
    item.x = x;
    item.y = y;
    item.w = w;
    item.h = h;
    item.src_bgra = compressed ? -1 : src_bgra;
    item.internal = internal;
    if (compressed) {
        item.data = (uint8_t *)malloc(comp_size);
        item.size = comp_size;
        if (!item.data || !queue_pending(item)) {
            free(item.data);
            void_log("[gsr] upload queue full id %u", id);
            upload_now(t, x, y, w, h, NULL, 0, compressed, comp_size, internal);
            return;
        }
        memcpy(item.data, compressed, comp_size);
        pending[pending_n - 1] = item;
        return;
    }
    item.data = packed;
    item.size = (uint32_t)w * (uint32_t)h * 4u;
    if (!queue_pending(item)) {
        void_log("[gsr] upload queue full id %u", id);
        upload_now(t, x, y, w, h, packed, src_bgra, NULL, 0, 0);
    }
}

void gsr_tex_upload(uint32_t id, int x, int y, int w, int h, const void *pixels, int pitch)
{
    gsr_lock();
    gsr_tex *t = tex_at(id);
    if (!t || !pixels || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > t->w || y + h > t->h) {
        void_log("[gsr] upload rejected id %u", id);
        gsr_unlock();
        return;
    }
    if (t->format == GSR_FMT_DXT1 || t->format == GSR_FMT_DXT5) {
        void_log("[gsr] format %s is not supported", t->format == GSR_FMT_DXT1 ? "DXT1" : "DXT5");
        gsr_unlock();
        return;
    }
    int bpp = t->format == GSR_FMT_A1R5G5B5 ? 2 : 4;
    if (pitch <= 0) pitch = w * bpp;
    if (pitch < w * bpp) {
        void_log("[gsr] upload pitch %d too small", pitch);
        gsr_unlock();
        return;
    }
    uint8_t *packed = t->format == GSR_FMT_A1R5G5B5
        ? expand_1555(pixels, w, h, pitch)
        : pack_rows(pixels, w, h, pitch, t->format == GSR_FMT_X8R8G8B8);
    if (!packed) {
        if (w >= 64 || h >= 64) void_log("[gsr] upload pack failed id %u %dx%d", id, w, h);
        gsr_unlock();
        return;
    }
    /* Source 21/22 is B,G,R,A. 25 was expanded to R,G,B,A. One upload path. */
    defer_or_upload(t, x, y, w, h, packed, t->format != GSR_FMT_A1R5G5B5, NULL, 0, 0);
    gsr_unlock();
}

void gsr_tex_upload_rgba(uint32_t id, int x, int y, int w, int h, const void *pixels, int pitch)
{
    gsr_lock();
    gsr_tex *t = tex_at(id);
    if (!t || !pixels || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > t->w || y + h > t->h) {
        void_log("[gsr] rgba upload rejected id %u", id);
        gsr_unlock();
        return;
    }
    if (pitch <= 0) pitch = w * 4;
    if (pitch < w * 4) {
        void_log("[gsr] rgba upload pitch %d too small", pitch);
        gsr_unlock();
        return;
    }
    uint8_t *packed = pack_rows(pixels, w, h, pitch, 0);
    if (!packed) { gsr_unlock(); return; }
    defer_or_upload(t, x, y, w, h, packed, 0, NULL, 0, 0);
    gsr_unlock();
}

void gsr_tex_store_compressed(uint32_t id, uint32_t internal, const void *data, uint32_t size)
{
    gsr_lock();
    gsr_tex *t = tex_at(id);
    if (!t || !data || !size || !internal) {
        void_log("[gsr] compressed upload rejected id %u", id);
        gsr_unlock();
        return;
    }
    defer_or_upload(t, 0, 0, 0, 0, NULL, 0, data, size, internal);
    gsr_unlock();
}

static void free_now(uint32_t id)
{
    gsr_tex *t = tex_at(id);
    if (!t) return;
    discard_pending(id);
    if (batch_uses(id) || current_rt == id) {
        if (current_rt == id) current_rt = GSR_BACKBUFFER;
        draw_batch();
    }
    int how = tex_begin();
    if (how) {
        if (t->fbo && (render_ctx == EGL_NO_CONTEXT || eglGetCurrentContext() == render_ctx)) {
            glDeleteFramebuffers(1, &t->fbo);
            if (fbo_live > 0) --fbo_live;
        } else if (t->fbo) {
            static int logged;
            if (!logged++) void_log("[gsr] fbo %u freed off the render context", (unsigned)t->fbo);
        }
        if (t->fence && t->fence_ctx == eglGetCurrentContext()) glDeleteSync(t->fence);
        if (t->name) glDeleteTextures(1, &t->name);
        tex_end(how);
    } else if (t->name || t->fbo) {
        static int logged;
        if (!logged++) void_log("[gsr] texture free without a GL context");
    }
    memset(t, 0, sizeof *t);
    free_ids[free_count++] = id;
    --tex_live;
    stats.tex_live = (uint32_t)tex_live;
}

void gsr_tex_free(uint32_t id)
{
    gsr_lock();
    gsr_tex *t = tex_at(id);
    if (!t) { gsr_unlock(); return; }
    int foreign = render_tid && void_thread_id() != render_tid;
    int busy = batch_uses(id) || current_rt == id || t->fbo;
    if (foreign && busy) {
        discard_pending(id);
        if (!queue_free(id)) free_now(id);
        gsr_unlock();
        return;
    }
    free_now(id);
    gsr_unlock();
}

void gsr_tex_size(uint32_t id, uint32_t *w, uint32_t *h)
{
    gsr_lock();
    gsr_tex *t = tex_at(id);
    if (w) *w = t ? (uint32_t)t->w : 0;
    if (h) *h = t ? (uint32_t)t->h : 0;
    gsr_unlock();
}

void gsr_flush_split(uint32_t *backbuffer, uint32_t *other)
{
    if (backbuffer) *backbuffer = stats_bb_flush;
    if (other) *other = stats_rt_flush;
}

const gsr_stats *gsr_frame_stats(void)
{
    stats.tex_live = (uint32_t)tex_live;
    return &stats;
}

int gsr_render_ready(void)
{
    return render_locked && gl_ready && bb_fbo && render_ctx != EGL_NO_CONTEXT &&
        eglGetCurrentContext() == render_ctx;
}

void gsr_object_counts(uint32_t *tex, uint32_t *fbo, uint32_t *vao_n, uint32_t *prog)
{
    if (tex) *tex = (uint32_t)tex_live;
    if (fbo) *fbo = (uint32_t)(fbo_live > 0 ? fbo_live : 0);
    if (vao_n) *vao_n = vao ? 1u : 0u;
    if (prog) *prog = program ? 1u : 0u;
}

static GLenum blend_factor(uint32_t b, int alpha)
{
    switch (b) {
    case 1: return GL_ZERO;
    case 2: return GL_ONE;
    case 3: return alpha ? GL_SRC_ALPHA : GL_SRC_COLOR;
    case 4: return alpha ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA;
    case 6: return GL_ONE_MINUS_SRC_ALPHA;
    case 7: return GL_DST_ALPHA;
    case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return alpha ? GL_DST_ALPHA : GL_DST_COLOR;
    case 10: return alpha ? GL_ONE_MINUS_DST_ALPHA : GL_ONE_MINUS_DST_COLOR;
    case 11: return GL_SRC_ALPHA_SATURATE;
    case 14: return alpha ? GL_CONSTANT_ALPHA : GL_CONSTANT_COLOR;
    case 15: return alpha ? GL_ONE_MINUS_CONSTANT_ALPHA : GL_ONE_MINUS_CONSTANT_COLOR;
    default: return GL_ONE;
    }
}

/* D3DBLEND_BOTHSRCALPHA is 12 and BOTHINVSRCALPHA is 13. d3d9_gl.c rewrites
 * them when the blend is applied. Stored GetRenderState stays 12 or 13. */
static void blend_pair(uint32_t *src, uint32_t *dst)
{
    if (*src == 12) { *src = 5; *dst = 6; }
    else if (*src == 13) { *src = 6; *dst = 5; }
}

static GLenum blend_equation(uint32_t op)
{
    switch (op) {
    case 2: return GL_FUNC_SUBTRACT;
    case 3: return GL_FUNC_REVERSE_SUBTRACT;
    case 4: return GL_MIN;
    case 5: return GL_MAX;
    default: return GL_FUNC_ADD;
    }
}

static void bind_fbo(GLuint fbo)
{
    if (shadow_on && shad.ready && shad.fbo == fbo) return;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    shad.fbo = fbo;
}

static int bind_rt(uint32_t id, int *w, int *h)
{
    if (id == GSR_BACKBUFFER) {
        if (bb_w <= 0 || bb_h <= 0) {
            void_log("[gsr] back buffer is not set");
            return 0;
        }
        bind_fbo(bb_fbo);
        *w = bb_w;
        *h = bb_h;
        return 1;
    }
    gsr_tex *t = tex_at(id);
    if (!t || !t->rt) {
        void_log("[gsr] missing render target %u", id);
        return 0;
    }
    if (!t->fbo) {
        if (render_ctx != EGL_NO_CONTEXT && eglGetCurrentContext() != render_ctx) {
            void_log("[gsr] render-target FBO skipped off the render context");
            return 0;
        }
        glGenFramebuffers(1, &t->fbo);
        bind_fbo(t->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->name, 0);
        GLenum draw = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &draw);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            void_log("[gsr] render-target FBO incomplete %u", id);
            glDeleteFramebuffers(1, &t->fbo);
            t->fbo = 0;
            return 0;
        }
        ++fbo_live;
    }
    bind_fbo(t->fbo);
    *w = t->w;
    *h = t->h;
    return 1;
}

static void shadow_viewport(int w, int h);
static void shadow_mask(void);

static void clear_bound_color(int w, int h, uint32_t argb)
{
    shadow_viewport(w, h);
    if (!(shadow_on && shad.ready && shad.fixed)) {
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DITHER);
    }
    shadow_mask();
    glClearColor(((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f,
        (argb & 255) / 255.f, ((argb >> 24) & 255) / 255.f);
    glClear(GL_COLOR_BUFFER_BIT);
}

static void replay_clear_locked(void)
{
    if (!clear_pending) return;
    if (clear_rt == GSR_BACKBUFFER && !bb_fbo) return;
    int w = 0, h = 0;
    uint32_t rt = clear_rt;
    uint32_t argb = clear_argb;
    if (!bind_rt(rt, &w, &h)) return;
    clear_pending = 0;
    clear_bound_color(w, h, argb);
}

static void reset_batch(void)
{
    batch_open = 0;
    batch_vcount = 0;
    batch_icount = 0;
    slot_count = 0;
    batch_kind = 0;
}

static void ring_unmap(void)
{
    if (!ring_ptr) return;
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glUnmapBuffer(GL_ARRAY_BUFFER);
    ring_ptr = NULL;
}

static void ring_orphan(void)
{
    ring_unmap();
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, GSR_RING_BYTES, NULL, GL_STREAM_DRAW);
    ring_used = 0;
    ring_storage = 1;
    ring_stored_epoch = ring_epoch;
    ring_fresh = 1;
}

static int ring_map_from(uint32_t from)
{
    if (ring_ptr) return 1;
    if (from >= GSR_RING_BYTES) return 0;
    GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT;
    GLintptr off;
    GLsizeiptr len;
    if (ring_fresh) {
        flags |= GL_MAP_INVALIDATE_BUFFER_BIT;
        off = 0;
        len = GSR_RING_BYTES;
    } else {
        flags |= GL_MAP_INVALIDATE_RANGE_BIT;
        off = (GLintptr)from;
        len = (GLsizeiptr)GSR_RING_BYTES - off;
    }
    if (len <= 0) return 0;
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    void *p = glMapBufferRange(GL_ARRAY_BUFFER, off, len, flags);
    if (!p) {
        while (glGetError() != GL_NO_ERROR) {}
        ring_mode = 1;
        static int once;
        if (!once++) void_log("[gsr] map ring failed, using subdata");
        return 0;
    }
    ring_ptr = (uint8_t *)p;
    ring_map_off = (uint32_t)off;
    ring_fresh = 0;
    return 1;
}

static int ring_bytes_fit(uint32_t n)
{
    if (!ring_mode) return 1;
    uint32_t bytes = n * (uint32_t)sizeof(gsr_gpu_vert);
    uint32_t at = batch_vcount ? ring_used : (ring_used + (GSR_BATCH_ALIGN - 1u)) & ~(GSR_BATCH_ALIGN - 1u);
    return at + bytes <= GSR_RING_BYTES;
}

static void wait_slot_fences(void)
{
    EGLContext cur = eglGetCurrentContext();
    for (int i = 0; i < slot_count; ++i) {
        gsr_tex *t = tex_at(slot_id[i]);
        if (!t || !t->fence) continue;
        if (t->fence_ctx == cur) {
            glClientWaitSync(t->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            glDeleteSync(t->fence);
        }
        t->fence = 0;
    }
}

static void shadow_fixed(void)
{
    if (shadow_on && shad.ready && shad.fixed) return;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DITHER);
    glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    shad.fixed = 1;
}

static void shadow_viewport(int w, int h)
{
    if (shadow_on && shad.ready && shad.vp_w == w && shad.vp_h == h) return;
    glViewport(0, 0, w, h);
    shad.vp_w = w;
    shad.vp_h = h;
}

static void shadow_program(float w, float h)
{
    if (!(shadow_on && shad.ready && shad.program_name == program)) {
        glUseProgram(program);
        d3d_gl_forget_program();
        shad.program_name = program;
        shad.uni_w = -1.f;
        shad.filter_valid = 0;
    }
    if (!(shadow_on && shad.ready && shad.uni_w == w && shad.uni_h == h)) {
        glUniform2f(loc_rt, w, h);
        shad.uni_w = w;
        shad.uni_h = h;
    }
}

static void shadow_mask(void)
{
    int m = (int)(rs[GSR_RS_COLORWRITEENABLE] & 0xFu);
    if (shadow_on && shad.ready && shad.mask == m) return;
    glColorMask(m & 1 ? GL_TRUE : GL_FALSE, m & 2 ? GL_TRUE : GL_FALSE,
        m & 4 ? GL_TRUE : GL_FALSE, m & 8 ? GL_TRUE : GL_FALSE);
    shad.mask = m;
}

static void shadow_blend(void)
{
    if (!batch_key.blend) {
        if (!(shadow_on && shad.ready && shad.blend == 0)) {
            glDisable(GL_BLEND);
            shad.blend = 0;
        }
        return;
    }
    uint32_t src = batch_key.src, dst = batch_key.dst;
    uint32_t asrc = src, adst = dst;
    blend_pair(&src, &dst);
    if (batch_key.sep) {
        asrc = batch_key.src_a;
        adst = batch_key.dst_a;
        blend_pair(&asrc, &adst);
    } else {
        asrc = src;
        adst = dst;
    }
    GLenum s = blend_factor(src, 0);
    GLenum d = blend_factor(dst, 0);
    GLenum sa = blend_factor(asrc, 1);
    GLenum da = blend_factor(adst, 1);
    GLenum eq = blend_equation(batch_key.op);
    GLenum eqa = batch_key.sep ? blend_equation(batch_key.op_a) : eq;
    uint32_t bf = rs[GSR_RS_BLENDFACTOR];
    int known = shadow_on && shad.ready && shad.blend == 1;
    if (!known) glEnable(GL_BLEND);
    if (!known || shad.bs != s || shad.bd != d || shad.bsa != sa || shad.bda != da) {
        glBlendFuncSeparate(s, d, sa, da);
        shad.bs = s;
        shad.bd = d;
        shad.bsa = sa;
        shad.bda = da;
    }
    if (!known || shad.eq != eq || shad.eqa != eqa) {
        glBlendEquationSeparate(eq, eqa);
        shad.eq = eq;
        shad.eqa = eqa;
    }
    if (!known || shad.blend_color != bf) {
        glBlendColor(((bf >> 16) & 255) / 255.f, ((bf >> 8) & 255) / 255.f,
            (bf & 255) / 255.f, ((bf >> 24) & 255) / 255.f);
        shad.blend_color = bf;
    }
    shad.blend = 1;
}

/* VOID_GSR_CENSUS=1. Off unless that exact value is set. glGet runs only here.
 * A full per-draw log would be larger than the frame, so this records traps
 * (stale GL blend vs shad, missing-texture fallback, translucent tex drawn
 * with blend off or ONE/ZERO, opaque tex drawn SRCALPHA/INVSRCALPHA) and a
 * blend histogram once a second. */
static int census_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *env = getenv("VOID_GSR_CENSUS");
        on = env && env[0] == '1' && env[1] == 0;
        if (on) void_log("[gsr] census on");
    }
    return on;
}

static uint32_t census_hist_key[16];
static uint32_t census_hist_n[16];
static uint32_t census_win_stale, census_win_fb, census_win_alpha_off, census_win_opaque_inv;
static uint32_t census_frame_n;

static void census_bucket(void)
{
    uint32_t key = (batch_key.blend << 24) | ((batch_key.src & 255u) << 16) |
        ((batch_key.dst & 255u) << 8) | (batch_key.op & 255u);
    for (int i = 0; i < 16; ++i) {
        if (!census_hist_n[i]) {
            census_hist_key[i] = key;
            census_hist_n[i] = 1;
            return;
        }
        if (census_hist_key[i] == key) {
            census_hist_n[i]++;
            return;
        }
    }
}

static void census_draw(void)
{
    if (!census_on()) return;
    GLboolean en = glIsEnabled(GL_BLEND);
    GLint src = 0, dst = 0, srca = 0, dsta = 0, eq = 0;
    glGetIntegerv(GL_BLEND_SRC_RGB, &src);
    glGetIntegerv(GL_BLEND_DST_RGB, &dst);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &srca);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &dsta);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &eq);
    int stale = 0;
    if (batch_key.blend) {
        if (!en || src != (GLint)shad.bs || dst != (GLint)shad.bd ||
            srca != (GLint)shad.bsa || dsta != (GLint)shad.bda || eq != (GLint)shad.eq)
            stale = 1;
    } else if (en) {
        stale = 1;
    }
    if (stale) census_win_stale++;
    static int stale_lines;
    if (stale && stale_lines < 24) {
        ++stale_lines;
        void_log("[gsr] census stale en %d gl %x/%x/%x/%x shad %x/%x key blend %u src %u dst %u op %u rt %u",
            en ? 1 : 0, (unsigned)src, (unsigned)dst, (unsigned)srca, (unsigned)dsta,
            (unsigned)shad.bs, (unsigned)shad.bd,
            batch_key.blend, batch_key.src, batch_key.dst, batch_key.op, batch_key.rt);
    }
    static int fb_lines, alpha_lines, opaque_lines;
    for (int i = 0; i < slot_count; ++i) {
        int fb = slot_name[i] == fallback_tex && slot_id[i] != 0;
        gsr_tex *t = tex_at(slot_id[i]);
        int alpha = t ? t->alpha_used : 0;
        int blend_off = !batch_key.blend ||
            (batch_key.src == GSR_BLEND_ONE && batch_key.dst == GSR_BLEND_ZERO);
        int alpha_bad = t && alpha && blend_off;
        int opaque_inv = t && !alpha && batch_key.blend &&
            batch_key.src == GSR_BLEND_SRCALPHA && batch_key.dst == GSR_BLEND_INVSRCALPHA;
        if (fb) census_win_fb++;
        if (alpha_bad) census_win_alpha_off++;
        if (opaque_inv) census_win_opaque_inv++;
        int log_it = 0;
        if (fb && fb_lines < 8) { ++fb_lines; log_it = 1; }
        if (alpha_bad && alpha_lines < 40) { ++alpha_lines; log_it = 1; }
        if (opaque_inv && opaque_lines < 24) { ++opaque_lines; log_it = 1; }
        if (!log_it) continue;
        void_log("[gsr] census draw tex %u fmt %u %dx%d alpha %d fb %d blend %u src %u dst %u op %u "
            "at %u func %u ref %u cop %u aop %u carg %u/%u aarg %u/%u rt %u prog %u",
            slot_id[i], t ? t->format : 0u, t ? t->w : 0, t ? t->h : 0, alpha, fb ? 1 : 0,
            batch_key.blend, batch_key.src, batch_key.dst, batch_key.op,
            rs[GSR_RS_ALPHATESTENABLE], rs[GSR_RS_ALPHAFUNC], rs[GSR_RS_ALPHAREF],
            tss[0][1], tss[0][4], tss[0][2], tss[0][3], tss[0][5], tss[0][6],
            batch_key.rt, (unsigned)program);
    }
    census_bucket();
}

static void census_frame(void)
{
    if (!census_on()) return;
    ++census_frame_n;
    if ((census_frame_n % 40u) != 0) return;
    static int lines;
    if (lines >= 90) return;
    ++lines;
    char buf[320];
    int p = snprintf(buf, sizeof buf, "[gsr] census hist frame %u stale %u fb %u alpha_off %u opaque_inv %u",
        census_frame_n, census_win_stale, census_win_fb, census_win_alpha_off, census_win_opaque_inv);
    for (int i = 0; i < 16 && census_hist_n[i] && p < (int)sizeof buf - 28; ++i) {
        uint32_t k = census_hist_key[i];
        p += snprintf(buf + p, sizeof buf - (size_t)p, " %u:%u/%u/%u=%u",
            k >> 24, (k >> 16) & 255u, (k >> 8) & 255u, k & 255u, census_hist_n[i]);
    }
    void_log("%s", buf);
    memset(census_hist_key, 0, sizeof census_hist_key);
    memset(census_hist_n, 0, sizeof census_hist_n);
    census_win_stale = census_win_fb = census_win_alpha_off = census_win_opaque_inv = 0;
}

static void shadow_slots(void)
{
    for (int i = 0; i < slot_count; ++i) {
        if (!(shadow_on && shad.ready && shad.tex[i] == slot_name[i])) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, slot_name[i]);
            shad.tex[i] = slot_name[i];
        }
        if (!(shadow_on && shad.ready && shad.samp[i] == slot_samp[i])) {
            glBindSampler((GLuint)i, slot_samp[i]);
            shad.samp[i] = slot_samp[i];
        }
    }
}

static void draw_batch(void)
{
    if (!batch_vcount) { reset_batch(); return; }
    /* A loader flush must not throw away quads the draw thread has not issued. */
    if (render_locked && !on_render_thread()) return;
    if (ring_ptr) ring_unmap();
    if (!ensure_gl(1)) { reset_batch(); return; }
    log_ctx("flush");
    int w = 0, h = 0;
    if (!bind_rt(batch_key.rt, &w, &h)) { reset_batch(); return; }
    wait_slot_fences();
    uint32_t byte_off = 0;
    if (!ring_mode) {
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        /* Orphaning replaces storage on the same VBO. The VAO still
         * references that buffer with the same attribute layout. */
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(batch_vcount * sizeof(gsr_gpu_vert)), batch_verts, GL_STREAM_DRAW);
    } else if (ring_mode == 1) {
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)batch_ring_at,
            (GLsizeiptr)(batch_vcount * sizeof(gsr_gpu_vert)), batch_verts);
        byte_off = batch_ring_at;
    } else {
        byte_off = batch_ring_at;
    }
    int quads = batch_kind == 1 && quad_ibo && (batch_vcount % 4u) == 0;
    GLsizei count;
    GLuint elem;
    if (quads) {
        count = (GLsizei)((batch_vcount / 4u) * 6u);
        elem = quad_ibo;
    } else {
        if (batch_kind == 1) {
            batch_icount = 0;
            for (uint32_t q = 0; q < batch_vcount / 4u; ++q) {
                uint32_t b = q * 4u;
                batch_index[batch_icount++] = (uint16_t)b;
                batch_index[batch_icount++] = (uint16_t)(b + 1u);
                batch_index[batch_icount++] = (uint16_t)(b + 2u);
                batch_index[batch_icount++] = (uint16_t)(b + 2u);
                batch_index[batch_icount++] = (uint16_t)(b + 1u);
                batch_index[batch_icount++] = (uint16_t)(b + 3u);
            }
        }
        if (!dyn_ibo) glGenBuffers(1, &dyn_ibo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, dyn_ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(batch_icount * sizeof(uint16_t)), batch_index, GL_STREAM_DRAW);
        count = (GLsizei)batch_icount;
        elem = dyn_ibo;
        shad.elem = 0;
    }
    if (!(shadow_on && shad.ready && shad.vao_name == vao)) {
        glBindVertexArray(vao);
        shad.vao_name = vao;
    }
    bind_batch_attribs(byte_off);
    if (!(shadow_on && shad.ready && shad.elem == elem)) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elem);
        shad.elem = elem;
    }
    shadow_fixed();
    shadow_viewport(w, h);
    shadow_program((float)w, (float)h);
    if (!shad.ready || !shad.filter_valid || shad.filter.mode != batch_key.filter.mode) {
        glUniform1i(loc_filter, (GLint)batch_key.filter.mode);
    }
    if (batch_key.filter.mode && (!shad.ready || !shad.filter_valid ||
            !shad.filter.mode || memcmp(&shad.filter, &batch_key.filter, sizeof shad.filter))) {
        glUniform4fv(loc_filter_blend, 1, batch_key.filter.blend);
        glUniform4fv(loc_filter_diffuse, 1, batch_key.filter.diffuse);
    }
    shad.filter = batch_key.filter;
    shad.filter_valid = 1;
    shadow_slots();
    shadow_mask();
    shadow_blend();
    census_draw();
    if (count > 0) glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_SHORT, 0);
    ++stats.gl_draws;
    note_gl("draw");
    ++stats.batches;
    if (batch_key.rt == GSR_BACKBUFFER) ++stats_bb_flush;
    else ++stats_rt_flush;
    shad.ready = 1;
    reset_batch();
}

static int ensure_color_fbo(gsr_tex *t)
{
    if (!t || !t->name) return 0;
    if (t->format == GSR_FMT_DXT1 || t->format == GSR_FMT_DXT5) return 0;
    if (t->fbo) return 1;
    if (render_ctx != EGL_NO_CONTEXT && eglGetCurrentContext() != render_ctx) return 0;
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->name, 0);
    GLenum draw = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &draw);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        static int logged;
        if (!logged++) void_log("[gsr] blit FBO incomplete fmt %u %dx%d", t->format, t->w, t->h);
        glDeleteFramebuffers(1, &fbo);
        shad.fbo = 0;
        shad.ready = 0;
        return 0;
    }
    t->fbo = fbo;
    ++fbo_live;
    shad.fbo = fbo;
    return 1;
}

static void clamp_rect(int r[4], int w, int h)
{
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    if (r[0] < 0) r[0] = 0;
    if (r[1] < 0) r[1] = 0;
    if (r[2] > w) r[2] = w;
    if (r[3] > h) r[3] = h;
    if (r[0] > r[2]) r[0] = r[2];
    if (r[1] > r[3]) r[1] = r[3];
}

/* Color-texture y=0 is the D3D top (the vertex shader negates Y, and present
 * flips on the way to the window). A same-orientation blit keeps a sampled
 * TV texture upright. */
static int blit_now(int src_bb, uint32_t src_id, const int sr_in[4], uint32_t dst_id, const int dr_in[4], uint32_t filter)
{
    if (!ensure_gl(1)) {
        static int once;
        if (!once++) void_log("[gsr] blit skipped, no render context");
        return 0;
    }
    gsr_tex *dst = tex_at(dst_id);
    if (!dst || !ensure_color_fbo(dst)) {
        static int once;
        if (!once++) void_log("[gsr] blit skipped, dest %u", dst_id);
        return 0;
    }
    GLuint src_fbo = 0;
    int sw = 0, sh = 0;
    if (src_bb) {
        if (!bb_fbo || bb_w <= 0 || bb_h <= 0) {
            static int once;
            if (!once++) void_log("[gsr] blit skipped, back buffer not set");
            return 0;
        }
        src_fbo = bb_fbo;
        sw = bb_w;
        sh = bb_h;
    } else {
        gsr_tex *src = tex_at(src_id);
        if (!src || !ensure_color_fbo(src)) return 0;
        if (src->fbo == dst->fbo) return 1;
        src_fbo = src->fbo;
        sw = src->w;
        sh = src->h;
    }
    int sr[4] = { sr_in[0], sr_in[1], sr_in[2], sr_in[3] };
    int dr[4] = { dr_in[0], dr_in[1], dr_in[2], dr_in[3] };
    clamp_rect(sr, sw, sh);
    clamp_rect(dr, dst->w, dst->h);
    if (sr[2] <= sr[0] || sr[3] <= sr[1] || dr[2] <= dr[0] || dr[3] <= dr[1]) return 1;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src_fbo);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dst->fbo);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBlitFramebuffer(sr[0], sr[1], sr[2], sr[3], dr[0], dr[1], dr[2], dr[3],
        GL_COLOR_BUFFER_BIT, filter >= 2u ? GL_LINEAR : GL_NEAREST);
    /* Leave the draw target on the back buffer. shad.ready 0 makes the next
     * batch rebind the FBO, scissor and color mask. */
    glBindFramebuffer(GL_FRAMEBUFFER, bb_fbo);
    shad.ready = 0;
    shad.fbo = 0;
    static int logged;
    if (!logged++) void_log("[gsr] StretchRect %d,%d,%d,%d -> %u %d,%d,%d,%d",
        sr[0], sr[1], sr[2], sr[3], dst_id, dr[0], dr[1], dr[2], dr[3]);
    return 1;
}

typedef struct {
    int src_bb;
    uint32_t src_id, dst_id, filter;
    int sr[4], dr[4];
} pending_blit;

static pending_blit blit_q[8];
static int blit_n;

static int blit_queue(int src_bb, uint32_t src_id, const int sr[4], uint32_t dst_id, const int dr[4], uint32_t filter)
{
    for (int i = 0; i < blit_n; ++i) {
        if (blit_q[i].dst_id != dst_id) continue;
        blit_q[i].src_bb = src_bb;
        blit_q[i].src_id = src_id;
        blit_q[i].filter = filter;
        memcpy(blit_q[i].sr, sr, sizeof blit_q[i].sr);
        memcpy(blit_q[i].dr, dr, sizeof blit_q[i].dr);
        return 1;
    }
    if (blit_n >= 8) {
        memmove(&blit_q[0], &blit_q[1], 7 * sizeof blit_q[0]);
        blit_n = 7;
    }
    pending_blit *b = &blit_q[blit_n++];
    b->src_bb = src_bb;
    b->src_id = src_id;
    b->dst_id = dst_id;
    b->filter = filter;
    memcpy(b->sr, sr, sizeof b->sr);
    memcpy(b->dr, dr, sizeof b->dr);
    return 1;
}

static void replay_blits(void)
{
    if (!blit_n || !on_render_thread()) return;
    pending_blit local[8];
    int n = blit_n;
    memcpy(local, blit_q, (size_t)n * sizeof local[0]);
    blit_n = 0;
    for (int i = 0; i < n; ++i)
        blit_now(local[i].src_bb, local[i].src_id, local[i].sr, local[i].dst_id, local[i].dr, local[i].filter);
}

static void flush_locked(void)
{
    drain_uploads();
    draw_batch();
    replay_blits();
}

int gsr_blit(int src_bb, uint32_t src_id, const int sr[4], uint32_t dst_id, const int dr[4], uint32_t filter)
{
    if (!sr || !dr || !dst_id) return 0;
    gsr_lock();
    if (!on_render_thread()) {
        static int logged;
        if (!logged++) void_log("[gsr] StretchRect deferred tid %d", (int)gettid());
        int ok = blit_queue(src_bb, src_id, sr, dst_id, dr, filter);
        gsr_unlock();
        return ok;
    }
    flush_locked();
    int ok = blit_now(src_bb, src_id, sr, dst_id, dr, filter);
    if (!ok) {
        static int logged;
        if (!logged++) void_log("[gsr] blit skipped, no render context");
    }
    gsr_unlock();
    return ok;
}

void gsr_flush(void)
{
    gsr_lock();
    flush_locked();
    gsr_unlock();
}

/* Present and the menu overlay draw with raw GL between frames. Unbind the
 * batch VAO so their attribute setup lands on the default VAO, and drop the
 * state shadow so the next batch re-binds everything it relies on. */
void gsr_release_gl_state(void)
{
    gsr_lock();
    glBindVertexArray(0);
    shad.ready = 0;
    gsr_unlock();
}

void gsr_end_frame(void)
{
    gsr_lock();
    if (batch_vcount) draw_batch();
    replay_blits();
    census_frame();
    ring_epoch++;
    shad.ready = 0;
    /* Presentation and overlays can use the currently bound VAO. */
    shad.attr_set = 0;
    need_sync = 1;
    gsr_unlock();
}

void gsr_clear(uint32_t flags, uint32_t argb, float z, uint32_t stencil)
{
    (void)z;
    (void)stencil;
    gsr_lock();
    ensure_state();
    flush_locked();
    if (flags & (GSR_CLEAR_ZBUFFER | GSR_CLEAR_STENCIL)) {
        static int once;
        if (!once++) void_log("[gsr] clear z/stencil has no buffer");
    }
    if (!(flags & GSR_CLEAR_TARGET) || !ensure_gl(0)) {
        if (flags & GSR_CLEAR_TARGET) {
            clear_pending = 1;
            clear_argb = argb;
            clear_rt = current_rt;
        }
        gsr_unlock();
        return;
    }
    int w = 0, h = 0;
    if (!bind_rt(current_rt, &w, &h)) { gsr_unlock(); return; }
    clear_bound_color(w, h, argb);
    gsr_unlock();
}

static int sampler_id(uint32_t stage)
{
    int point = ss[stage][GSR_SAMP_MINFILTER] == GSR_FILTER_POINT &&
        ss[stage][GSR_SAMP_MAGFILTER] == GSR_FILTER_POINT;
    int wrap = ss[stage][GSR_SAMP_ADDRESSU] == GSR_ADDR_WRAP;
    if (point && wrap) return SAMP_POINT_WRAP;
    if (point) return SAMP_POINT_CLAMP;
    if (wrap) return SAMP_LINEAR_WRAP;
    return SAMP_LINEAR_CLAMP;
}

static int take_slot(uint32_t tex_id)
{
    GLuint name = fallback_tex;
    gsr_tex *t = tex_at(tex_id);
    if (tex_id && t) name = t->name;
    else if (tex_id) {
        static int once;
        if (!once++) void_log("[gsr] missing texture %u", tex_id);
    }
    GLuint samp = samplers[sampler_id(0)];
    for (int i = 0; i < slot_count; ++i)
        if (slot_name[i] == name && slot_samp[i] == samp) return i;
    if (slot_count >= slot_limit) return -1;
    /* Keep the requested id when the texture is already gone so the census
     * can name the missing draw. tex_at() is null for that id. */
    slot_id[slot_count] = tex_id;
    slot_name[slot_count] = name;
    slot_samp[slot_count] = samp;
    return slot_count++;
}

static void write_vert(gsr_gpu_vert *o, const uint8_t *src, uint32_t stride, float slot, float at_on, float at_ref)
{
    if (stride >= 28) {
        memcpy(o, src, 28);
    } else {
        memset(o, 0, 28);
        if (stride) memcpy(o, src, stride);
    }
    o->slot = slot;
    o->at_on = at_on;
    o->at_ref = at_ref;
}

static void push_index(uint32_t a, uint32_t b, uint32_t c)
{
    batch_index[batch_icount++] = (uint16_t)a;
    batch_index[batch_icount++] = (uint16_t)b;
    batch_index[batch_icount++] = (uint16_t)c;
}

static void make_room(int kind, uint32_t n, uint32_t add_i)
{
    gsr_key key = capture_key();
    int different = batch_open && (key_diff(batch_key, key) || (batch_kind && batch_kind != kind));
    int full = batch_vcount + n > GSR_MAX_VERTS || (kind == 2 && batch_icount + add_i > GSR_MAX_INDEX);
    int ring_bad = ring_mode && batch_vcount && (ring_stored_epoch != ring_epoch || !ring_bytes_fit(n));
    if (batch_vcount && (different || full || ring_bad)) flush_locked();
    if (ring_mode && (!ring_storage || ring_stored_epoch != ring_epoch || !ring_bytes_fit(n))) ring_orphan();
    if (!batch_open || !batch_vcount) {
        batch_key = key;
        batch_open = 1;
    }
    batch_kind = kind;
}

static int take_slot_or_flush(int kind, uint32_t n)
{
    int slot = take_slot(stage_tex[0]);
    if (slot >= 0) return slot;
    flush_locked();
    if (ring_mode && !ring_bytes_fit(n)) ring_orphan();
    batch_key = capture_key();
    batch_open = 1;
    batch_kind = kind;
    return take_slot(stage_tex[0]);
}

static gsr_gpu_vert *commit_verts(uint32_t n)
{
    uint32_t bytes = n * (uint32_t)sizeof(gsr_gpu_vert);
    if (!ring_mode) {
        if (batch_vcount + n > GSR_MAX_VERTS) return NULL;
        gsr_gpu_vert *p = batch_verts + batch_vcount;
        batch_vcount += n;
        return p;
    }
    uint32_t at = batch_vcount ? ring_used : (ring_used + (GSR_BATCH_ALIGN - 1u)) & ~(GSR_BATCH_ALIGN - 1u);
    if (at + bytes > GSR_RING_BYTES) return NULL;
    if (!batch_vcount) batch_ring_at = at;
    gsr_gpu_vert *p = NULL;
    if (ring_mode == 2 && ring_map_from(at) && ring_ptr)
        p = (gsr_gpu_vert *)(ring_ptr + (at - ring_map_off));
    if (!p) p = batch_verts + batch_vcount;
    ring_used = at + bytes;
    batch_vcount += n;
    return p;
}

static void write_line(gsr_gpu_vert *o, const uint8_t *a, const uint8_t *b, uint32_t stride,
    float slot, float at_on, float at_ref)
{
    write_vert(o, a, stride, slot, at_on, at_ref);
    write_vert(o + 1, a, stride, slot, at_on, at_ref);
    write_vert(o + 2, b, stride, slot, at_on, at_ref);
    write_vert(o + 3, b, stride, slot, at_on, at_ref);
    float x0 = o[0].x, y0 = o[0].y, x1 = o[2].x, y1 = o[2].y;
    float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
    float nx, ny;
    if (len < 1e-3f) { nx = 0.5f; ny = 0.f; }
    else { nx = -dy / len * 0.5f; ny = dx / len * 0.5f; }
    o[0].x = x0 + nx; o[0].y = y0 + ny;
    o[1].x = x0 - nx; o[1].y = y0 - ny;
    o[2].x = x1 + nx; o[2].y = y1 + ny;
    o[3].x = x1 - nx; o[3].y = y1 - ny;
}

void gsr_draw_up(uint32_t d3dprim, uint32_t primcount, const void *verts, uint32_t stride)
{
    gsr_lock();
    ensure_state();
    if (!verts || !primcount || stride < 20) {
        void_log("[gsr] draw rejected prim %u count %u stride %u", d3dprim, primcount, stride);
        gsr_unlock();
        return;
    }
    uint32_t vcount, icount;
    int kind;
    if (d3dprim == GSR_PT_LINELIST) {
        vcount = primcount * 4;
        icount = primcount * 6;
        kind = 2;
    } else if (d3dprim == GSR_PT_TRIANGLELIST) {
        vcount = primcount * 3;
        icount = vcount;
        kind = 2;
    } else if (d3dprim == GSR_PT_TRIANGLESTRIP && primcount == 2) {
        vcount = 4;
        icount = 0;
        kind = 1;
    } else if (d3dprim == GSR_PT_TRIANGLESTRIP || d3dprim == GSR_PT_TRIANGLEFAN) {
        vcount = primcount + 2;
        icount = primcount * 3;
        kind = 2;
    } else {
        void_log("[gsr] primitive %u is not supported", d3dprim);
        gsr_unlock();
        return;
    }
    if (primcount > 0x100000u || vcount > GSR_MAX_VERTS || icount > GSR_MAX_INDEX) {
        void_log("[gsr] draw %u verts exceeds the batch", vcount);
        gsr_unlock();
        return;
    }
    if (!ensure_gl(1)) { gsr_unlock(); return; }
    drain_uploads();
    make_room(kind, vcount, icount);
    int slot = take_slot_or_flush(kind, vcount);
    if (slot < 0) { gsr_unlock(); return; }
    uint32_t base_v = batch_vcount;
    gsr_gpu_vert *o = commit_verts(vcount);
    if (!o) {
        void_log("[gsr] draw %u verts exceeds the ring", vcount);
        gsr_unlock();
        return;
    }
    float at_on = (rs[GSR_RS_ALPHATESTENABLE] && rs[GSR_RS_ALPHAFUNC] == GSR_CMP_GREATEREQUAL) ? 1.f : 0.f;
    float at_ref = (float)(rs[GSR_RS_ALPHAREF] & 255);
    const uint8_t *base = verts;
    float fslot = (float)slot;
    if (d3dprim == GSR_PT_LINELIST) {
        for (uint32_t i = 0; i < primcount; ++i) {
            const uint8_t *a = base + (size_t)i * 2 * stride;
            write_line(o + i * 4, a, a + stride, stride, fslot, at_on, at_ref);
            uint32_t b = base_v + i * 4;
            push_index(b, b + 2, b + 1);
            push_index(b + 1, b + 2, b + 3);
        }
    } else if (kind == 1) {
        for (uint32_t i = 0; i < 4; ++i) write_vert(o + i, base + (size_t)i * stride, stride, fslot, at_on, at_ref);
    } else {
        for (uint32_t i = 0; i < vcount; ++i) write_vert(o + i, base + (size_t)i * stride, stride, fslot, at_on, at_ref);
        if (d3dprim == GSR_PT_TRIANGLELIST) {
            for (uint32_t i = 0; i < primcount; ++i)
                push_index(base_v + i * 3, base_v + i * 3 + 1, base_v + i * 3 + 2);
        } else if (d3dprim == GSR_PT_TRIANGLEFAN) {
            for (uint32_t i = 0; i < primcount; ++i)
                push_index(base_v, base_v + i + 1, base_v + i + 2);
        } else {
            for (uint32_t i = 0; i < primcount; ++i) {
                uint32_t a = base_v + i, b = a + 1, c = a + 2;
                if (i & 1) push_index(b, a, c);
                else push_index(a, b, c);
            }
        }
    }
    ++stats.draws;
    if (no_batch) flush_locked();
    gsr_unlock();
}

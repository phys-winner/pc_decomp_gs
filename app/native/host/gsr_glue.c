/* Poison handle cells and the native bodies the lifter calls.
 * g_gsr_native stays 1. VOID_GSR=0 and VOID_D3D_LEGACY=1 do not select a renderer. */
#include "gsr_glue.h"
#include "d3d9_internal.h"
#include "gsr.h"
#include "effect_data.h"
#include "grief_audio.h"
#include "../../../generated/game-x86/recomp_funcs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IF_DEVICE 0
#define IF_D3D9 1
#define IF_SWAP 2
#define IF_TEX 3
#define IF_CUBE 4
#define IF_SURF 6
#define IF_DECL 9
#define IF_EFFECT 12
#define IF_POOL 13
#define MAX_CELLS 4096
#define E_FAIL_ 0x80004005u
#define D3DXERR_INVALIDDATA_ 0x88760B59u
#define D3DERR_INVALIDCALL_ 0x8876086Cu

int g_gsr_native;
static int trap_fatal;
static int on_backbuffer = 1;
static uint32_t trap_total, serviced_total, gsr_frame_n;
static struct { int iface; uint32_t off, caller; } serviced_sites[96];
static int serviced_nsites;
static uint32_t bb_guest, ds_guest, bound_ps, bound_mode, shader_device;
typedef struct {
    gsr_saved_state state;
    gsr_state_mask mask;
    uint32_t ps;
    float constants[224][4];
    uint8_t constant_mask[224];
    int captured_filter;
} native_stateblock;
static native_stateblock recorded_state;
static int recording_state;
static void gsr_dev_stateblock(int slot);
static void gsr_block_slot(int slot);
static void gsr_dev_get_ps(void);
static void gsr_dev_reset(void);
static void gsr_dev_create_ps(void);
static void gsr_dev_get_psc_f(void);
static float ps_constants[224][4];

typedef struct gsr_cell {
    int live, iface, refs, pinned, rt, depth, owns_tex, warned;
    uint32_t guest, gsr_id, format, usage;
    int w, h, parent;
    int lock_pitch;
    uint32_t lock_guest;
    /* Level-0 surface from GetSurfaceLevel. Pinned, one per texture, so a
     * capture that calls the method twice and releases once does not leak. */
    uint32_t surf_guest;
    void *host;
} gsr_cell;

static gsr_cell cells[MAX_CELLS];
static gsr_cell *cell_from(uint32_t guest);
static d3d_device dummy_dev;
static d3d_surface dummy_bb, dummy_off;
static d3d_texture dummy_tex;

extern uint32_t gsr_shader_semantics_body(void);
extern uint32_t gsr_shader_samplers_body(void);
extern void *gsr_fx_build(uint32_t device, uint32_t src, uint32_t size, uint32_t pool);
extern void gsr_fx_free(void *effect);
extern void gsr_fx_use(void *effect);
extern void gsr_fx_call_raw(int slot);
static void gsr_dev_stretch(void);
extern int void_grief_quad_adjust(const d3d_device *dev, const void *vertices, uint32_t stride, uint8_t out[112]);
extern int void_grief_menu_suppress_item(const void *vertices, uint32_t stride);
extern void void_grief_render_size(uint32_t *width, uint32_t *height);
extern void void_input_set_screen_size(int w, int h);
extern void void_input_screen_size(int *w, int *h);
extern uint32_t void_gsr_caller(const void *pc);
extern int void_cs_try_enter(uint32_t cs);
extern void void_cs_leave(uint32_t cs);
extern uint32_t void_window_long(uint32_t hwnd, int32_t index);
extern void d3d_fill_caps(uint32_t out);
extern void gsr_poison_init(void);
extern uint32_t gsr_poison_vtable(int iface);
extern int gsr_image_level0(const uint8_t *data, uint32_t size, int *w, int *h, int *bgra,
    uint32_t *compressed_internal, const void **bits, uint32_t *nbytes, void **owned);

static const char *iface_names[] = {
    "IDirect3DDevice9", "IDirect3D9", "IDirect3DSwapChain9", "IDirect3DTexture9",
    "IDirect3DCubeTexture9", "IDirect3DVolumeTexture9", "IDirect3DSurface9",
    "IDirect3DVertexBuffer9", "IDirect3DIndexBuffer9", "IDirect3DVertexDeclaration9",
    "IDirect3DVertexShader9", "IDirect3DPixelShader9", "ID3DXEffect", "ID3DXEffectPool",
    "IDirect3DStateBlock9", "IDirect3DQuery9"
};

static void pop(uint32_t hr, int nargs)
{
    g_eax = hr;
    g_esp += 4u + 4u * (uint32_t)nargs;
}

uint32_t gsr_trap_total(void) { return trap_total; }

/* Calls the trap body handled instead of failing. The first hit of each
 * (interface, slot, caller) is logged immediately so a serviced count with
 * no TRAP line is still visible. */
static void remember_serviced(int iface, uint32_t offset, const void *pc)
{
    ++serviced_total;
    uint32_t caller = void_gsr_caller(pc);
    for (int i = 0; i < serviced_nsites; ++i)
        if (serviced_sites[i].iface == iface && serviced_sites[i].off == offset &&
            serviced_sites[i].caller == caller) return;
    if (serviced_nsites >= 96) return;
    serviced_sites[serviced_nsites].iface = iface;
    serviced_sites[serviced_nsites].off = offset;
    serviced_sites[serviced_nsites].caller = caller;
    ++serviced_nsites;
    const char *name = (iface >= 0 && iface < 16) ? iface_names[iface] : "iface";
    void_log("[gsr] SERVICED %s+0x%02X from %08X", name, offset, caller);
}

void gsr_trap(int iface, uint32_t offset, int nargs, const void *pc)
{
    /* IUnknown is slot 0/1/2 on every interface. Texture Release from code the
     * lifter did not hook still has to free the gsr texture, and a serviced
     * call is not a trap. */
    if (offset == 0) { gsr_cell_qi(); return; }
    if (offset == 4) { gsr_cell_addref_hook(); return; }
    if (offset == 8) { gsr_cell_release_hook(); return; }
    /* TV capture (grief_tv.c) calls these through the poison vtable. The
     * caller is the lifter dummy 0xDEAD0000, so the sites were not hooked.
     * Return before either counter: the frame line must stay traps 0 serviced 0. */
    if (iface == IF_DEVICE && offset == 0x48) {
        static int once;
        if (!once++) void_log("[gsr] native IDirect3DDevice9+0x48");
        gsr_dev_get_backbuffer();
        return;
    }
    if (iface == IF_DEVICE && offset == 0x88) {
        static int once;
        if (!once++) void_log("[gsr] native IDirect3DDevice9+0x88");
        gsr_dev_stretch();
        return;
    }
    if (iface == IF_SURF && offset == 0x30) {
        static int once;
        if (!once++) void_log("[gsr] native IDirect3DSurface9+0x30");
        gsr_surf_get_desc();
        return;
    }
    if (iface == IF_TEX && offset == 0x48) {
        static int once;
        if (!once++) void_log("[gsr] native IDirect3DTexture9+0x48");
        gsr_tex_get_surface();
        return;
    }
    /* Poison nargs are the COM slot counts. Service those before counting:
     * a hooked miss must not show up as [gsr] TRAP, and the pop is the real
     * stdcall count (the handler's), not an over-count from the lifter. */
    if (iface == IF_EFFECT) {
        gsr_cell *c = cell_from(ARG(0));
        if (c && c->host) {
            remember_serviced(iface, offset, pc);
            gsr_fx_slot((int)(offset / 4u), nargs);
            return;
        }
    }
    if (iface == 11) {
        if (offset == 12) { gsr_shader_get_device(); return; }
        if (offset == 16) { gsr_shader_get_function(); return; }
    }
    if (iface == 14) { gsr_block_slot((int)(offset / 4)); return; }
    if (iface == IF_DEVICE) {
        switch (offset) {
        case 0x40: gsr_dev_reset(); return;
        case 0xEC: case 0xF0: case 0xF4: gsr_dev_stateblock((int)(offset / 4)); return;
        case 0x1A8: gsr_dev_create_ps(); return;
        case 0x1B0: gsr_dev_get_ps(); return;
        case 0x1B8: gsr_dev_get_psc_f(); return;
        case 0x170: pop(0, 2); return; /* vertex shader, transformed FVF input */
        case 0x94: remember_serviced(iface, offset, pc); gsr_dev_set_rt(); return;
        case 0x9C: remember_serviced(iface, offset, pc); pop(0, 2); return; /* no depth buffer; the game only unbinds it at exit */
        case 0xA4: remember_serviced(iface, offset, pc); gsr_dev_begin(); return;
        case 0xA8: remember_serviced(iface, offset, pc); gsr_dev_end(); return;
        case 0xAC: remember_serviced(iface, offset, pc); gsr_dev_clear(); return;
        case 0xE4: remember_serviced(iface, offset, pc); gsr_dev_set_rs(); return;
        case 0xE8: remember_serviced(iface, offset, pc); gsr_dev_get_rs(); return;
        case 0x104: remember_serviced(iface, offset, pc); gsr_dev_set_texture(); return;
        case 0x10C: remember_serviced(iface, offset, pc); gsr_dev_set_tss(); return;
        case 0x110: remember_serviced(iface, offset, pc); gsr_dev_get_ss(); return;
        case 0x114: remember_serviced(iface, offset, pc); gsr_dev_set_ss(); return;
        case 0x14C: remember_serviced(iface, offset, pc); gsr_dev_draw_up(); return;
        case 0x158: remember_serviced(iface, offset, pc); gsr_dev_create_decl(); return;
        case 0x164: remember_serviced(iface, offset, pc); gsr_dev_set_fvf(); return;
        case 0x1AC: remember_serviced(iface, offset, pc); gsr_dev_set_ps(); return;
        case 0x1B4: remember_serviced(iface, offset, pc); gsr_dev_set_psc_f(); return;
        default: break;
        }
    }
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
        const char *name = (iface >= 0 && iface < 16) ? iface_names[iface] : "iface";
        void_log("[gsr] TRAP %s+0x%02X from %08X", name, offset, caller);
    }
    if (trap_fatal) void_fatal("[gsr] TRAP %s+0x%02X from %08X",
        (iface >= 0 && iface < 16) ? iface_names[iface] : "iface", offset, caller);
    pop(E_FAIL_, nargs);
}

uint32_t gsr_build_vtable(const char *iface, const void_fn *slots, int count)
{
    uint32_t vt = void_galloc((uint32_t)count * 4u);
    for (int i = 0; i < count; ++i) MEM32(vt + (uint32_t)i * 4u) = void_thunk(slots[i], iface);
    return vt;
}

void gsr_pop_ok(int nargs, const char *name)
{
    static const char *seen[128];
    static int nseen;
    int found = 0;
    for (int i = 0; i < nseen; ++i) if (seen[i] == name) found = 1;
    if (!found && nseen < 128) {
        seen[nseen++] = name;
        void_log("[gsr] %s", name);
    }
    pop(0, nargs);
}

void gsr_native_init(void)
{
    /* S5 dropped the legacy renderer. VOID_GSR=0 and VOID_D3D_LEGACY=1 are
     * ignored so an old env file cannot select COM objects that are not linked. */
    g_gsr_native = 1;
    const char *fatal = getenv("VOID_GSR_TRAP_FATAL");
    trap_fatal = fatal && fatal[0] == '1' && fatal[1] == 0;
    gsr_poison_init();
    void_log("[gsr] native mode");
}

static gsr_cell *cell_alloc(int iface)
{
    for (int i = 1; i < MAX_CELLS; ++i) {
        if (cells[i].live) continue;
        memset(&cells[i], 0, sizeof cells[i]);
        cells[i].live = 1;
        cells[i].iface = iface;
        cells[i].refs = 1;
        uint32_t guest = void_galloc(8);
        MEM32(guest) = iface == 11 ? gsr_pixel_shader_vtable() : gsr_poison_vtable(iface);
        MEM32(guest + 4) = (uint32_t)i;
        cells[i].guest = guest;
        return &cells[i];
    }
    void_log("[gsr] out of handle cells");
    return &cells[0];
}

static gsr_cell *cell_from(uint32_t guest)
{
    if (!guest || !void_vm_readable(guest, 8)) return NULL;
    uint32_t index = MEM32(guest + 4);
    if (!index || index >= MAX_CELLS) return NULL;
    gsr_cell *c = &cells[index];
    if (!c->live || c->guest != guest) return NULL;
    return c;
}

static uint32_t cell_release(gsr_cell *c)
{
    if (!c || !c->live) return 0;
    if (c->refs > 1) {
        --c->refs;
        return (uint32_t)c->refs;
    }
    if (c->pinned) return (uint32_t)c->refs;
    if ((c->iface == IF_TEX || c->iface == IF_CUBE) && c->surf_guest) {
        uint32_t sg = c->surf_guest;
        c->surf_guest = 0;
        gsr_cell *s = cell_from(sg);
        if (s && s->live) {
            s->pinned = 0;
            if (s->refs < 1) s->refs = 1;
            cell_release(s);
        }
    }
    c->refs = 0;
    if (c->owns_tex && c->gsr_id) gsr_tex_free(c->gsr_id);
    if (c->lock_guest) void_gfree(c->lock_guest);
    if (c->host && c->iface == 14) { native_stateblock *b = c->host; if (b->mask.filter) cell_release(cell_from(b->ps)); }
    if (c->host) { if (c->iface == IF_EFFECT) gsr_fx_free(c->host); else free(c->host); }
    c->live = 0;
    c->host = NULL;
    if (c->iface == 14) { void_gfree(c->guest); c->guest = 0; }
    return 0;
}

void gsr_cell_qi(void)
{
    gsr_cell *c = cell_from(ARG(0));
    uint32_t iid = ARG(1), out = ARG(2);
    if (!out || !void_vm_writable(out, 4)) { pop(D3DERR_INVALIDCALL_, 3); return; }
    MEM32(out) = 0;
    if (!c || !iid || !void_vm_readable(iid, 16)) { pop(E_FAIL_, 3); return; }
    if (c->iface == 11 && memcmp(GPTR(iid), IID_IUnknown, 16) &&
            memcmp(GPTR(iid), IID_IDirect3DPixelShader9, 16)) { pop(0x80004002u, 3); return; }
    ++c->refs;
    MEM32(out) = c->guest;
    pop(0, 3);
}

uint32_t gsr_pixel_shader_vtable(void)
{
    static uint32_t vtable;
    if (!vtable) {
        static const void_fn methods[] = {gsr_cell_qi, gsr_cell_addref_hook,
            gsr_cell_release_hook, gsr_shader_get_device, gsr_shader_get_function};
        vtable = gsr_build_vtable("IDirect3DPixelShader9", methods, 5);
    }
    return vtable;
}

void gsr_cell_addref_hook(void)
{
    gsr_cell *c = cell_from(ARG(0));
    if (c) ++c->refs;
    pop(c ? (uint32_t)c->refs : 0, 1);
}

void gsr_cell_release_hook(void)
{
    pop(cell_release(cell_from(ARG(0))), 1);
}

static uint32_t color_format(uint32_t format)
{
    if (format == GSR_FMT_A8R8G8B8 || format == GSR_FMT_X8R8G8B8 || format == GSR_FMT_A1R5G5B5) return format;
    return GSR_FMT_A8R8G8B8;
}

static gsr_cell *make_texture(int w, int h, uint32_t format, uint32_t usage, int cube)
{
    int depth = ((usage & 2u) != 0) || format == 75u;
    /* As the legacy device did: an 800x600 render-target texture backs the
     * widened scene, so it takes the wide render size of the back buffer. */
    if (!cube && !depth && (usage & 1u) && w == 800 && h == 600) {
        uint32_t ww = 800, hh = 600;
        void_grief_render_size(&ww, &hh);
        w = (int)ww;
        h = (int)hh;
    }
    gsr_cell *c = cell_alloc(cube ? IF_CUBE : (depth ? IF_SURF : IF_TEX));
    c->w = w > 0 ? w : 1;
    c->h = h > 0 ? h : 1;
    c->format = format ? format : GSR_FMT_A8R8G8B8;
    c->usage = usage;
    c->depth = depth;
    c->rt = !depth && (usage & 1u) != 0;
    if (!depth) {
        uint32_t id = gsr_tex_create(c->w, c->h, color_format(c->format), c->rt ? GSR_TEX_RENDERTARGET : 0);
        c->gsr_id = id;
        c->owns_tex = id != 0;
        if (!id) void_log("[gsr] texture %dx%d format %u has no GL storage", c->w, c->h, format);
    }
    if (cube) {
        static int logged;
        if (!logged++) void_log("[gsr] cubemap");
    }
    return c;
}

static int load_dds(const uint8_t *file, uint32_t size, int cube, uint32_t *guest)
{
    *guest = 0;
    int w = 0, h = 0, bgra = 0;
    uint32_t internal = 0, nbytes = 0;
    const void *bits = NULL;
    void *owned = NULL;
    if (!gsr_image_level0(file, size, &w, &h, &bgra, &internal, &bits, &nbytes, &owned)) return 0;
    gsr_cell *c = make_texture(w, h, GSR_FMT_A8R8G8B8, 0, cube);
    if (c->gsr_id && bits) {
        if (internal) gsr_tex_store_compressed(c->gsr_id, internal, bits, nbytes);
        else if (bgra) gsr_tex_upload(c->gsr_id, 0, 0, w, h, bits, w * 4);
        else gsr_tex_upload_rgba(c->gsr_id, 0, 0, w, h, bits, w * 4);
    }
    free(owned);
    *guest = c->guest;
    return c->gsr_id != 0;
}

uint32_t gsr_create_texture_guest(int w, int h, uint32_t format, uint32_t usage, int cube, uint32_t *guest)
{
    gsr_cell *c = make_texture(w, h, format, usage, cube);
    if (guest) *guest = c->guest;
    return 0;
}

uint32_t gsr_create_texture_from_memory(const uint8_t *data, uint32_t size, int cube, uint32_t *guest)
{
    uint32_t found = 0;
    int ok = data && load_dds(data, size, cube, &found);
    if (guest) *guest = found;
    return ok ? 0 : D3DERR_INVALIDCALL_;
}

static uint32_t handle_texture(uint32_t lo, uint32_t hi)
{
    if ((lo | hi) == 0) return 0;
    uint32_t slot = MEM32(0x6AB158);
    uint32_t method = slot ? MEM32(slot + 12) : 0;
    if (!method) return 0;
    uint32_t saved = g_ecx;
    uint32_t args[2] = {lo, hi};
    uint32_t info = void_call_guest_this(method, 0x6AB158u, 2, args);
    g_ecx = saved;
    if (!info || !void_vm_readable(info, 4)) return 0;
    return MEM32(info);
}

static int cell_is_bb(const gsr_cell *c) { return c && c->guest == bb_guest; }

static void bind_guest_tex2(uint32_t stage, uint32_t guest)
{
    if (!guest) { gsr_set_texture(stage, 0); return; }
    gsr_cell *c = cell_from(guest);
    if (!c || cell_is_bb(c) || !c->gsr_id) {
        static int logged;
        if (guest && !logged++) void_log("[gsr] SetTexture ignored %08X", guest);
        gsr_set_texture(stage, 0);
        return;
    }
    gsr_set_texture(stage, c->gsr_id);
}

static void bind_guest_rt(uint32_t guest)
{
    gsr_cell *c = guest ? cell_from(guest) : NULL;
    if (!c || cell_is_bb(c) || c->depth || !c->gsr_id) {
        gsr_set_render_target(GSR_BACKBUFFER);
        on_backbuffer = 1;
        return;
    }
    gsr_set_render_target(c->gsr_id);
    on_backbuffer = 0;
}

static const d3d_device *prep_dummy(uint32_t tex_guest)
{
    /* 0x6AC0BC stays at the raw pre-CreateDevice size (0 here). Quad adjust
     * needs the GL back buffer, which is the adjusted size on the color cell. */
    gsr_cell *bb = cell_from(bb_guest);
    dummy_bb.width = bb && bb->w ? (uint32_t)bb->w : 800;
    dummy_bb.height = bb && bb->h ? (uint32_t)bb->h : 600;
    dummy_dev.backbuffer = &dummy_bb;
    dummy_dev.rt[0] = on_backbuffer ? &dummy_bb : &dummy_off;
    gsr_cell *c = cell_from(tex_guest);
    if (c && c->gsr_id && !cell_is_bb(c)) {
        dummy_tex.width = (uint32_t)c->w;
        dummy_tex.height = (uint32_t)c->h;
        dummy_tex.usage = c->rt ? 1u : 0u;
        dummy_dev.st.textures[0] = &dummy_tex;
    } else {
        dummy_dev.st.textures[0] = NULL;
    }
    return &dummy_dev;
}

static void draw_guest(uint32_t prim, uint32_t count, uint32_t verts, uint32_t stride, uint32_t tex_guest)
{
    if (!verts || !stride || !void_vm_readable(verts, stride)) return;
    const d3d_device *dev = prep_dummy(tex_guest);
    int strip4 = prim == GSR_PT_TRIANGLESTRIP && count == 2;
    if (on_backbuffer && strip4 && void_grief_menu_suppress_item(GPTR(verts), stride)) return;
    uint8_t adjusted[112];
    const void *src = GPTR(verts);
    if (strip4 && void_grief_quad_adjust(dev, src, stride, adjusted)) src = adjusted;
    gsr_draw_up(prim, count, src, stride);
}

static void note_frame(void)
{
    static uint32_t frame_n, trap_snap, serv_snap, draws_snap, gl_snap, batch_snap, bb_snap, rt_snap;
    static struct timespec cpu0;
    static int have_cpu;
    ++frame_n;
    gsr_frame_n = frame_n;
    const gsr_stats *st = gsr_frame_stats();
    if (!have_cpu) {
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu0);
        have_cpu = 1;
    }
    if (frame_n != 1 && frame_n % 200u != 0) return;
    struct timespec cpu;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu);
    uint32_t span = frame_n == 1 ? 1u : 200u;
    uint64_t dns = (uint64_t)(cpu.tv_sec - cpu0.tv_sec) * 1000000000ull + (uint64_t)(cpu.tv_nsec - cpu0.tv_nsec);
    uint32_t ms = (uint32_t)(dns / 1000000ull / span);
    uint32_t bb = 0, rt = 0;
    gsr_flush_split(&bb, &rt);
    void_log("[gsr] frame %u: draws %u gl %u batches %u tex %u traps %u serviced %u cpu %u ms bb %u rt %u audio %u",
        frame_n, st->draws - draws_snap, st->gl_draws - gl_snap, st->batches - batch_snap,
        st->tex_live, trap_total - trap_snap, serviced_total - serv_snap, ms, bb - bb_snap, rt - rt_snap,
        grief_audio_trap_total());
    /* VOID_GSR_OBJECTS=1: live names every 600 frames. Off unless that env is set. */
    if (frame_n % 600u == 0) {
        static int objects = -1;
        if (objects < 0) {
            const char *env = getenv("VOID_GSR_OBJECTS");
            objects = env && env[0] == '1' && env[1] == 0;
        }
        if (objects) {
            uint32_t tex = 0, fbo = 0, va = 0, prog = 0;
            gsr_object_counts(&tex, &fbo, &va, &prog);
            void_log("[gsr] objects frame %u: tex %u fbo %u vao %u prog %u", frame_n, tex, fbo, va, prog);
        }
    }
    cpu0 = cpu;
    draws_snap = st->draws;
    gl_snap = st->gl_draws;
    batch_snap = st->batches;
    trap_snap = trap_total;
    serv_snap = serviced_total;
    bb_snap = bb;
    rt_snap = rt;
}

void gsr_dev_begin(void) { pop(0, 1); }
void gsr_dev_end(void) { pop(0, 1); }
void gsr_dev_test_coop(void) { pop(0, 1); }

void gsr_dev_clear(void)
{
    uint32_t zbits = ARG(5);
    float z;
    memcpy(&z, &zbits, 4);
    gsr_clear(ARG(3), ARG(4), z, ARG(6));
    pop(0, 7);
}

void gsr_dev_set_rs(void)
{
    uint32_t i = ARG(1);
    if (recording_state && i < 210) { recorded_state.mask.rs[i] = 1; recorded_state.state.rs[i] = ARG(2); }
    else gsr_set_rs(i, ARG(2));
    pop(0, 3);
}
void gsr_dev_get_rs(void) { if (!ARG(2) || !void_vm_writable(ARG(2), 4)) { pop(D3DERR_INVALIDCALL_, 3); return; } MEM32(ARG(2)) = gsr_get_rs(ARG(1)); pop(0, 3); }
void gsr_dev_set_ss(void)
{
    uint32_t a = ARG(1), i = ARG(2);
    if (recording_state && a < 8 && i < 14) { recorded_state.mask.ss[a][i] = 1; recorded_state.state.ss[a][i] = ARG(3); }
    else gsr_set_ss(a, i, ARG(3));
    pop(0, 4);
}
void gsr_dev_get_ss(void) { if (!ARG(3) || !void_vm_writable(ARG(3), 4)) { pop(D3DERR_INVALIDCALL_, 4); return; } MEM32(ARG(3)) = gsr_get_ss(ARG(1), ARG(2)); pop(0, 4); }
void gsr_dev_set_tss(void)
{
    uint32_t a = ARG(1), i = ARG(2);
    if (recording_state && a < 8 && i < 33) { recorded_state.mask.tss[a][i] = 1; recorded_state.state.tss[a][i] = ARG(3); }
    else gsr_set_tss(a, i, ARG(3));
    pop(0, 4);
}
void gsr_dev_set_texture(void)
{
    uint32_t a = ARG(1);
    if (recording_state && a < 8) {
        gsr_cell *c = cell_from(ARG(2));
        uint32_t id = c ? c->gsr_id : 0;
        recorded_state.mask.tex[a] = 1; recorded_state.state.tex[a] = id;
        recorded_state.state.tex_generation[a] = gsr_texture_generation(id);
    } else bind_guest_tex2(a, ARG(2));
    pop(0, 3);
}
void gsr_bind_texture(uint32_t stage, uint32_t guest) { bind_guest_tex2(stage, guest); }
void gsr_dev_set_fvf(void) { pop(0, 2); }

/* Semantic cells are interned and pinned: effect, device and state-block
 * references can independently Release them without invalidating the id. */
uint32_t gsr_shader_handle(uint32_t mode)
{
    static uint32_t handles[256];
    if (mode >= 256) mode = 0;
    if (!handles[mode]) {
        gsr_cell *c = cell_alloc(11);
        c->gsr_id = mode;
        c->pinned = 1;
        handles[mode] = c->guest;
    }
    return handles[mode];
}
void gsr_shader_addref(uint32_t guest)
{
    gsr_cell *c = cell_from(guest);
    if (c) ++c->refs;
}
void gsr_guest_release(uint32_t guest) { cell_release(cell_from(guest)); }
uint32_t gsr_shader_bound(void) { return bound_ps; }
void gsr_shader_bind(uint32_t guest)
{
    if (bound_ps == guest) return;
    gsr_cell *c = cell_from(guest);
    uint32_t mode = c && c->iface == 11 ? c->gsr_id : 0;
    if (guest && (!mode || mode > 12)) {
        static int unknown_logged;
        if (c ? !c->warned : !unknown_logged) {
            if (c) c->warned = 1; else unknown_logged = 1;
            void_log("[gsr] unknown pixel shader %08X semantic %u: unfiltered", guest, mode);
        }
        mode = 0;
    }
    if (bound_ps != guest) {
        gsr_shader_addref(guest);
        cell_release(cell_from(bound_ps));
        bound_ps = guest;
    }
    bound_mode = mode;
    gsr_set_pixel_shader(mode, ps_constants[0]);
}
void gsr_shader_constants(uint32_t first, const float *data, uint32_t count)
{
    if (!count || !memcmp(ps_constants[first], data, count * 16)) return;
    memcpy(ps_constants[first], data, count * 16);
    if (!first && bound_mode) gsr_set_pixel_constants(ps_constants[0]);
}
void gsr_dev_set_psc_f(void)
{
    uint32_t first = ARG(1), src = ARG(2), count = ARG(3);
    if (first > 224 || count > 224 - first ||
            (count && (!src || !void_vm_readable(src, count * 16)))) {
        pop(D3DERR_INVALIDCALL_, 4); return;
    }
    if (recording_state) {
        if (count) memcpy(recorded_state.constants[first], GPTR(src), count * 16);
        memset(recorded_state.constant_mask + first, 1, count);
    } else gsr_shader_constants(first, GPTR(src), count);
    pop(0, 4);
}
static void gsr_dev_get_psc_f(void)
{
    uint32_t first = ARG(1), dst = ARG(2), count = ARG(3);
    if (first > 224 || count > 224 - first ||
            (count && (!dst || !void_vm_writable(dst, count * 16)))) {
        pop(D3DERR_INVALIDCALL_, 4); return;
    }
    if (count) memcpy(GPTR(dst), ps_constants[first], count * 16);
    pop(0, 4);
}
void gsr_dev_set_ps(void)
{
    if (recording_state) {
        gsr_shader_addref(ARG(1));
        if (recorded_state.mask.filter) gsr_guest_release(recorded_state.ps);
        recorded_state.mask.filter = 1; recorded_state.ps = ARG(1);
    }
    else gsr_shader_bind(ARG(1));
    pop(0, 2);
}
static void gsr_dev_get_ps(void)
{
    if (!ARG(1) || !void_vm_writable(ARG(1), 4)) { pop(D3DERR_INVALIDCALL_, 2); return; }
    gsr_shader_addref(bound_ps);
    MEM32(ARG(1)) = bound_ps;
    pop(0, 2);
}
void gsr_shader_set_device(uint32_t device) { shader_device = device; }
void gsr_shader_get_device(void)
{
    uint32_t out = ARG(1);
    if (!out || !void_vm_writable(out, 4)) { pop(D3DERR_INVALIDCALL_, 2); return; }
    gsr_shader_addref(shader_device);
    MEM32(out) = shader_device;
    pop(0, 2);
}
static const void *shader_function(gsr_cell *c, uint32_t *size)
{
    *size = 0;
    if (!c || c->iface != 11) return NULL;
    if (c->host) { *size = c->format; return c->host; }
    for (uint32_t i = 0; i < fx_blob_count; ++i)
        if ((fx_pixel_filter_modes[i] && fx_pixel_filter_modes[i] == c->gsr_id) ||
                (!fx_pixel_filter_modes[i] && c->gsr_id == 32u + i)) {
            *size = fx_blobs[i].size; return fx_blobs[i].data;
        }
    return NULL;
}
void gsr_shader_get_function(void)
{
    uint32_t out = ARG(1), size_out = ARG(2), size;
    const void *code = shader_function(cell_from(ARG(0)), &size);
    if (!size_out || !void_vm_writable(size_out, 4) || !void_vm_readable(size_out, 4) || !code) {
        pop(D3DERR_INVALIDCALL_, 3); return;
    }
    uint32_t capacity = MEM32(size_out);
    if (out && (capacity < size || !void_vm_writable(out, size))) { pop(D3DERR_INVALIDCALL_, 3); return; }
    if (out) memcpy(GPTR(out), code, size);
    MEM32(size_out) = size;
    pop(0, 3);
}
static uint32_t shader_code_size(uint32_t src)
{
    if (!src || !void_vm_readable(src, 4)) return 0;
    uint32_t version = MEM32(src);
    if ((version != 0xFFFF0200u) && (version != 0xFFFF0300u)) return 0;
    uint32_t offset = 4;
    while (offset < 262144) {
        if ((uint64_t)src + offset + 4 > 0x100000000ull || !void_vm_readable(src + offset, 4)) return 0;
        uint32_t token = MEM32(src + offset);
        if (token == 0xFFFFu) return offset + 4;
        uint32_t count = (token & 0xFFFFu) == 0xFFFEu ? (token >> 16) & 0x7FFFu : (token >> 24) & 15u;
        uint32_t bytes = 4 * (count + 1);
        if ((uint64_t)src + offset + bytes > 0x100000000ull || !void_vm_readable(src + offset, bytes)) return 0;
        offset += bytes;
    }
    return 0;
}
static void gsr_dev_create_ps(void)
{
    uint32_t src = ARG(1), out = ARG(2), size;
    if (!out || !void_vm_writable(out, 4)) { pop(D3DERR_INVALIDCALL_, 3); return; }
    MEM32(out) = 0;
    if (!(size = shader_code_size(src))) { pop(D3DERR_INVALIDCALL_, 3); return; }
    shader_device = ARG(0);
    uint32_t handle = 0;
    for (uint32_t i = 0; i < fx_blob_count; ++i) {
        const fx_blob *b = &fx_blobs[i];
        if (size == b->size && !memcmp(GPTR(src), b->data, size)) {
            handle = gsr_shader_handle(fx_pixel_filter_modes[i] ? fx_pixel_filter_modes[i] : 32u + i); break;
        }
    }
    if (!handle) {
        gsr_cell *c = cell_alloc(11);
        c->host = malloc(size);
        if (!c->host) { c->live = 0; void_gfree(c->guest); pop(E_FAIL_, 3); return; }
        memcpy(c->host, GPTR(src), size); c->format = size;
        handle = c->guest;
    } else gsr_shader_addref(handle);
    MEM32(out) = handle;
    pop(0, 3);
}
static void gsr_dev_reset(void)
{
    gsr_flush();
    gsr_shader_bind(0);
    if (recording_state && recorded_state.mask.filter) gsr_guest_release(recorded_state.ps);
    recording_state = 0;
    memset(ps_constants, 0, sizeof ps_constants);
    gsr_filter f = {0, {0,0,0,0}, {1,1,1,1}};
    gsr_set_filter(&f);
    pop(0, 2);
}
void gsr_effect_capture(gsr_effect_state *s)
{
    gsr_capture_masked(&s->state, &s->mask);
    if (s->mask.filter) {
        s->ps = bound_ps;
        gsr_shader_addref(s->ps);
        memcpy(s->c0, ps_constants[0], 16);
    }
}
void gsr_effect_restore(const gsr_effect_state *s)
{
    if (s->mask.filter) {
        gsr_shader_constants(0, s->c0, 1);
        gsr_shader_bind(s->ps);
    }
    gsr_apply_masked(&s->state, &s->mask);
    if (s->mask.filter) gsr_guest_release(s->ps);
}
static void block_capture(native_stateblock *b)
{
    gsr_capture_masked(&b->state, &b->mask);
    if (b->mask.filter) {
        gsr_shader_addref(bound_ps);
        gsr_guest_release(b->ps);
        b->ps = bound_ps;
        b->captured_filter = 1;
    }
    for (unsigned i = 0; i < 224; ++i) if (b->constant_mask[i]) memcpy(b->constants[i], ps_constants[i], 16);
}
static void gsr_dev_stateblock(int slot)
{
    if (slot == 60) {
        if (recording_state) { pop(D3DERR_INVALIDCALL_, 1); return; }
        memset(&recorded_state, 0, sizeof recorded_state);
        recording_state = 1; pop(0, 1); return;
    }
    uint32_t type = ARG(1), out = ARG(slot == 59 ? 2 : 1);
    if (!out || !void_vm_writable(out, 4) || (slot == 61 && !recording_state) ||
            (slot == 59 && (type < 1 || type > 3))) {
        pop(D3DERR_INVALIDCALL_, slot == 59 ? 3 : 2); return;
    }
    gsr_cell *c = cell_alloc(14);
    native_stateblock *b = calloc(1, sizeof *b);
    if (!b) { c->live = 0; void_gfree(c->guest); pop(E_FAIL_, slot == 59 ? 3 : 2); return; }
    c->host = b;
    if (slot == 61) { *b = recorded_state; recorded_state.ps = 0; recording_state = 0; }
    else {
        /* The native FVF renderer has no mutable vertex pipeline. Pixel/ALL
         * capture its supported render/sampler/texture state; RT is not a D3D state-block state. */
        if (type != 3) { memset(&b->mask, 1, sizeof b->mask); memset(b->constant_mask, 1, sizeof b->constant_mask); }
        block_capture(b);
    }
    MEM32(out) = c->guest;
    pop(0, slot == 59 ? 3 : 2);
}
static void gsr_block_slot(int slot)
{
    gsr_cell *c = cell_from(ARG(0));
    native_stateblock *b = c && c->iface == 14 ? c->host : NULL;
    if (!b) { pop(D3DERR_INVALIDCALL_, slot == 3 ? 2 : 1); return; }
    if (slot == 4) block_capture(b);
    else if (slot == 5) {
        for (unsigned i = 0; i < 224; ++i) if (b->constant_mask[i]) gsr_shader_constants(i, b->constants[i], 1);
        if (b->mask.filter) {
            gsr_shader_bind(b->ps);
            if (b->captured_filter) {
                gsr_filter f; gsr_get_filter(&f);
                memcpy(f.diffuse, b->state.filter.diffuse, 16);
                gsr_set_filter(&f);
            }
        }
        /* Bind derives mode/blend from the shader and c0, not capture-time
         * filter fields (recorded blocks never change live state). */
        gsr_state_mask mask = b->mask;
        mask.filter = 0;
        gsr_apply_masked(&b->state, &mask);
    } else if (slot == 3) {
        if (!ARG(1) || !void_vm_writable(ARG(1), 4)) { pop(D3DERR_INVALIDCALL_, 2); return; }
        gsr_shader_addref(shader_device); MEM32(ARG(1)) = shader_device;
    }
    pop(0, slot == 3 ? 2 : 1);
}

void gsr_dev_set_rt(void)
{
    if (ARG(1) == 0) bind_guest_rt(ARG(2));
    else {
        static int logged;
        if (!logged++) void_log("[gsr] SetRenderTarget index %u", ARG(1));
        if (!ARG(2)) { /* extra target unbound; the single gsr target stays */ }
    }
    pop(0, 3);
}

void gsr_dev_get_rt(void)
{
    gsr_cell *c = cell_from(bb_guest);
    if (c) ++c->refs;
    if (ARG(2)) MEM32(ARG(2)) = bb_guest;
    pop(bb_guest ? 0 : E_FAIL_, 3);
}

void gsr_dev_get_ds(void)
{
    gsr_cell *c = cell_from(ds_guest);
    if (c) ++c->refs;
    if (ARG(1)) MEM32(ARG(1)) = ds_guest;
    pop(ds_guest ? 0 : E_FAIL_, 2);
}

void gsr_dev_get_backbuffer(void)
{
    gsr_cell *c = cell_from(bb_guest);
    if (c) ++c->refs;
    if (ARG(4)) MEM32(ARG(4)) = bb_guest;
    pop(bb_guest ? 0 : E_FAIL_, 5);
}

void gsr_dev_draw_up(void)
{
    draw_guest(ARG(1), ARG(2), ARG(3), ARG(4), 0);
    pop(0, 5);
}

void gsr_dev_create_decl(void)
{
    gsr_cell *c = cell_alloc(IF_DECL);
    c->pinned = 1;
    if (ARG(2)) MEM32(ARG(2)) = c->guest;
    pop(0, 3);
}

void gsr_dev_extra_swap(void)
{
    if (ARG(2)) MEM32(ARG(2)) = 0;
    pop(D3DERR_INVALIDCALL_, 3);
}

void gsr_tex_get_surface(void)
{
    gsr_cell *tex = cell_from(ARG(0));
    uint32_t guest = 0;
    uint32_t level = ARG(1);
    /* Level 0 is cached and not AddRef'd. Two calls plus one Release leave
     * refs at 1; AddRef on each hit would grow forever. The surface does not
     * own the GL texture. */
    if (tex && level == 0 && tex->surf_guest) {
        gsr_cell *cached = cell_from(tex->surf_guest);
        if (cached && cached->iface == IF_SURF && cached->gsr_id == tex->gsr_id)
            guest = cached->guest;
        else
            tex->surf_guest = 0;
    }
    if (tex && !guest) {
        gsr_cell *s = cell_alloc(IF_SURF);
        if (s->guest) {
            s->gsr_id = tex->gsr_id;
            s->parent = (int)(tex - cells);
            s->w = tex->w;
            s->h = tex->h;
            s->format = tex->format;
            s->usage = tex->usage;
            s->rt = tex->rt;
            s->owns_tex = 0;
            if (level == 0) {
                s->pinned = 1;
                tex->surf_guest = s->guest;
            }
            if (cell_is_bb(tex)) bb_guest = s->guest, s->pinned = 1, guest = bb_guest;
            else guest = s->guest;
        }
    }
    if (ARG(2)) MEM32(ARG(2)) = guest;
    pop(guest ? 0 : E_FAIL_, 3);
}

static void read_rect(uint32_t guest, int w, int h, int out[4])
{
    if (!guest || !void_vm_readable(guest, 16)) {
        out[0] = 0;
        out[1] = 0;
        out[2] = w;
        out[3] = h;
        return;
    }
    out[0] = (int)MEM32(guest);
    out[1] = (int)MEM32(guest + 4);
    out[2] = (int)MEM32(guest + 8);
    out[3] = (int)MEM32(guest + 12);
}

static void gsr_dev_stretch(void)
{
    gsr_cell *src = cell_from(ARG(1));
    gsr_cell *dst = cell_from(ARG(3));
    int src_bb = !src || cell_is_bb(src);
    gsr_cell *bb = cell_from(bb_guest);
    int sw = src_bb ? (bb ? bb->w : 0) : src->w;
    int sh = src_bb ? (bb ? bb->h : 0) : src->h;
    int dw = dst ? dst->w : 0;
    int dh = dst ? dst->h : 0;
    int sr[4], dr[4];
    read_rect(ARG(2), sw, sh, sr);
    read_rect(ARG(4), dw, dh, dr);
    int ok = 0;
    if (dst && dst->gsr_id)
        ok = gsr_blit(src_bb, src_bb ? 0u : src->gsr_id, sr, dst->gsr_id, dr, ARG(5));
    else {
        static int logged;
        if (!logged++) void_log("[gsr] StretchRect no dest");
    }
    pop(ok ? 0 : E_FAIL_, 6);
}

void gsr_tex_lock(void)
{
    gsr_cell *c = cell_from(ARG(0));
    uint32_t rect = ARG(2);
    int w = c ? c->w : 0, h = c ? c->h : 0;
    int pitch = w * 4;
    uint32_t bytes = (w > 0 && h > 0) ? (uint32_t)pitch * (uint32_t)h : 0;
    uint32_t bits = bytes ? void_galloc(bytes) : 0;
    if (!bits && bytes)
        void_log("[gsr] lock fail %dx%d %u", w, h, bytes);
    if (bits) memset(GPTR(bits), 0, (size_t)pitch * (size_t)h);
    if (c) {
        if (c->lock_guest) void_gfree(c->lock_guest);
        c->lock_guest = bits;
        c->lock_pitch = pitch;
    }
    /* D3DLOCKED_RECT is { INT Pitch; void *pBits; }. */
    if (rect) { MEM32(rect) = (uint32_t)pitch; MEM32(rect + 4) = bits; }
    pop(bits ? 0 : E_FAIL_, 5);
}

void gsr_tex_unlock(void)
{
    gsr_cell *c = cell_from(ARG(0));
    if (c && c->lock_guest && c->gsr_id) {
        gsr_tex_upload(c->gsr_id, 0, 0, c->w, c->h, GPTR(c->lock_guest), c->lock_pitch);
        void_gfree(c->lock_guest);
        c->lock_guest = 0;
    }
    pop(0, 2);
}

void gsr_surf_get_desc(void)
{
    gsr_cell *c = cell_from(ARG(0));
    uint32_t out = ARG(1);
    if (out && void_vm_readable(out, 32)) {
        for (int i = 0; i < 8; ++i) MEM32(out + (uint32_t)i * 4u) = 0;
        uint32_t w = c && c->w ? (uint32_t)c->w : MEM32(0x6AC0BC);
        uint32_t h = c && c->h ? (uint32_t)c->h : MEM32(0x6AC0C0);
        uint32_t format = c && c->format ? c->format : MEM32(0x6AC0B0);
        MEM32(out) = format;
        MEM32(out + 4) = 1;
        MEM32(out + 8) = c ? c->usage : 0;
        MEM32(out + 24) = w;
        MEM32(out + 28) = h;
    }
    pop(0, 2);
}

void gsr_d3dx_create_texture(void)
{
    gsr_cell *c = make_texture((int)ARG(1), (int)ARG(2), ARG(5), ARG(4), 0);
    if (ARG(7)) MEM32(ARG(7)) = c->guest;
    pop(0, 8);
}

void gsr_d3dx_tex_file(void)
{
    uint32_t guest = 0;
    const uint8_t *file = ARG(1) ? (const uint8_t *)GPTR(ARG(1)) : NULL;
    int ok = load_dds(file, ARG(2), 0, &guest);
    if (ARG(3)) MEM32(ARG(3)) = guest;
    pop(ok ? 0 : D3DERR_INVALIDCALL_, 4);
}

void gsr_d3dx_cube_file(void)
{
    uint32_t guest = 0;
    const uint8_t *file = ARG(1) ? (const uint8_t *)GPTR(ARG(1)) : NULL;
    int ok = load_dds(file, ARG(2), 1, &guest);
    if (ARG(3)) MEM32(ARG(3)) = guest;
    pop(ok ? 0 : D3DERR_INVALIDCALL_, 4);
}

/* HRESULT only. The caller pops the 9 stdcall args (vcall hook or the export entry). */
uint32_t gsr_effect_create_guest(void)
{
    void *effect = gsr_fx_build(ARG(0), ARG(1), ARG(2), ARG(6));
    /* Legacy D3DXCreateEffect releases the window after the compile so the
     * present thread can bind it. gsr_fx_build does no GL; release anyway. */
    d3d_gl_release_current();
    if (!effect) return D3DXERR_INVALIDDATA_;
    gsr_cell *c = cell_alloc(IF_EFFECT);
    c->host = effect;
    if (ARG(7)) MEM32(ARG(7)) = c->guest;
    if (ARG(8)) MEM32(ARG(8)) = 0;
    return 0;
}

void gsr_d3dx_create_effect(void)
{
    pop(gsr_effect_create_guest(), 9);
}

uint32_t gsr_effect_pool_guest(void)
{
    gsr_cell *c = cell_alloc(IF_POOL);
    c->pinned = 1;
    if (ARG(0)) MEM32(ARG(0)) = c->guest;
    return 0;
}

void gsr_d3dx_create_pool(void)
{
    pop(gsr_effect_pool_guest(), 1);
}

void gsr_d3dx_semantics(void)
{
    g_eax = gsr_shader_semantics_body();
    g_esp += 4u + 12u;
}

void gsr_d3dx_samplers(void)
{
    g_eax = gsr_shader_samplers_body();
    g_esp += 4u + 12u;
}

void gsr_fx_slot(int slot, int nargs)
{
    if (slot == 0) { gsr_cell_qi(); return; }
    if (slot == 1) { gsr_cell_addref_hook(); return; }
    if (slot == 2) { gsr_cell_release_hook(); return; }
    gsr_cell *c = cell_from(ARG(0));
    if (!c || !c->host) { pop(E_FAIL_, nargs); return; }
    gsr_fx_use(c->host);
    gsr_fx_call_raw(slot);
    gsr_fx_use(NULL);
}

/* sub_4BA780. edi is the new mode and [esi+12] is the previous one. The
 * original only writes the factors that differ (byte_4BA900 jump table).
 * Each mode's steady state is:
 *   1  ADD, SRCALPHA, INVSRCALPHA
 *   2  ADD, SRCALPHA, ONE            additive glow
 *   3  REVSUBTRACT, SRCALPHA, ONE
 *   4  ADD, ZERO, SRCCOLOR           multiply
 *   anything else, including 0: factors unchanged
 * Writing the whole triple on a change reaches the same state as every
 * transition out of modes 0-4. A partial update that left DESTBLEND at
 * INVSRCALPHA drew glow quads (black RGB outside the core, alpha 255) with
 * a replace blend, so the quad showed up as a black square. */
static void blend_mode(uint32_t id)
{
    uint32_t op, src, dst;
    switch (id) {
    case 1:
        op = GSR_BLENDOP_ADD;
        src = GSR_BLEND_SRCALPHA;
        dst = GSR_BLEND_INVSRCALPHA;
        break;
    case 2:
        op = GSR_BLENDOP_ADD;
        src = GSR_BLEND_SRCALPHA;
        dst = GSR_BLEND_ONE;
        break;
    case 3:
        op = GSR_BLENDOP_REVSUBTRACT;
        src = GSR_BLEND_SRCALPHA;
        dst = GSR_BLEND_ONE;
        break;
    case 4:
        op = GSR_BLENDOP_ADD;
        src = GSR_BLEND_ZERO;
        dst = GSR_BLEND_SRCCOLOR;
        break;
    default:
        return;
    }
    gsr_set_blend(op, src, dst);
}

static uint32_t set_rt_handle(uint32_t index, uint32_t lo, uint32_t hi)
{
    if ((lo | hi) == 0) {
        if (index == 0) bind_guest_rt(MEM32(0x6AB4D4));
        else bind_guest_rt(0);
        return 0;
    }
    uint32_t tex = handle_texture(lo, hi);
    gsr_cell *c = cell_from(tex);
    uint32_t surf = 0;
    if (c) {
        gsr_cell *s = cell_alloc(IF_SURF);
        s->gsr_id = c->gsr_id;
        s->w = c->w;
        s->h = c->h;
        s->format = c->format;
        s->rt = c->rt;
        s->owns_tex = 0;
        surf = s->guest;
        if (index == 0) bind_guest_rt(surf);
        cell_release(s);
    } else if (index == 0) {
        bind_guest_rt(MEM32(0x6AB4D4));
    }
    return 0;
}

void gsr_h_004B33F0(void)
{
    uint32_t stage = g_edi, lo = ARG(0), hi = ARG(1);
    bind_guest_tex2(stage, (lo | hi) ? handle_texture(lo, hi) : 0);
    pop(0, 2);
}

void gsr_h_004BA6D0(void)
{
    uint32_t mode = g_edi, obj = g_esi;
    if (obj && MEM32(obj + 16) != mode) {
        uint32_t f = mode == 1 ? 1u : mode == 2 ? 2u : mode == 3 ? 7u : 0u;
        if (f) { gsr_set_ss(0, 5, f); gsr_set_ss(0, 6, f); gsr_set_ss(0, 7, f); }
        MEM32(obj + 16) = mode;
    }
    g_esp += 4;
}

void gsr_h_004BA780(void)
{
    uint32_t id = g_edi, obj = g_esi;
    if (obj && MEM32(obj + 12) != id) {
        blend_mode(id);
        MEM32(obj + 12) = id;
    }
    g_esp += 4;
}

void gsr_h_004BA930(void)
{
    uint32_t obj = g_eax, blend = ARG(0) & 255u, test = ARG(1) & 255u;
    if (obj && MEM8(obj + 36) != blend) { gsr_set_rs(GSR_RS_ALPHABLENDENABLE, blend); MEM8(obj + 36) = (uint8_t)blend; }
    if (obj && MEM8(obj + 37) != test) { gsr_set_rs(GSR_RS_ALPHATESTENABLE, test); MEM8(obj + 37) = (uint8_t)test; }
    gsr_set_tss(0, 4, 4);
    pop(0, 2);
}

void gsr_h_004BA990(void)
{
    uint32_t obj = g_esi, z = ARG(0) & 255u, w = ARG(1) & 255u;
    gsr_set_rs(7, z);
    gsr_set_rs(14, w);
    if (obj) { MEM8(obj + 28) = (uint8_t)z; MEM8(obj + 29) = (uint8_t)w; }
    pop(0, 2);
}

void gsr_h_004BA9D0(void)
{
    uint32_t mode = g_esi, value = ARG(0) & 255u;
    gsr_set_rs(7, 0);
    gsr_set_rs(14, 0);
    MEM16(0x6AB4A4) = 0;
    if (mode == 1) gsr_set_rs(52, value ? 1u : 0u);
    else if (mode == 2) { gsr_set_rs(56, 8); gsr_set_rs(57, value); }
    else if (mode == 3) { gsr_set_rs(56, 5); gsr_set_rs(57, value); }
    else if (mode == 4) gsr_clear(GSR_CLEAR_STENCIL, 0, 1.f, value);
    MEM8(0x6AB4B8) = (uint8_t)value;
    MEM32(0x6AB4A0) = mode;
    pop(0, 1);
}

void gsr_h_004BB360(void)
{
    g_eax = set_rt_handle(0, ARG(0), ARG(1));
    pop(g_eax, 2);
}

void gsr_h_004BB3E0(void)
{
    g_eax = set_rt_handle(g_esi, ARG(0), ARG(1));
    pop(g_eax, 2);
}

void gsr_h_004C1770(void)
{
    if (MEM8(0x6AB4BE) == 0 || !void_cs_try_enter(0x6ABEFC)) { g_eax = 0; g_esp += 4; return; }
    if (MEM32(0x6ABF38)) {
        gsr_flush();
        d3d_gl_gsr_present(dummy_dev.frame + 1);
    }
    ++dummy_dev.frame;
    note_frame();
    MEM8(0x6AB4BE) = 0;
    void_cs_leave(0x6ABEFC);
    g_eax = 1;
    g_esp += 4;
}

void gsr_h_004C1860(void)
{
    uint32_t prim = ARG(0), count = ARG(1), verts = ARG(2), stride = ARG(3);
    uint32_t lo = ARG(5), hi = ARG(6);
    uint32_t tex = (lo | hi) ? handle_texture(lo, hi) : 0;
    bind_guest_tex2(0, tex);
    draw_guest(prim, count, verts, stride, tex);
    pop(0, 7);
}

void gsr_h_004C5110(void)
{
    uint32_t hwnd = g_esi;
    int arg_w = (int)ARG(0), arg_h = (int)ARG(1);
    MEM32(0x6AC0B4) = void_window_long(hwnd, -16);
    /* GetAdapterDisplayMode fills 0x6AC0A4. That is the adapter mode, not the
     * back buffer. Format 22 and refresh 60 match d3d9_device.c. */
    int dw = 0, dh = 0;
    if (!void_android_display_size(&dw, &dh) || dw <= 0 || dh <= 0)
        void_input_screen_size(&dw, &dh);
    MEM32(0x6AC0A4) = dw > 0 ? (uint32_t)dw : 0;
    MEM32(0x6AC0A8) = dh > 0 ? (uint32_t)dh : 0;
    MEM32(0x6AC0AC) = 60;
    MEM32(0x6AC0B0) = 22;
    /* The game memset WINDOWINFO to 0, so GetWindowInfo rejects cbSize and the
     * raw size stays 0. Positive arguments are stored as given. CreateDevice
     * then adjusts only the present-params copy. */
    uint32_t raw_w = 0, raw_h = 0;
    if (arg_w > 0 && arg_h > 0) {
        raw_w = (uint32_t)arg_w;
        raw_h = (uint32_t)arg_h;
    }
    for (uint32_t i = 0; i < 0x38; i += 4) MEM32(0x6AC06C + i) = 0;
    MEM32(0x6AC06C) = raw_w;
    MEM32(0x6AC070) = raw_h;
    MEM32(0x6AC074) = 22;
    MEM32(0x6AC078) = 1;
    MEM32(0x6AC084) = 1;
    MEM32(0x6AC088) = hwnd;
    MEM32(0x6AC08C) = 1;
    MEM32(0x6AC090) = 1;
    MEM32(0x6AC094) = 75;
    MEM32(0x6AC098) = 2;
    MEM32(0x6AC0A0) = 1;
    MEM32(0x6AC0BC) = raw_w;
    MEM32(0x6AC0C0) = raw_h;
    MEM32(0x6AC0C4) = raw_w;
    MEM32(0x6AC0C8) = raw_h;
    uint32_t bb_w = raw_w, bb_h = raw_h;
    if (!bb_w || !bb_h) {
        int ww = 0, hh = 0;
        void_window_client_size(hwnd, &ww, &hh);
        bb_w = ww > 0 ? (uint32_t)ww : 1280;
        bb_h = hh > 0 ? (uint32_t)hh : 720;
    }
    if ((bb_w == 800 && bb_h == 600) || (bb_w == 804 && bb_h == 627))
        void_grief_render_size(&bb_w, &bb_h);
    MEM32(0x6AC06C) = bb_w;
    MEM32(0x6AC070) = bb_h;
    gsr_cell *d3d9 = cell_alloc(IF_D3D9);
    gsr_cell *dev = cell_alloc(IF_DEVICE);
    gsr_cell *swap = cell_alloc(IF_SWAP);
    gsr_cell *bb = cell_alloc(IF_SURF);
    gsr_cell *ds = cell_alloc(IF_SURF);
    d3d9->pinned = dev->pinned = swap->pinned = bb->pinned = ds->pinned = 1;
    bb->w = (int)bb_w;
    bb->h = (int)bb_h;
    bb->format = 22;
    ds->w = (int)bb_w;
    ds->h = (int)bb_h;
    ds->format = 75;
    ds->depth = 1;
    bb_guest = bb->guest;
    ds_guest = ds->guest;
    MEM32(0x6ABF30) = d3d9->guest;
    MEM32(0x6ABF34) = dev->guest;
    MEM32(0x6ABF38) = swap->guest;
    MEM8(0x006AC11Du) = 1;
    if (!d3d_gl_gsr_boot((int)bb_w, (int)bb_h)) void_log("[gsr] GL boot failed");
    void_input_set_screen_size((int)bb_w, (int)bb_h);
    d3d_fill_caps(0x6ABF3C);
    gsr_clear(GSR_CLEAR_TARGET | GSR_CLEAR_ZBUFFER, 0, 1.f, 0);
    g_eax = 1;
    g_esp += 12;
}

void gsr_h_004E9AE0(void)
{
    static const int table[6][3] = {
        {1, 2, 1}, {1, 5, 6}, {1, 5, 2}, {3, 5, 2}, {1, 1, 3}, {1, 9, 2}
    };
    uint32_t mode = g_eax;
    int row = (mode >= 1 && mode <= 5) ? (int)mode : 0;
    gsr_set_blend((uint32_t)table[row][0], (uint32_t)table[row][1], (uint32_t)table[row][2]);
    g_esp += 4;
}

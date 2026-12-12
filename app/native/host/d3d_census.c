/* VOID_D3D_CENSUS=1: one pipeline-state key per D3D draw.
 * The flag is read once. With it unset, d3d_gl_draw takes one not-taken branch
 * and never calls in here. Scene boundaries are a single line in
 * <userdata>/d3d_scene.txt (the same file the caller histogram polls). */
#include "d3d9_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int void_d3d_census;

static pthread_mutex_t census_mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    uint32_t prim, verts, fvf, decl, stride, flags;
    uint32_t cop0, ca10, ca20, aop0, aa10, aa20, tci0;
    uint32_t cop1, ca11, ca21, aop1, aa11, aa21, tci1;
    uint32_t fmt0, fmt1;
    uint32_t ab, src, dst, op, sep, srca, dsta, opa;
    uint32_t at, af, ar;
    uint32_t z, zw, cull, light, fog, spec, cw, sci, tf;
    uint32_t smin, smag, smip, addu, addv;
    uint32_t ps, vs, wvp, rt_kind, rt_w, rt_h;
} ckey;

typedef struct {
    ckey key;
    uint32_t count, id;
    int used;
    int has_verts, verts_logged;
    uint8_t vert_n, vert_stored;
    uint32_t vert_stride;
    uint8_t verts[4 * 48];
} cslot;

static cslot *tab;
static uint32_t tab_mask, tab_used, tab_next_id, tab_overflow, scene_draws;
static const char *pool[4096];
static int pool_n;
static char scene[32] = "boot";
static uint64_t scene_t0, last_poll;
static int end_flushed, did_title, did_play, capturing;
static uint32_t cur_frame = 0xFFFFFFFFu, cap_n;
static char cap_scene[32];

typedef struct { void *ps; uint32_t name; } pass_slot;
static pass_slot pass_map[1024];
static int pass_n;

typedef struct { uint32_t hash; int logged; char text[256]; } decl_slot;
static decl_slot decls[64];
static int decl_n;

static uint32_t intern(const char *text)
{
    for (int i = 0; i < pool_n; ++i) if (!strcmp(pool[i], text)) return (uint32_t)i;
    if (pool_n >= (int)(sizeof pool / sizeof pool[0])) return 0;
    char *copy = strdup(text);
    if (!copy) return 0;
    pool[pool_n] = copy;
    return (uint32_t)pool_n++;
}

static const char *intern_text(uint32_t id)
{
    return id < (uint32_t)pool_n ? pool[id] : "none";
}

static uint32_t mix_key(const ckey *key)
{
    const uint8_t *p = (const uint8_t *)key;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *key; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void tab_grow(void)
{
    uint32_t cap = tab ? (tab_mask + 1) * 2 : 1024;
    if (tab && cap > 16384u) return;
    cslot *next = (cslot *)calloc(cap, sizeof *next);
    if (!next) return;
    uint32_t mask = cap - 1;
    if (tab) {
        for (uint32_t i = 0; i <= tab_mask; ++i) {
            if (!tab[i].used) continue;
            uint32_t slot = mix_key(&tab[i].key) & mask;
            while (next[slot].used) slot = (slot + 1) & mask;
            next[slot] = tab[i];
        }
        free(tab);
    }
    tab = next;
    tab_mask = mask;
}

static cslot *tab_find(const ckey *key)
{
    if (!tab || tab_used * 2 > tab_mask) tab_grow();
    if (!tab) return NULL;
    uint32_t slot = mix_key(key) & tab_mask;
    for (uint32_t n = 0; n <= tab_mask; ++n) {
        if (!tab[slot].used) {
            if (tab_used * 2 > tab_mask) return NULL;
            tab[slot].used = 1;
            tab[slot].key = *key;
            tab[slot].id = ++tab_next_id;
            ++tab_used;
            return &tab[slot];
        }
        if (!memcmp(&tab[slot].key, key, sizeof *key)) return &tab[slot];
        slot = (slot + 1) & tab_mask;
    }
    return NULL;
}

static int mat_ident(const float *m)
{
    for (int i = 0; i < 16; ++i) {
        float expect = (i % 5) == 0 ? 1.0f : 0.0f;
        if (m[i] != expect) return 0;
    }
    return 1;
}

static uint32_t decl_fp(const d3d_decl *decl)
{
    if (!decl || !decl->count) return 0;
    uint32_t h = 2166136261u;
    h = (h ^ (uint32_t)decl->count) * 16777619u;
    for (int i = 0; i < decl->count; ++i) {
        const d3d_vertex_element *e = &decl->elements[i];
        uint32_t w0 = (uint32_t)e->stream | ((uint32_t)e->offset << 16);
        uint32_t w1 = (uint32_t)e->type | ((uint32_t)e->method << 8) | ((uint32_t)e->usage << 16) |
            ((uint32_t)e->usage_index << 24);
        h = (h ^ w0) * 16777619u;
        h = (h ^ w1) * 16777619u;
    }
    return h ? h : 1u;
}

static void remember_decl(const d3d_decl *decl, uint32_t hash)
{
    if (!hash) return;
    for (int i = 0; i < decl_n; ++i) if (decls[i].hash == hash) return;
    if (decl_n >= (int)(sizeof decls / sizeof decls[0])) return;
    char *p = decls[decl_n].text;
    size_t cap = sizeof decls[0].text;
    int n = snprintf(p, cap, "[census] decl %08X n=%d", hash, decl ? decl->count : 0);
    if (decl && n > 0) {
        for (int i = 0; i < decl->count && (size_t)n < cap; ++i) {
            const d3d_vertex_element *e = &decl->elements[i];
            n += snprintf(p + n, cap - (size_t)n, " %u:%u,%u,%u,%u,%u,%u", (unsigned)i,
                e->stream, e->offset, e->type, e->method, e->usage, e->usage_index);
        }
    }
    decls[decl_n].hash = hash;
    decls[decl_n].logged = 0;
    ++decl_n;
}

static void fmt_text(uint32_t format, int bound, char *out, size_t n)
{
    unsigned char b0, b1, b2, b3;
    if (!bound) { snprintf(out, n, "-"); return; }
    b0 = (unsigned char)format; b1 = (unsigned char)(format >> 8);
    b2 = (unsigned char)(format >> 16); b3 = (unsigned char)(format >> 24);
    if (format > 255 && b0 > 31 && b0 < 127 && b1 > 31 && b1 < 127 && b2 > 31 && b2 < 127 && b3 > 31 && b3 < 127)
        snprintf(out, n, "%c%c%c%c", b0, b1, b2, b3);
    else
        snprintf(out, n, "%u", format);
}

static uint32_t ps_key(void *ps)
{
    char buf[16];
    if (!ps) return 0;
    for (int i = 0; i < pass_n; ++i) if (pass_map[i].ps == ps) return pass_map[i].name;
    snprintf(buf, sizeof buf, "g%08X", ((void_com_object *)ps)->guest);
    return intern(buf);
}

static uint32_t vs_key(void *vs)
{
    char buf[16];
    if (!vs) return 0;
    snprintf(buf, sizeof buf, "g%08X", ((void_com_object *)vs)->guest);
    return intern(buf);
}

static int pretransformed(const d3d_device *d)
{
    const d3d_decl *decl;
    if (d->st.fvf) return (d->st.fvf & 0x400Eu) == 0x004u;
    decl = (const d3d_decl *)d->st.decl;
    if (!decl) return 0;
    for (int i = 0; i < decl->count; ++i)
        if (decl->elements[i].usage == 9 && decl->elements[i].usage_index == 0) return 1;
    return 0;
}

static void log_verts(const cslot *s)
{
    char hex[4 * 48 * 2 + 16], floats[768], line[1200];
    size_t hn = 0;
    size_t fn = 0;
    hex[0] = floats[0] = 0;
    for (uint8_t v = 0; v < s->vert_n; ++v) {
        const uint8_t *b = s->verts + (size_t)v * s->vert_stored;
        if (v && hn + 1 < sizeof hex) hex[hn++] = ';';
        for (uint8_t i = 0; i < s->vert_stored && hn + 2 < sizeof hex; ++i)
            hn += (size_t)sprintf(hex + hn, "%02X", b[i]);
        if (s->vert_stored % 4) continue;
        if (v && fn + 1 < sizeof floats) floats[fn++] = ';';
        for (uint8_t i = 0; i + 4 <= s->vert_stored && fn + 24 < sizeof floats; i = (uint8_t)(i + 4)) {
            float f;
            memcpy(&f, b + i, 4);
            if (i && fn + 1 < sizeof floats) floats[fn++] = ',';
            fn += (size_t)snprintf(floats + fn, sizeof floats - fn, "%.8g", (double)f);
        }
    }
    hex[hn] = 0;
    snprintf(line, sizeof line, "[census] verts key=%u stride=%u n=%u stored=%u hex=%s floats=%s",
        s->id, s->vert_stride, s->vert_n, s->vert_stored, hex, floats);
    void_log("%s", line);
}

static void log_key(const cslot *s)
{
    char f0[16], f1[16], line[1024];
    const ckey *k = &s->key;
    const char *rt = k->rt_kind == 1 ? "bb" : k->rt_kind == 2 ? "tex" : "none";
    fmt_text(k->fmt0, k->flags & 4, f0, sizeof f0);
    fmt_text(k->fmt1, k->flags & 8, f1, sizeof f1);
    snprintf(line, sizeof line,
        "[census] key id=%u n=%u prim=%u verts=%u fvf=%08X decl=%08X stride=%u pt=%u ix=%u "
        "cop0=%u ca10=%u ca20=%u aop0=%u aa10=%u aa20=%u tci0=%u tex0=%u fmt0=%s "
        "cop1=%u ca11=%u ca21=%u aop1=%u aa11=%u aa21=%u tci1=%u tex1=%u fmt1=%s "
        "ab=%u src=%u dst=%u op=%u sep=%u srca=%u dsta=%u opa=%u at=%u af=%u ar=%u "
        "z=%u zw=%u cull=%u light=%u fog=%u spec=%u cw=%x sci=%u tf=%08x "
        "min=%u mag=%u mip=%u au=%u av=%u ps=%s vs=%s w=%u v=%u p=%u rt=%s rtw=%u rth=%u",
        s->id, s->count, k->prim, k->verts, k->fvf, k->decl, k->stride, k->flags & 1, (k->flags >> 1) & 1,
        k->cop0, k->ca10, k->ca20, k->aop0, k->aa10, k->aa20, k->tci0, (k->flags >> 2) & 1, f0,
        k->cop1, k->ca11, k->ca21, k->aop1, k->aa11, k->aa21, k->tci1, (k->flags >> 3) & 1, f1,
        k->ab, k->src, k->dst, k->op, k->sep, k->srca, k->dsta, k->opa, k->at, k->af, k->ar,
        k->z, k->zw, k->cull, k->light, k->fog, k->spec, k->cw, k->sci, k->tf,
        k->smin, k->smag, k->smip, k->addu, k->addv, intern_text(k->ps), intern_text(k->vs),
        k->wvp & 1, (k->wvp >> 1) & 1, (k->wvp >> 2) & 1, rt, k->rt_w, k->rt_h);
    void_log("%s", line);
}

typedef struct { uint32_t slot, count, id; } crow;

static int cmp_crow(const void *a, const void *b)
{
    const crow *x = a, *y = b;
    if (x->count > y->count) return -1;
    if (x->count < y->count) return 1;
    if (x->id < y->id) return -1;
    if (x->id > y->id) return 1;
    return 0;
}

static void census_flush_locked(const char *name)
{
    uint32_t cap = tab ? tab_mask + 1 : 0;
    uint32_t keys = 0;
    crow *rows = cap ? (crow *)malloc((size_t)cap * sizeof *rows) : NULL;
    if (rows) {
        for (uint32_t i = 0; i < cap; ++i) {
            if (!tab[i].used || !tab[i].count) continue;
            rows[keys].slot = i;
            rows[keys].count = tab[i].count;
            rows[keys].id = tab[i].id;
            ++keys;
        }
        qsort(rows, keys, sizeof *rows, cmp_crow);
    }
    void_log("[census] scene=%s draws=%u keys=%u overflow=%u", name, scene_draws, rows ? keys : 0, tab_overflow);
    for (int i = 0; i < decl_n; ++i) if (!decls[i].logged && decls[i].text[0]) {
        int used = 0;
        if (rows) for (uint32_t r = 0; r < keys; ++r) if (tab[rows[r].slot].key.decl == decls[i].hash) used = 1;
        if (used || !rows) { void_log("%s", decls[i].text); decls[i].logged = 1; }
    }
    if (rows) {
        for (uint32_t r = 0; r < keys; ++r) {
            cslot *s = &tab[rows[r].slot];
            log_key(s);
            if (s->has_verts && !s->verts_logged) { log_verts(s); s->verts_logged = 1; }
            else if (!s->has_verts && !s->verts_logged) {
                void_log("[census] verts key=%u stride=%u n=0 stored=0 novup=1", s->id, s->key.stride);
                s->verts_logged = 1;
            }
            s->count = 0;
        }
    }
    free(rows);
    scene_draws = 0;
    tab_overflow = 0;
}

static int read_scene(char *out)
{
    const char *dir = void_data_dir();
    char path[1200], line[80];
    FILE *file;
    size_t n = 0;
    if (!dir || !dir[0]) return 0;
    snprintf(path, sizeof path, "%s/d3d_scene.txt", dir);
    file = fopen(path, "r");
    if (!file) return 0;
    if (!fgets(line, sizeof line, file)) { fclose(file); return 0; }
    fclose(file);
    for (char *s = line; *s && n + 1 < sizeof scene; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c < 33 || c > 126) break;
        out[n++] = (char)c;
    }
    out[n] = 0;
    return n > 0;
}

static void census_poll(void)
{
    uint64_t now = void_perf_now_ns();
    char next[32];
    if (now - last_poll < 1000000000ull) return;
    last_poll = now;
    next[0] = 0;
    read_scene(next);
    pthread_mutex_lock(&census_mu);
    if (next[0] && strcmp(next, scene)) {
        census_flush_locked(scene);
        snprintf(scene, sizeof scene, "%s", next);
        scene_t0 = now;
        end_flushed = 0;
        void_log("[census] scene %s", scene);
    }
    if (!strcmp(scene, "end") && !end_flushed && scene_t0 && now - scene_t0 >= 1000000000ull) {
        census_flush_locked("end");
        end_flushed = 1;
    }
    pthread_mutex_unlock(&census_mu);
}

static void census_note(void *ps, void *vs, const char *tech, const char *pass)
{
    char buf[160];
    (void)vs;
    if (!void_d3d_census || !ps) return;
    snprintf(buf, sizeof buf, "%s/%s", tech ? tech : "?", pass ? pass : "?");
    pthread_mutex_lock(&census_mu);
    uint32_t id = intern(buf);
    int found = 0;
    for (int i = 0; i < pass_n; ++i) if (pass_map[i].ps == ps) { pass_map[i].name = id; found = 1; break; }
    if (!found && pass_n < (int)(sizeof pass_map / sizeof pass_map[0])) {
        pass_map[pass_n].ps = ps;
        pass_map[pass_n].name = id;
        ++pass_n;
    }
    pthread_mutex_unlock(&census_mu);
}

static void take_verts(cslot *s, const void *data, uint32_t stride, uint32_t vertex_count)
{
    uint32_t n, stored;
    if (s->has_verts || s->verts_logged || !data || !stride || !vertex_count) return;
    n = vertex_count < 4 ? vertex_count : 4;
    stored = stride > 48 ? 48 : stride;
    for (uint32_t v = 0; v < n; ++v) memcpy(s->verts + (size_t)v * stored, (const uint8_t *)data + (size_t)v * stride, stored);
    s->vert_n = (uint8_t)n;
    s->vert_stored = (uint8_t)stored;
    s->vert_stride = stride;
    s->has_verts = 1;
}

void d3d_census_draw(d3d_device *d, uint32_t primitive, uint32_t vertex_count, int indexed,
    const void *up_vertices, uint32_t up_stride)
{
    ckey key;
    const d3d_decl *decl;
    d3d_surface *rt;
    d3d_texture *t0, *t1;
    cslot *s;
    uint32_t stride, tg0, tg1, rg;
    uint64_t now;
    if (!d) return;
    census_poll();
    memset(&key, 0, sizeof key);
    decl = (const d3d_decl *)d->st.decl;
    stride = up_vertices ? up_stride : d->st.stream_stride[0];
    t0 = (d3d_texture *)d->st.textures[0];
    t1 = (d3d_texture *)d->st.textures[1];
    rt = d->rt[0];
    key.prim = primitive;
    key.verts = vertex_count;
    key.fvf = d->st.fvf;
    key.decl = decl_fp(decl);
    key.stride = stride;
    if (pretransformed(d)) key.flags |= 1;
    if (indexed) key.flags |= 2;
    if (t0) key.flags |= 4;
    if (t1) key.flags |= 8;
    key.cop0 = d->st.tss[0][1]; key.ca10 = d->st.tss[0][2]; key.ca20 = d->st.tss[0][3];
    key.aop0 = d->st.tss[0][4]; key.aa10 = d->st.tss[0][5]; key.aa20 = d->st.tss[0][6]; key.tci0 = d->st.tss[0][11];
    key.cop1 = d->st.tss[1][1]; key.ca11 = d->st.tss[1][2]; key.ca21 = d->st.tss[1][3];
    key.aop1 = d->st.tss[1][4]; key.aa11 = d->st.tss[1][5]; key.aa21 = d->st.tss[1][6]; key.tci1 = d->st.tss[1][11];
    key.fmt0 = t0 ? t0->format : 0;
    key.fmt1 = t1 ? t1->format : 0;
    key.ab = d->st.rs[27]; key.src = d->st.rs[19]; key.dst = d->st.rs[20]; key.op = d->st.rs[171];
    key.sep = d->st.rs[206]; key.srca = d->st.rs[207]; key.dsta = d->st.rs[208]; key.opa = d->st.rs[209];
    key.at = d->st.rs[15]; key.af = d->st.rs[25]; key.ar = d->st.rs[24];
    key.z = d->st.rs[7]; key.zw = d->st.rs[14]; key.cull = d->st.rs[22]; key.light = d->st.rs[137];
    key.fog = d->st.rs[28]; key.spec = d->st.rs[29]; key.cw = d->st.rs[168]; key.sci = d->st.rs[174];
    key.tf = d->st.rs[60];
    key.smin = d->st.ss[0][6]; key.smag = d->st.ss[0][5]; key.smip = d->st.ss[0][7];
    key.addu = d->st.ss[0][1]; key.addv = d->st.ss[0][2];
    if (mat_ident(d->st.transforms[256])) key.wvp |= 1;
    if (mat_ident(d->st.transforms[2])) key.wvp |= 2;
    if (mat_ident(d->st.transforms[3])) key.wvp |= 4;
    if (rt && rt == d->backbuffer) key.rt_kind = 1;
    else if (rt) key.rt_kind = 2;
    if (rt) { key.rt_w = rt->width; key.rt_h = rt->height; }
    tg0 = t0 ? t0->com.guest : 0;
    tg1 = t1 ? t1->com.guest : 0;
    rg = rt ? rt->com.guest : 0;

    pthread_mutex_lock(&census_mu);
    remember_decl(decl, key.decl);
    key.ps = ps_key((void *)d->st.ps);
    key.vs = vs_key((void *)d->st.vs);
    s = tab_find(&key);
    now = void_perf_now_ns();
    if (!s) ++tab_overflow;
    else {
        ++s->count;
        ++scene_draws;
        take_verts(s, up_vertices, stride, vertex_count);
    }
    if (d->frame != cur_frame) {
        if (capturing) {
            void_log("[census] order end scene=%s frame=%u n=%u", cap_scene, cur_frame, cap_n);
            capturing = 0;
        }
        cur_frame = d->frame;
        if (scene_t0 && now - scene_t0 >= 15000000000ull) {
            int want = 0;
            if (!did_title && !strcmp(scene, "title")) { want = 1; did_title = 1; }
            if (!did_play && !strcmp(scene, "play")) { want = 1; did_play = 1; }
            if (want) {
                capturing = 1;
                cap_n = 0;
                snprintf(cap_scene, sizeof cap_scene, "%s", scene);
                void_log("[census] order begin scene=%s frame=%u elapsed_s=%u", scene, d->frame,
                    (unsigned)((now - scene_t0) / 1000000000ull));
            }
        }
    }
    if (capturing && s && cap_n < 8192u) {
        void_log("[census] order i=%u key=%u tex=%08X tex1=%08X rt=%08X verts=%u",
            cap_n, s->id, tg0, tg1, rg, vertex_count);
        ++cap_n;
    }
    pthread_mutex_unlock(&census_mu);
}

void void_d3d_census_init(void)
{
    const char *env = getenv("VOID_D3D_CENSUS");
    void_d3d_census = env && env[0] == '1' && env[1] == 0;
    if (!void_d3d_census) return;
    pthread_mutex_lock(&census_mu);
    intern("none");
    scene_t0 = void_perf_now_ns();
    pthread_mutex_unlock(&census_mu);
    d3d_census_set_note(census_note);
    void_log("[census] enabled");
}

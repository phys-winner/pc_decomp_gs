/* VOID_D3D_CALLERS=1: histogram of D3D9/D3DX calls by guest return address.
 * The flag is read once. With it unset, each COM method and each d3d9/d3dx
 * export is one not-taken branch (other exports compile the branch away).
 *
 * The dword at guest ESP on entry is the return address the lifter pushed
 * (ARG skips it). This port's lifter pushes the dummy RECOMP_RETADDR, so when
 * that slot is not an address inside a lifted image the caller is recovered
 * from the host return PC via the local symbol sub_XXXXXXXX. */
#define _GNU_SOURCE
#include "host.h"
#include "com.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int void_d3d_callers;

enum { KIND_DEV, KIND_TEX, KIND_SURF, KIND_VB, KIND_IB, KIND_EFFECT, KIND_SPRITE, KIND_FONT, KIND_OTHER, KIND_N };
static uint32_t created[KIND_N];

static int kind_of(const char *name)
{
    if (!name) return -1;
    if (strncmp(name, "IDirect3D", 9) && strncmp(name, "ID3DX", 5)) return -1;
    if (!strcmp(name, "IDirect3DDevice9")) return KIND_DEV;
    if (!strcmp(name, "IDirect3DTexture9") || !strcmp(name, "IDirect3DCubeTexture9") ||
        !strcmp(name, "IDirect3DVolumeTexture9")) return KIND_TEX;
    if (!strcmp(name, "IDirect3DSurface9") || !strcmp(name, "IDirect3DVolume9")) return KIND_SURF;
    if (!strcmp(name, "IDirect3DVertexBuffer9")) return KIND_VB;
    if (!strcmp(name, "IDirect3DIndexBuffer9")) return KIND_IB;
    if (!strcmp(name, "ID3DXEffect")) return KIND_EFFECT;
    if (!strcmp(name, "ID3DXSprite")) return KIND_SPRITE;
    if (!strcmp(name, "ID3DXFont")) return KIND_FONT;
    return KIND_OTHER;
}

void void_d3d_count_create(const char *name)
{
    int kind = kind_of(name);
    if (kind >= 0) __atomic_fetch_add(&created[kind], 1, __ATOMIC_RELAXED);
}

/* ------------------------------------------------ guest caller from host PC */
typedef struct __attribute__((packed)) {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} ElfEhdr;

typedef struct __attribute__((packed)) {
    uint32_t name, type;
    uint64_t flags, addr, off, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
} ElfShdr;

typedef struct __attribute__((packed)) {
    uint32_t name;
    uint8_t info, other;
    uint16_t shndx;
    uint64_t value, size;
} ElfSym;

typedef struct { uintptr_t start; uintptr_t end; uint32_t guest; } caller_sym;

static caller_sym *caller_syms;
static int caller_nsyms;
static int caller_map_ready;

static int parse_sub_va(const char *name, uint32_t *va)
{
    if (strncmp(name, "sub_", 4)) return 0;
    uint32_t value = 0;
    const char *s = name + 4;
    for (int i = 0; i < 8; ++i) {
        char c = s[i];
        int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
            c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return 0;
        value = (value << 4) | (uint32_t)digit;
    }
    if (s[8] != 0 && s[8] != '.') return 0;
    *va = value;
    return 1;
}

static int cmp_caller(const void *a, const void *b)
{
    const caller_sym *x = a, *y = b;
    if (x->start < y->start) return -1;
    if (x->start > y->start) return 1;
    return 0;
}

/* The library is often mapped out of the APK, so maps names base.apk rather
 * than libgriefsyndrome.so. Match the mapping that holds this function. */
static int maps_so_path(char *out, size_t cap)
{
    FILE *file = fopen("/proc/self/maps", "r");
    if (!file) return 0;
    char line[1024];
    uintptr_t needle = (uintptr_t)&void_d3d_callers_init;
    int found = 0;
    while (fgets(line, sizeof line, file)) {
        char *dash = strchr(line, '-');
        if (!dash) continue;
        uintptr_t start = (uintptr_t)strtoull(line, NULL, 16);
        uintptr_t end = (uintptr_t)strtoull(dash + 1, NULL, 16);
        if (needle < start || needle >= end) continue;
        char *path = strchr(line, '/');
        if (!path) continue;
        size_t n = strlen(path);
        while (n && (path[n - 1] == '\n' || path[n - 1] == '\r' || path[n - 1] == ' ')) path[--n] = 0;
        snprintf(out, cap, "%s", path);
        found = 1;
        break;
    }
    fclose(file);
    return found;
}

static void load_caller_map(void)
{
    caller_map_ready = 1;
    char path[1024];
    if (!maps_so_path(path, sizeof path)) {
        void_log("[d3dcallers] caller map: library path not in /proc/self/maps");
        return;
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        void_log("[d3dcallers] caller map: cannot open %s", path);
        return;
    }
    if (fseek(file, 0, SEEK_END)) { fclose(file); return; }
    long file_n = ftell(file);
    if (file_n <= 0 || file_n > 80L << 20) {
        void_log("[d3dcallers] caller map: %s size %ld", path, file_n);
        fclose(file);
        return;
    }
    uint8_t *image = (uint8_t *)malloc((size_t)file_n);
    if (!image || fseek(file, 0, SEEK_SET) || fread(image, 1, (size_t)file_n, file) != (size_t)file_n) {
        free(image);
        fclose(file);
        return;
    }
    fclose(file);
    size_t elf_off = 0;
    if ((size_t)file_n < sizeof(ElfEhdr) || memcmp(image, "\177ELF", 4)) {
        int found_elf = 0;
        for (size_t i = 0; i + 5 < (size_t)file_n; ++i) {
            if (image[i] == 0x7f && image[i + 1] == 'E' && image[i + 2] == 'L' && image[i + 3] == 'F' && image[i + 4] == 2) {
                elf_off = i;
                found_elf = 1;
                break;
            }
        }
        if (!found_elf) {
            void_log("[d3dcallers] caller map: no ELF in %s", path);
            free(image);
            return;
        }
    }
    ElfEhdr eh;
    if (elf_off + sizeof eh > (size_t)file_n) { free(image); return; }
    memcpy(&eh, image + elf_off, sizeof eh);
    if (eh.ident[4] != 2 || eh.shentsize < sizeof(ElfShdr) || !eh.shnum || !eh.shoff) {
        void_log("[d3dcallers] caller map: %s ELF at %zu is not ELF64", path, elf_off);
        free(image);
        return;
    }
    if (eh.shnum > 4096) eh.shnum = 4096;
    ElfShdr *sh = (ElfShdr *)calloc(eh.shnum, sizeof *sh);
    if (!sh) { free(image); return; }
    for (uint16_t i = 0; i < eh.shnum; ++i) {
        size_t at = elf_off + (size_t)eh.shoff + (size_t)i * eh.shentsize;
        if (at + sizeof sh[i] > (size_t)file_n) { free(sh); free(image); return; }
        memcpy(&sh[i], image + at, sizeof sh[i]);
    }
    int sym_i = -1;
    for (uint16_t i = 0; i < eh.shnum; ++i) if (sh[i].type == 2) sym_i = (int)i; /* SHT_SYMTAB */
    if (sym_i < 0 || sh[sym_i].link >= eh.shnum || !sh[sym_i].entsize) {
        void_log("[d3dcallers] caller map: no symbol table in %s", path);
        free(sh);
        free(image);
        return;
    }
    ElfShdr *symtab = &sh[sym_i];
    ElfShdr *strtab = &sh[symtab->link];
    if (symtab->size > 64u << 20 || strtab->size > 32u << 20 ||
        elf_off + strtab->off + strtab->size > (size_t)file_n ||
        elf_off + symtab->off + symtab->size > (size_t)file_n) {
        free(sh);
        free(image);
        return;
    }
    char *strings = (char *)malloc((size_t)strtab->size + 1);
    uint8_t *raw = (uint8_t *)malloc((size_t)symtab->size);
    if (!strings || !raw) {
        free(strings);
        free(raw);
        free(sh);
        free(image);
        return;
    }
    memcpy(strings, image + elf_off + (size_t)strtab->off, (size_t)strtab->size);
    memcpy(raw, image + elf_off + (size_t)symtab->off, (size_t)symtab->size);
    strings[strtab->size] = 0;
    free(image);
    uint64_t self_value = 0;
    int have_self = 0;
    uint32_t nsym = (uint32_t)(symtab->size / symtab->entsize);
    caller_sym *syms = (caller_sym *)calloc(nsym, sizeof *syms);
    int count = 0;
    if (syms) {
        for (uint32_t i = 0; i < nsym; ++i) {
            ElfSym sym;
            memset(&sym, 0, sizeof sym);
            memcpy(&sym, raw + (size_t)i * (size_t)symtab->entsize,
                symtab->entsize < sizeof sym ? (size_t)symtab->entsize : sizeof sym);
            if ((sym.info & 0xF) != 2 || !sym.value || sym.name >= strtab->size) continue; /* STT_FUNC */
            const char *name = strings + sym.name;
            if (!strcmp(name, "void_d3d_callers_init")) { self_value = sym.value; have_self = 1; }
            uint32_t guest = 0;
            if (!parse_sub_va(name, &guest) || !sym.size) continue;
            syms[count].start = (uintptr_t)sym.value;
            syms[count].end = (uintptr_t)(sym.value + sym.size);
            syms[count].guest = guest;
            ++count;
        }
    }
    free(raw);
    free(strings);
    free(sh);
    if (!have_self || !syms) {
        void_log("[d3dcallers] caller map: bias symbol missing (%d functions)", count);
        free(syms);
        return;
    }
    uintptr_t bias = (uintptr_t)&void_d3d_callers_init - (uintptr_t)self_value;
    for (int i = 0; i < count; ++i) { syms[i].start += bias; syms[i].end += bias; }
    qsort(syms, (size_t)count, sizeof *syms, cmp_caller);
    caller_syms = syms;
    caller_nsyms = count;
    void_log("[d3dcallers] caller map: %d symbols", count);
}

static uint32_t guest_caller(const void *pc)
{
    if (!caller_map_ready) load_caller_map();
    if (!caller_syms || !pc) return 0;
    uintptr_t address = (uintptr_t)pc;
    int lo = 0, hi = caller_nsyms;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (caller_syms[mid].start <= address) lo = mid + 1; else hi = mid;
    }
    if (!lo) return 0;
    caller_sym *sym = &caller_syms[lo - 1];
    if (address < sym->start || address >= sym->end) return 0;
    return sym->guest;
}

/* --------------------------------------------------------------- histogram */
typedef struct {
    const char *method;
    uint32_t ret, count, logged;
} hist_slot;

static hist_slot *hist;
static uint32_t hist_mask, hist_used;
static pthread_mutex_t hist_lock = PTHREAD_MUTEX_INITIALIZER;
static char scene[64];
static uint64_t last_poll_ns, last_flush_ns;
static int drawup_checked;

static uint64_t mono_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static const char *intern_method(const char *text)
{
    static const char **table;
    static int count, cap;
    static const char overflow[] = "(name)";
    for (int i = 0; i < count; ++i) if (!strcmp(table[i], text)) return table[i];
    if (count == cap) {
        int next = cap ? cap * 2 : 256;
        const char **grown = (const char **)realloc(table, (size_t)next * sizeof *grown);
        if (!grown) return overflow;
        table = grown;
        cap = next;
    }
    char *copy = strdup(text);
    if (!copy) return overflow;
    table[count++] = copy;
    return copy;
}

static uint32_t mix_key(const char *method, uint32_t ret)
{
    uint32_t h = (uint32_t)(uintptr_t)method ^ (ret * 0x9E3779B1u);
    h ^= h >> 16;
    return h;
}

static void hist_grow(void)
{
    uint32_t cap = hist ? (hist_mask + 1) * 2 : 4096;
    hist_slot *next = (hist_slot *)calloc(cap, sizeof *next);
    if (!next) return;
    uint32_t mask = cap - 1;
    if (hist) {
        for (uint32_t i = 0; i <= hist_mask; ++i) {
            if (!hist[i].method) continue;
            uint32_t slot = mix_key(hist[i].method, hist[i].ret) & mask;
            while (next[slot].method) slot = (slot + 1) & mask;
            next[slot] = hist[i];
        }
        free(hist);
    }
    hist = next;
    hist_mask = mask;
}

static void hist_add(const char *method, uint32_t ret)
{
    if (!hist || hist_used * 4 > hist_mask) hist_grow();
    if (!hist) return;
    uint32_t slot = mix_key(method, ret) & hist_mask;
    for (;;) {
        if (!hist[slot].method) {
            hist[slot].method = method;
            hist[slot].ret = ret;
            hist[slot].count = 1;
            ++hist_used;
            return;
        }
        if (hist[slot].method == method && hist[slot].ret == ret) { ++hist[slot].count; return; }
        slot = (slot + 1) & hist_mask;
    }
}

typedef struct { const char *method; uint32_t ret, count; } hist_row;

static int cmp_row(const void *a, const void *b)
{
    const hist_row *x = a, *y = b;
    int order = strcmp(x->method, y->method);
    if (order) return order;
    if (x->ret < y->ret) return -1;
    if (x->ret > y->ret) return 1;
    return 0;
}

static void log_objects(void)
{
    uint32_t n[KIND_N];
    for (int i = 0; i < KIND_N; ++i) n[i] = __atomic_load_n(&created[i], __ATOMIC_RELAXED);
    void_log("[d3dcallers] objects created: dev=%u tex=%u surf=%u vb=%u ib=%u effect=%u sprite=%u font=%u other=%u",
        n[KIND_DEV], n[KIND_TEX], n[KIND_SURF], n[KIND_VB], n[KIND_IB], n[KIND_EFFECT], n[KIND_SPRITE],
        n[KIND_FONT], n[KIND_OTHER]);
}

void void_d3d_callers_log_objects_once(uint32_t frame)
{
    static int logged;
    if (logged || frame < 600) return;
    logged = 1;
    log_objects();
}

void void_d3d_callers_flush(void)
{
    if (!void_d3d_callers) return;
    pthread_mutex_lock(&hist_lock);
    uint32_t cap = hist ? hist_mask + 1 : 0;
    hist_row *rows = cap ? (hist_row *)malloc((size_t)cap * sizeof *rows) : NULL;
    uint32_t n = 0;
    if (rows) {
        for (uint32_t i = 0; i < cap; ++i) {
            if (!hist[i].method || hist[i].count == hist[i].logged) continue;
            rows[n].method = hist[i].method;
            rows[n].ret = hist[i].ret;
            rows[n].count = hist[i].count;
            hist[i].logged = hist[i].count;
            ++n;
        }
    }
    pthread_mutex_unlock(&hist_lock);
    if (rows && n) {
        qsort(rows, n, sizeof *rows, cmp_row);
        for (uint32_t i = 0; i < n; ++i)
            void_log("[d3dcallers] %s ret=0x%08X n=%u", rows[i].method, rows[i].ret, rows[i].count);
    }
    free(rows);
    log_objects();
    last_flush_ns = mono_ns();
}

static void poll_scene(uint64_t now)
{
    if (now - last_poll_ns < 1000000000ull) return;
    last_poll_ns = now;
    const char *dir = void_data_dir();
    if (!dir || !dir[0]) return;
    char path[1200], line[64];
    snprintf(path, sizeof path, "%s/d3d_scene.txt", dir);
    FILE *file = fopen(path, "r");
    if (!file) return;
    if (!fgets(line, sizeof line, file)) { fclose(file); return; }
    fclose(file);
    line[strcspn(line, "\r\n")] = 0;
    if (!line[0] || !strcmp(line, scene)) return;
    void_d3d_callers_flush();
    snprintf(scene, sizeof scene, "%s", line);
    void_log("[d3dcallers] scene %s", scene);
}

static int d3d_iface(const char *name)
{
    return !strncmp(name, "IDirect3D", 9) || !strncmp(name, "ID3DX", 5);
}

static uint32_t call_ret(void *pc)
{
    uint32_t stacked = MEM32(g_esp);
    /* 0xDEAD0000 is the lifter's dummy return address, not a guest call site. */
    if (stacked != 0xDEAD0000u && void_guest_image(stacked)) return stacked;
    uint32_t caller = guest_caller(pc);
    return caller ? caller : stacked;
}

uint32_t void_gsr_caller(const void *pc) { return call_ret((void *)pc); }

static void note(const char *method, void *pc)
{
    uint32_t ret = call_ret(pc);
    if (!drawup_checked && strstr(method, "DrawPrimitiveUP")) {
        drawup_checked = 1;
        void_log("[d3dcallers] check DrawPrimitiveUP stack_ret=0x%08X caller=0x%08X pc=%p",
            MEM32(g_esp), ret, pc);
    }
    pthread_mutex_lock(&hist_lock);
    hist_add(intern_method(method), ret);
    pthread_mutex_unlock(&hist_lock);
    uint64_t now = mono_ns();
    poll_scene(now);
    if (now - last_flush_ns >= 10000000000ull) void_d3d_callers_flush();
}

void void_d3d_note_com(const char *method, void *return_pc)
{
    if (__builtin_expect(!void_d3d_callers, 1)) return;
    const char *iface = void_com_class_name(MEM32(g_esp + 4));
    if (!iface || !d3d_iface(iface)) return;
    char text[160];
    snprintf(text, sizeof text, "%s::%s", iface, method);
    note(text, return_pc);
}

void void_d3d_note_export(const char *dll, const char *name, void *return_pc)
{
    if (__builtin_expect(!void_d3d_callers, 1)) return;
    char text[160];
    snprintf(text, sizeof text, "%s!%s", dll, name);
    note(text, return_pc);
}

void void_d3d_callers_init(void)
{
    const char *env = getenv("VOID_D3D_CALLERS");
    void_d3d_callers = env && env[0] == '1' && env[1] == 0;
    if (void_d3d_callers) void_log("[d3dcallers] enabled");
}

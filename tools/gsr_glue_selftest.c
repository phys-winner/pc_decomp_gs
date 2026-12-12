/* Exercise the production native shader cells and device ABI without GL. */
static unsigned char test_memory[1 << 20];
#define VOID_GUEST_BASE ((uintptr_t)test_memory)
#include "../app/native/host/gsr_glue.c"
#include <assert.h>
uint8_t *g_guest_mem = test_memory;
uint32_t g_esp, g_eax;
static uint32_t heap_at = 0x10000;
static gsr_saved_state logical;
static unsigned unknown_logs, allocations, frees, renderer_updates;
static void_fn thunk_functions[16];
static unsigned thunk_count;
static uint8_t released[1 << 20];
uint32_t void_thunk(void_fn fn, const char *name) {
    assert(thunk_count < 16); thunk_functions[thunk_count++] = fn; return 0x9000 + thunk_count * 4;
}
static void invoke(uint32_t object, unsigned slot) {
    uint32_t vt = MEM32(object); assert(vt && void_vm_readable(vt + slot*4,4));
    uint32_t address = MEM32(vt + slot*4);
    assert(address > 0x9000 && (address-0x9000)/4 <= thunk_count);
    thunk_functions[(address-0x9000)/4-1]();
}

uint32_t void_galloc(uint32_t size) { uint32_t p = heap_at; ++allocations; heap_at += (size+7)&~7u; assert(heap_at < sizeof test_memory); return p; }
void void_gfree(uint32_t p) { assert(p && !released[p]); released[p]=1; ++frees; }
int void_vm_readable(uint32_t p, uint32_t size) { return p && (uint64_t)p+size <= sizeof test_memory && !released[p]; }
int void_vm_writable(uint32_t p, uint32_t size) { return void_vm_readable(p,size) && !(p < 0xA00 && (uint64_t)p+size > 0x900); }
uint32_t gsr_poison_vtable(int iface) { return 0x800 + iface*4; }
void void_log(const char *fmt, ...) { if (strstr(fmt,"unknown pixel shader")) ++unknown_logs; }
void gsr_tex_free(uint32_t id) { assert(0); }
void gsr_fx_free(void *p) { assert(0); }
void gsr_set_filter(const gsr_filter *f) { logical.filter = *f; }
void gsr_get_filter(gsr_filter *f) { *f = logical.filter; }
void gsr_capture_state(gsr_saved_state *s) { *s = logical; }
void gsr_set_pixel_shader(uint32_t mode,const float *b) { ++renderer_updates; logical.filter.mode=mode; if(mode) memcpy(logical.filter.blend,b,16); }
void gsr_set_pixel_constants(const float *b) { ++renderer_updates; memcpy(logical.filter.blend,b,16); }
uint32_t gsr_texture_generation(uint32_t id) { return id ? id+100 : 0; }
void gsr_capture_masked(gsr_saved_state *s,const gsr_state_mask *m) { *s=logical; }
void gsr_apply_masked(const gsr_saved_state *s,const gsr_state_mask *m) {
    for(unsigned i=0;i<210;++i) if(m->rs[i]) logical.rs[i]=s->rs[i];
    if(m->filter) logical.filter=s->filter;
}
void gsr_set_rs(uint32_t i,uint32_t v) { if(i<210) logical.rs[i]=v; }

void gsr_apply_state(const gsr_saved_state *s) { logical = *s; }
void gsr_flush(void) {}
static void args(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    g_esp = 0x100;
    MEM32(g_esp+4)=a; MEM32(g_esp+8)=b; MEM32(g_esp+12)=c; MEM32(g_esp+16)=d;
}
int main(void)
{
    memcpy(GPTR(0x740),IID_IDirect3DPixelShader9,16);
    uint32_t handles[12];
    for (unsigned i=0;i<12;++i) {
        handles[i]=gsr_shader_handle(i+1);
        assert(handles[i] && handles[i]==gsr_shader_handle(i+1));
        for (unsigned j=0;j<i;++j) assert(handles[i]!=handles[j]);
        args(0,handles[i],0,0); gsr_dev_set_ps();
        assert(!g_eax && logical.filter.mode==i+1);
        args(0,0x500,0,0); gsr_dev_get_ps();
        assert(!g_eax && MEM32(0x500)==handles[i]);
        args(handles[i],0x740,0x504,0); invoke(handles[i],0);
        assert(!g_eax && MEM32(0x504)==handles[i]);
        args(handles[i],0,0,0); invoke(handles[i],1);
        for (int n=0;n<6;++n) { args(handles[i],0,0,0); invoke(handles[i],2); }
        assert(cell_from(handles[i]));
    }
    for (uint32_t i=0;i<fx_blob_count;++i) {
        if (!fx_pixel_filter_modes[i]) continue;
        memcpy(GPTR(0x80000),fx_blobs[i].data,fx_blobs[i].size);
        args(0,0x80000,0x700,0); gsr_dev_create_ps();
        assert(!g_eax && MEM32(0x700)==handles[fx_pixel_filter_modes[i]-1]);
    }
    args(handles[0],0,0x700,0); invoke(handles[0],4);
    assert(!g_eax && MEM32(0x700)==fx_blobs[1].size);
    args(handles[0],0x80000,0x700,0); invoke(handles[0],4);
    assert(!g_eax && !memcmp(GPTR(0x80000),fx_blobs[1].data,fx_blobs[1].size));
    args(handles[0],0x708,0,0); invoke(handles[0],3); assert(!g_eax);
    int refs = cell_from(handles[0])->refs;
    args(handles[0],0x740,0x900,0); invoke(handles[0],0); assert(g_eax==D3DERR_INVALIDCALL_ && cell_from(handles[0])->refs==refs);
    memset(GPTR(0x760),0x77,16);
    args(handles[0],0x760,0x504,0); invoke(handles[0],0); assert(g_eax==0x80004002u && MEM32(0x504)==0);
    args(0,0,0x700,0); gsr_dev_create_ps(); assert(g_eax==D3DERR_INVALIDCALL_);
    args(0,0xFFFFFFF8u,0x700,0); gsr_dev_create_ps(); assert(g_eax==D3DERR_INVALIDCALL_);
    args(0,0x80000,0x900,0); gsr_dev_create_ps(); assert(g_eax==D3DERR_INVALIDCALL_);
    float b[4]={.2f,.4f,.6f,.8f}; memcpy(GPTR(0x600),b,16);
    args(0,0,0x600,1); gsr_dev_set_psc_f();
    assert(!g_eax && !memcmp(logical.filter.blend,b,16));
    args(0,0,0x620,1); gsr_dev_get_psc_f();
    assert(!g_eax && !memcmp(GPTR(0x620),b,16));
    const uint32_t bad[][3]={{224,0x600,1},{225,0x600,0},{0,0x600,0xFFFFFFFFu},{0,0,1},{0,0xFFFFFFF8u,1}};
    for (unsigned i=0;i<sizeof bad/sizeof bad[0];++i) {
        args(0,bad[i][0],bad[i][1],bad[i][2]); gsr_dev_set_psc_f();
        assert(g_eax==D3DERR_INVALIDCALL_ && !memcmp(logical.filter.blend,b,16));
    }
    args(0,224,0,0); gsr_dev_set_psc_f(); assert(!g_eax);
    args(0,1,0x680,0); gsr_dev_stateblock(59);
    assert(!g_eax); uint32_t block=MEM32(0x680);
    args(0,0,0,0); gsr_dev_reset(); assert(!bound_ps && !logical.filter.mode);
    args(block,0,0,0); gsr_block_slot(5);
    assert(bound_ps==handles[11] && logical.filter.mode==12 && !memcmp(ps_constants[0],b,16));
    args(block,0,0,0); gsr_cell_release_hook(); assert(!cell_from(block));
    assert(released[block]);
    unsigned balance=allocations-frees;
    for(unsigned i=0;i<200;++i) {
        args(0,3,0x680,0); gsr_dev_stateblock(59); block=MEM32(0x680);
        gsr_shader_bind(handles[i%12]);
        uint32_t saved_ps=bound_ps;
        args(block,0,0,0); gsr_block_slot(5); assert(bound_ps==saved_ps);
        args(block,0,0,0); gsr_cell_release_hook();
    }
    assert(allocations-frees==balance);
    uint32_t before=bound_ps;
    args(0,0,0,0); gsr_dev_stateblock(60);
    args(0,handles[0],0,0); gsr_dev_set_ps();
    args(0,19,7,0); gsr_dev_set_rs();
    assert(bound_ps==before && logical.rs[19]!=7);
    unsigned pre_end_allocations=allocations;
    args(0,0x900,0,0); gsr_dev_stateblock(61);
    assert(g_eax==D3DERR_INVALIDCALL_ && recording_state && allocations==pre_end_allocations);
    args(0,0x680,0,0); gsr_dev_stateblock(61); block=MEM32(0x680);
    args(block,0,0,0); gsr_block_slot(5); assert(bound_ps==handles[0] && logical.rs[19]==7);
    args(block,0,0,0); gsr_cell_release_hook();
    gsr_shader_bind(handles[1]);
    unsigned filtered_updates=renderer_updates;
    for(unsigned i=0;i<1000;++i) { args(0,handles[1],0,0); gsr_dev_set_ps(); args(0,0,0x600,1); gsr_dev_set_psc_f(); }
    assert(renderer_updates==filtered_updates);
    gsr_shader_bind(0);
    unsigned updates=renderer_updates;
    for(unsigned i=0;i<1000;++i) { args(0,0,0,0); gsr_dev_set_ps(); args(0,0,0x600,1); gsr_dev_set_psc_f(); }
    assert(renderer_updates==updates);
    uint32_t unknown=gsr_shader_handle(32+15);
    gsr_shader_bind(unknown); gsr_shader_bind(unknown);
    assert(!logical.filter.mode && unknown_logs==1);
    gsr_shader_bind(0); assert(!logical.filter.mode && !bound_ps);
    puts("PASS: native shader handles, QI/AddRef/Release/GetPS, constant bounds, reset/state-block restoration, unknown fallback");
    return 0;
}

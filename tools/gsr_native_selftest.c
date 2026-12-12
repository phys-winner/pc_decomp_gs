/* End-to-end native effect/cell tests with the real renderer and GLES context. */
static unsigned char test_memory[8 << 20];
#define VOID_GUEST_BASE ((uintptr_t)test_memory)
#define main renderer_cases_main
#include "gsr_host_selftest.c"
#undef main
#include "../app/native/host/gsr_glue.c"
#include "../app/native/host/d3dx43_effect.c"
uint8_t *g_guest_mem = test_memory;
uint32_t g_esp, g_eax, g_esi, d3d_constant_generation;
static uint32_t heap_at=0x10000, allocated, freed;
static void_fn functions[16];
static unsigned function_count;
static uint8_t dead[8<<20];
uint32_t void_galloc(uint32_t n) { uint32_t p=heap_at; heap_at+=(n+7)&~7u; ++allocated; assert(heap_at<sizeof test_memory); return p; }
void void_gfree(uint32_t p) { assert(p && !dead[p]); dead[p]=1; ++freed; }
int void_vm_readable(uint32_t p,uint32_t n) { return p && (uint64_t)p+n<=sizeof test_memory && !dead[p]; }
int void_vm_writable(uint32_t p,uint32_t n) { return void_vm_readable(p,n) && !(p<0xA00 && (uint64_t)p+n>0x900); }
uint32_t void_gstrdup(const char *s) { uint32_t p=void_galloc(strlen(s)+1); strcpy(GPTR(p),s); return p; }
uint32_t void_thunk(void_fn fn,const char *name) { assert(function_count<16); functions[function_count++]=fn; return 0x9000+function_count*4; }
uint32_t gsr_poison_vtable(int iface) { assert(iface!=11); return 0x800; } /* non-shader fixtures only */
uint32_t void_com_addref(void_com_object *p) { assert(0); return 0; }
void *void_com_host(uint32_t p) { assert(0); return NULL; }
uint32_t void_call_guest(uint32_t p,int n,const uint32_t *a,int pops) { assert(0); return 0; }
static void args(uint32_t a,uint32_t b,uint32_t c,uint32_t d) { g_esp=0x100; MEM32(0x104)=a; MEM32(0x108)=b; MEM32(0x10C)=c; MEM32(0x110)=d; }
static void indirect(uint32_t object,unsigned slot) {
    uint32_t vt=MEM32(object); assert(vt);
    uint32_t target=MEM32(vt+slot*4); assert(target>0x9000 && (target-0x9000)/4<=function_count);
    functions[(target-0x9000)/4-1]();
}
int main(void)
{
    assert(renderer_cases_main()==0);
    gsr_cell *device=cell_alloc(IF_DEVICE);
    MEM32(0x900)=0xFEFF0901;
    fx_effect *e=gsr_fx_build(device->guest,0x900,26640,0); assert(e);
    gsr_fx_use(e);
    args(0,FX_PARAM_MAGIC+10,0x300,0); assert(fx_GetPixelShader_impl()==0);
    uint32_t shader=MEM32(0x300); assert(MEM32(shader)==gsr_pixel_shader_vtable());
    memcpy(GPTR(0x740),IID_IDirect3DPixelShader9,16);
    args(shader,0x740,0x304,0); indirect(shader,0); assert(!g_eax && MEM32(0x304)==shader);
    args(shader,0,0,0); indirect(shader,1); assert(g_eax>1);
    args(shader,0,0,0); indirect(shader,2); assert(g_eax>0);
    args(shader,0x308,0,0); indirect(shader,3); assert(!g_eax && MEM32(0x308)==device->guest);
    args(shader,0,0x30C,0); indirect(shader,4); assert(!g_eax && MEM32(0x30C)==fx_blobs[11].size);
    args(shader,0x80000,0x30C,0); indirect(shader,4); assert(!g_eax && !memcmp(GPTR(0x80000),fx_blobs[11].data,fx_blobs[11].size));
    args(0,FX_TECHNIQUE_MAGIC+2,0,0); uint32_t pass=fx_GetPass_impl();
    args(0,pass,0x320,0); assert(fx_GetPassDesc_impl()==0);
    gsr_shader_bind(shader); float b[4]={.2f,.4f,.6f,.8f}; gsr_shader_constants(0,b,1);
    uint32_t original_tex=gsr_tex_create(1,1,GSR_FMT_A8R8G8B8,0);
    gsr_set_texture(0,original_tex);
    gsr_filter previous; gsr_get_filter(&previous);
    args(0,0,0,0); assert(fx_CommitChanges_impl()==0 && gsr_get_texture(0)==original_tex);
    unsigned balance=allocated-freed, alloc_before=allocated;
    uint32_t draws_before=gsr_frame_stats()->gl_draws;
    for(unsigned n=0;n<2000;++n) {
        args(0,0x300,0,0); assert(fx_Begin_impl()==0);
        args(0,0,0,0); assert(fx_BeginPass_impl()==0);
        assert(fx_EndPass_impl()==0);
        gsr_set_rs(100,n+1);
        assert(fx_CommitChanges_impl()==0);
        assert(fx_End_impl()==0);
        gsr_filter got; gsr_get_filter(&got);
        assert(bound_ps==shader && !memcmp(&got,&previous,sizeof got));
        assert(gsr_get_texture(0)==original_tex && gsr_get_rs(100)==n+1);
    }
    assert(allocated==alloc_before && allocated-freed==balance && gsr_frame_stats()->gl_draws==draws_before);
    /* A pass that changes no render state must not save another pass's RS8. */
    gsr_set_rs(8,19);
    args(0,0x300,0,0); assert(fx_Begin_impl()==0);
    args(0,1,0,0); assert(fx_BeginPass_impl()==0);
    assert(!e->native_state.mask.rs[8]);
    assert(fx_EndPass_impl()==0); gsr_set_rs(8,23); assert(fx_End_impl()==0);
    assert(gsr_get_rs(8)==23);
    /* Later passes capture newly touched fields, preserving first snapshots. */
    args(0,0x300,0,0); assert(fx_Begin_impl()==0);
    args(0,1,0,0); assert(fx_BeginPass_impl()==0 && fx_EndPass_impl()==0);
    args(0,0,0,0); assert(fx_BeginPass_impl()==0 && fx_EndPass_impl()==0);
    assert(fx_End_impl()==0 && gsr_get_rs(8)==23 && bound_ps==shader);
    assert(allocated==alloc_before && allocated-freed==balance);
    /* State blocks must never bind a new texture that recycled the saved id. */
    args(device->guest,2,0x300,0); gsr_dev_stateblock(59); uint32_t block=MEM32(0x300); assert(!g_eax);
    uint32_t old_generation=gsr_texture_generation(original_tex);
    gsr_tex_free(original_tex);
    uint32_t replacement=gsr_tex_create(1,1,GSR_FMT_A8R8G8B8,0);
    assert(replacement==original_tex && gsr_texture_generation(replacement)!=old_generation);
    gsr_set_texture(0,replacement);
    args(block,0,0,0); gsr_block_slot(5); assert(!g_eax && gsr_get_texture(0)==0);
    args(block,0,0,0); gsr_cell_release_hook(); assert(dead[block]);
    gsr_tex_free(replacement);
    gsr_fx_use(NULL); gsr_fx_free(e);
    puts("PASS: indirect five-slot shader vtable, native effect restore, 2000 allocation/flush-free cycles, recycled texture generation");
    return 0;
}

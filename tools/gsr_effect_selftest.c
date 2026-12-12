/* Native effect descriptor/parameter/pass integration; no COM host or GL. */
static unsigned char test_memory[1<<20];
#define VOID_GUEST_BASE ((uintptr_t)test_memory)
#include "../app/native/host/d3dx43_effect.c"
#include <assert.h>
uint8_t *g_guest_mem=test_memory;
uint32_t g_esp,g_eax;
static uint32_t heap_at=0x1000, bound, references, allocations, texture;
static float constants[4];
static uint32_t render_states[210];
static gsr_filter filter;
uint32_t void_galloc(uint32_t size) { uint32_t p=heap_at; ++allocations; heap_at+=(size+7)&~7u; assert(heap_at<sizeof test_memory); return p; }
void void_gfree(uint32_t p) {}
int void_vm_readable(uint32_t p,uint32_t size) { return p && (uint64_t)p+size<=sizeof test_memory; }
int void_vm_writable(uint32_t p,uint32_t size) { return void_vm_readable(p,size) && !(p<0x400 && (uint64_t)p+size>0x380); }
uint32_t void_gstrdup(const char *s) { uint32_t p=void_galloc(strlen(s)+1); strcpy(GPTR(p),s); return p; }
void gsr_shader_set_device(uint32_t device) {}
void gsr_shader_bind(uint32_t p) { bound=p; filter.mode=p?(p-0x80000)/8:0; memcpy(filter.blend,constants,16); }
void gsr_shader_constants(uint32_t first,const float *p,uint32_t count) { assert(first==0 && count==1); memcpy(constants,p,16); }
void gsr_bind_texture(uint32_t stage,uint32_t p) { assert(!stage); texture=p; }
void gsr_set_rs(uint32_t i,uint32_t v) { render_states[i]=v; }
void gsr_set_tss(uint32_t a,uint32_t i,uint32_t v) {}
void gsr_set_ss(uint32_t a,uint32_t i,uint32_t v) {}
void gsr_effect_capture(gsr_effect_state *s) {
    if(s->mask.filter) { s->ps=bound; s->state.filter=filter; memcpy(s->c0,constants,16); }
    if(s->mask.tex[0]) s->state.tex[0]=texture;
    for(unsigned i=0;i<210;++i) if(s->mask.rs[i]) s->state.rs[i]=render_states[i];
}
void gsr_effect_restore(const gsr_effect_state *s) {
    bound=s->ps; filter=s->state.filter; memcpy(constants,s->c0,16);
    if(s->mask.tex[0]) texture=s->state.tex[0];
    for(unsigned i=0;i<210;++i) if(s->mask.rs[i]) render_states[i]=s->state.rs[i];
}
void *void_com_host(uint32_t p) { assert(0); return NULL; }
void void_log(const char *fmt,...) {}
uint32_t gsr_shader_handle(uint32_t mode) { return 0x80000+mode*8; }
void gsr_shader_addref(uint32_t p) { ++references; }
void gsr_guest_release(uint32_t p) {}
void gsr_get_filter(gsr_filter *f) { *f=filter; }
void gsr_set_filter(const gsr_filter *f) { filter=*f; }
uint32_t void_call_guest(uint32_t addr,int count,const uint32_t *args,int pops)
{
    assert(pops==1);
    switch(addr) {
    case 107: bound=args[1]; filter.mode=(bound-0x80000)/8; break;
    case 109: assert(args[1]==0 && args[3]==1); memcpy(filter.blend,GPTR(args[2]),16); break;
    case 65: assert(args[1]==0); break;
    case 57: case 67: case 69: case 89: case 92: break;
    default: assert(0);
    }
    return 0;
}
static void args(uint32_t a,uint32_t b,uint32_t c) { g_esp=0x100; MEM32(0x104)=a; MEM32(0x108)=b; MEM32(0x10C)=c; }
int main(void)
{
    /* Device slot values let the call mock identify methods. */
    MEM32(0x200)=0x400;
    for (unsigned i=0;i<120;++i) MEM32(0x400+i*4)=i;
    MEM32(0x900)=0xFEFF0901;
    fx_effect *e=gsr_fx_build(0x200,0x900,26640,0); assert(e);
    gsr_fx_use(e);
    for (unsigned i=0;i<8;++i) {
        args(0,FX_PARAM_MAGIC+9+i,0x300);
        assert(fx_GetPixelShader_impl()==0);
        assert(MEM32(0x300)==gsr_shader_handle(i+5));
    }
    assert(references==8);
    args(0,FX_TECHNIQUE_MAGIC+2,0); uint32_t pass_handle=fx_GetPass_impl();
    args(0,pass_handle,0x300); assert(fx_GetPassDesc_impl()==0);
    args(0,pass_handle,0x380); assert(fx_GetPassDesc_impl()==D3DERR_INVALIDCALL);
    args(0,FX_PARAM_MAGIC+9,0x380); assert(fx_GetPixelShader_impl()==D3DERR_INVALIDCALL && references==8);
    const float b[4]={.1f,.3f,.6f,.9f}, d[4]={.2f,.4f,.8f,.5f};
    memcpy(e->parameters[6].value,b,16); memcpy(e->parameters[4].value,d,16);
    for (unsigned technique=0;technique<2;++technique) for(unsigned pass=0;pass<6;++pass) {
        e->technique=technique;
        args(0,0x300,1); assert(fx_Begin_impl()==0 && MEM32(0x300)==6);
        args(0,pass,0); assert(fx_BeginPass_impl()==0);
        unsigned source=pass==4?0:pass==5?1:pass;
        assert(filter.mode==1+source+4*technique);
        assert(!memcmp(filter.blend,b,16) && !memcmp(filter.diffuse,d,16));
        args(0,0,0); assert(fx_EndPass_impl()==0); assert(fx_End_impl()==0);
    }
    /* Calls before Begin and after EndPass are parameter-only: no state writes. */
    bound=gsr_shader_handle(10); filter.mode=10; texture=0x1234;
    memset(constants,0x44,16); gsr_filter previous=filter;
    unsigned initial_allocations=allocations;
    args(0,0,0); assert(fx_CommitChanges_impl()==0);
    assert(bound==gsr_shader_handle(10) && texture==0x1234 && !memcmp(&filter,&previous,sizeof filter));
    for(unsigned n=0;n<1000;++n) {
        uint32_t saved_bound=bound, saved_texture=texture;
        gsr_filter saved=filter;
        args(0,0x300,0); assert(fx_Begin_impl()==0);
        args(0,0,0); assert(fx_BeginPass_impl()==0);
        assert(e->native_state.mask.filter && e->native_state.mask.tex[0]);
        args(0,0,0); assert(fx_EndPass_impl()==0);
        texture=0x5678; previous=filter;
        assert(fx_CommitChanges_impl()==0 && texture==0x5678 && !memcmp(&filter,&previous,sizeof filter));
        render_states[100]=n+7; /* unrelated state must not be rolled back */
        assert(fx_End_impl()==0 && render_states[100]==n+7);
        assert(bound==saved_bound && texture==saved_texture && !memcmp(&filter,&saved,sizeof filter));
    }
    assert(allocations==initial_allocations);
    gsr_fx_use(NULL); gsr_fx_free(e);
    puts("PASS: named shaders, both technique pass handles, writable outputs, active-pass commits, 1000 native Begin/End cycles without guest allocations");
    return 0;
}

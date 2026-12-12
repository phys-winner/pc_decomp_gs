/* Native-mode guest wiring. VOID_GSR=0 and VOID_D3D_LEGACY=1 are ignored (S5). */
#ifndef GSR_GLUE_H
#define GSR_GLUE_H

#include "host.h"
#include "gsr.h"

extern int g_gsr_native;

void gsr_native_init(void);
uint32_t gsr_trap_total(void);

void gsr_trap(int iface, uint32_t offset, int nargs, const void *pc);
uint32_t gsr_build_vtable(const char *iface, const void_fn *slots, int count);
void gsr_pop_ok(int nargs, const char *name);

void gsr_cell_qi(void);
void gsr_cell_addref_hook(void);
void gsr_cell_release_hook(void);

void gsr_dev_begin(void);
void gsr_dev_end(void);
void gsr_dev_clear(void);
void gsr_dev_test_coop(void);
void gsr_dev_set_rs(void);
void gsr_dev_get_rs(void);
void gsr_dev_set_ss(void);
void gsr_dev_get_ss(void);
void gsr_dev_set_tss(void);
void gsr_dev_set_texture(void);
void gsr_dev_set_fvf(void);
typedef struct {
    gsr_saved_state state;
    gsr_state_mask mask;
    uint32_t ps;
    float c0[4];
} gsr_effect_state;
void gsr_effect_capture(gsr_effect_state *state);
void gsr_effect_restore(const gsr_effect_state *state);
void gsr_shader_constants(uint32_t first, const float *data, uint32_t count);
void gsr_bind_texture(uint32_t stage, uint32_t guest);
void gsr_shader_get_device(void);
void gsr_shader_set_device(uint32_t device);
void gsr_shader_get_function(void);
uint32_t gsr_pixel_shader_vtable(void);
uint32_t gsr_shader_handle(uint32_t mode);
void gsr_shader_addref(uint32_t guest);
void gsr_guest_release(uint32_t guest);
void gsr_shader_bind(uint32_t guest);
uint32_t gsr_shader_bound(void);
void gsr_dev_set_ps(void);
void gsr_dev_set_psc_f(void);
void gsr_dev_set_rt(void);
void gsr_dev_get_rt(void);
void gsr_dev_get_ds(void);
void gsr_dev_get_backbuffer(void);
void gsr_dev_draw_up(void);
void gsr_dev_create_decl(void);
void gsr_dev_extra_swap(void);

void gsr_tex_get_surface(void);
void gsr_tex_lock(void);
void gsr_tex_unlock(void);
void gsr_surf_get_desc(void);

void gsr_d3dx_create_texture(void);
void gsr_d3dx_tex_file(void);
void gsr_d3dx_cube_file(void);
/* HRESULT, no stack pop. Export shims and the vcall hooks both use these. */
uint32_t gsr_create_texture_guest(int w, int h, uint32_t format, uint32_t usage, int cube, uint32_t *guest);
uint32_t gsr_create_texture_from_memory(const uint8_t *data, uint32_t size, int cube, uint32_t *guest);
uint32_t gsr_effect_create_guest(void);
uint32_t gsr_effect_pool_guest(void);
void gsr_d3dx_create_effect(void);
void gsr_d3dx_create_pool(void);
void gsr_d3dx_semantics(void);
void gsr_d3dx_samplers(void);
void gsr_fx_slot(int slot, int nargs);

#endif

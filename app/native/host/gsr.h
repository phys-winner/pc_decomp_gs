/* Grief Syndrome renderer, slice S1. Plain C, no COM. The game is not wired here. */
#ifndef GSR_H
#define GSR_H

#include <stdint.h>
#include <GLES3/gl3.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GSR_BACKBUFFER 0u
#define GSR_TEX_RENDERTARGET 1u

/* D3DFORMAT values the census actually draws. DXT1/DXT5 are recognized and rejected. */
#define GSR_FMT_A8R8G8B8 21u
#define GSR_FMT_X8R8G8B8 22u
#define GSR_FMT_A1R5G5B5 25u
#define GSR_FMT_DXT1 0x31545844u
#define GSR_FMT_DXT5 0x35545844u

/* D3DRENDERSTATETYPE numbers S2 hooks will pass through. */
#define GSR_RS_ALPHATESTENABLE 15u
#define GSR_RS_SRCBLEND 19u
#define GSR_RS_DESTBLEND 20u
#define GSR_RS_ALPHAREF 24u
#define GSR_RS_ALPHAFUNC 25u
#define GSR_RS_ALPHABLENDENABLE 27u
#define GSR_RS_BLENDFACTOR 193u
#define GSR_RS_COLORWRITEENABLE 168u
#define GSR_RS_BLENDOP 171u
#define GSR_RS_SEPARATEALPHABLENDENABLE 206u
#define GSR_RS_SRCBLENDALPHA 207u
#define GSR_RS_DESTBLENDALPHA 208u
#define GSR_RS_BLENDOPALPHA 209u

#define GSR_CMP_GREATEREQUAL 7u
#define GSR_CLEAR_TARGET 1u
#define GSR_CLEAR_ZBUFFER 2u
#define GSR_CLEAR_STENCIL 4u

#define GSR_BLEND_ZERO 1u
#define GSR_BLEND_ONE 2u
#define GSR_BLEND_SRCCOLOR 3u
#define GSR_BLEND_INVSRCCOLOR 4u
#define GSR_BLEND_SRCALPHA 5u
#define GSR_BLEND_INVSRCALPHA 6u
#define GSR_BLEND_DESTALPHA 7u
#define GSR_BLEND_INVDESTALPHA 8u
#define GSR_BLEND_DESTCOLOR 9u
#define GSR_BLEND_INVDESTCOLOR 10u
#define GSR_BLENDOP_ADD 1u
#define GSR_BLENDOP_REVSUBTRACT 3u

#define GSR_SAMP_ADDRESSU 1u
#define GSR_SAMP_ADDRESSV 2u
#define GSR_SAMP_ADDRESSW 3u
#define GSR_SAMP_MAGFILTER 5u
#define GSR_SAMP_MINFILTER 6u
#define GSR_ADDR_WRAP 1u
#define GSR_ADDR_CLAMP 3u
#define GSR_FILTER_POINT 1u
#define GSR_FILTER_LINEAR 2u

#define GSR_PT_LINELIST 2u
#define GSR_PT_TRIANGLELIST 4u
#define GSR_PT_TRIANGLESTRIP 5u
#define GSR_PT_TRIANGLEFAN 6u

typedef struct gsr_stats {
    uint32_t draws;
    uint32_t gl_draws;
    uint32_t batches;
    uint32_t tex_live;
} gsr_stats;

void gsr_set_rs(uint32_t d3drs, uint32_t v);
/* 0 fixed function; 1..4 default, 5..8 monochrome, 9..12 negative.
 * Within each family: constant diffuse, texture, vertex, texture*vertex. */
typedef struct {
    uint32_t mode;
    float blend[4], diffuse[4];
} gsr_filter;
void gsr_set_filter(const gsr_filter *filter);
void gsr_get_filter(gsr_filter *filter);
void gsr_set_pixel_shader(uint32_t mode, const float blend[4]);
void gsr_set_pixel_constants(const float blend[4]);
/* Full logical state for native effect/state-block save and restore. */
typedef struct {
    uint32_t rs[210], ss[8][14], tss[8][33], tex[8], tex_generation[8], rt;
    gsr_filter filter;
} gsr_saved_state;
void gsr_capture_state(gsr_saved_state *state);
void gsr_apply_state(const gsr_saved_state *state);
typedef struct {
    uint8_t rs[210], ss[8][14], tss[8][33], tex[8], filter;
} gsr_state_mask;
void gsr_capture_masked(gsr_saved_state *state, const gsr_state_mask *mask);
void gsr_apply_masked(const gsr_saved_state *state, const gsr_state_mask *mask);
uint32_t gsr_texture_generation(uint32_t id);
void gsr_set_blend(uint32_t op, uint32_t src, uint32_t dst);
uint32_t gsr_get_rs(uint32_t d3drs);
void gsr_set_ss(uint32_t stage, uint32_t type, uint32_t v);
uint32_t gsr_get_ss(uint32_t stage, uint32_t type);
void gsr_set_tss(uint32_t stage, uint32_t type, uint32_t v);
uint32_t gsr_get_tss(uint32_t stage, uint32_t type);
void gsr_set_texture(uint32_t stage, uint32_t id);
uint32_t gsr_get_texture(uint32_t stage);
void gsr_set_render_target(uint32_t id);
uint32_t gsr_get_render_target(void);
void gsr_set_backbuffer(GLuint fbo, int w, int h);
void gsr_clear(uint32_t flags, uint32_t argb, float z, uint32_t stencil);
void gsr_draw_up(uint32_t d3dprim, uint32_t primcount, const void *verts, uint32_t stride);
void gsr_flush(void);
void gsr_release_gl_state(void);
/* StretchRect. src_bb reads the color back buffer; otherwise src_id.
 * Rects are D3D pixels with y=0 at the D3D top, the same orientation as the
 * color texture. Off the render thread the blit is queued for the next flush.
 * Returns 1 when the blit ran or was queued. */
int gsr_blit(int src_bb, uint32_t src_id, const int sr[4], uint32_t dst_id, const int dr[4], uint32_t filter);
/* Present changed GL state and the frame's vertex storage can be orphaned. */
void gsr_end_frame(void);

uint32_t gsr_tex_create(int w, int h, uint32_t d3dfmt, uint32_t flags);
void gsr_tex_upload(uint32_t id, int x, int y, int w, int h, const void *pixels, int pitch);
/* pixels are already R,G,B,A (DXT decode). Format 21 upload treats the source as B,G,R,A. */
void gsr_tex_upload_rgba(uint32_t id, int x, int y, int w, int h, const void *pixels, int pitch);
/* Replace level 0 with a GPU-compressed image (launcher ETC2/ASTC DDS). */
void gsr_tex_store_compressed(uint32_t id, uint32_t internal, const void *data, uint32_t size);
void gsr_tex_free(uint32_t id);
void gsr_tex_size(uint32_t id, uint32_t *w, uint32_t *h);
const gsr_stats *gsr_frame_stats(void);
/* Live bookkeeping: guest textures, render-target FBOs still named, the one VAO, the one program.
 * An FBO whose name was dropped without glDelete stays in the FBO count. */
void gsr_object_counts(uint32_t *tex, uint32_t *fbo, uint32_t *vao_n, uint32_t *prog);
void gsr_flush_split(uint32_t *backbuffer, uint32_t *other);

/* True once a real draw has locked the color-FBO context. The selftest waits
 * for this so it does not pin that lock to the boot worker context. */
int gsr_render_ready(void);
/* VOID_GSR_SELFTEST=1: one offscreen pass on the first ready call. */
void gsr_selftest(void);

#ifdef __cplusplus
}
#endif

#endif

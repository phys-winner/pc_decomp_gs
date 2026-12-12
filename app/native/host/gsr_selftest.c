/* Offscreen byte-exact checks. Runs once when VOID_GSR_SELFTEST=1. */
#include "gsr.h"
#include "host.h"
#include <string.h>

#define ST_W 8
#define ST_H 8

typedef struct {
    GLint draw_fbo, read_fbo, program, active, vao, array_buf;
    GLint viewport[4], scissor_box[4];
    GLint blend_src, blend_dst, blend_src_a, blend_dst_a, eq, eq_a;
    GLint unpack, pack, tex[16], sampler[16];
    GLfloat clear_color[4];
    GLboolean blend, scissor, depth, cull, stencil, dither, coverage, mask[4];
} saved_gl;

static void gl_save(saved_gl *s)
{
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s->draw_fbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &s->read_fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &s->program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &s->vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &s->array_buf);
    glGetIntegerv(GL_VIEWPORT, s->viewport);
    glGetIntegerv(GL_SCISSOR_BOX, s->scissor_box);
    glGetIntegerv(GL_BLEND_SRC_RGB, &s->blend_src);
    glGetIntegerv(GL_BLEND_DST_RGB, &s->blend_dst);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &s->blend_src_a);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &s->blend_dst_a);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &s->eq);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &s->eq_a);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &s->unpack);
    glGetIntegerv(GL_PACK_ALIGNMENT, &s->pack);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, s->clear_color);
    glGetBooleanv(GL_COLOR_WRITEMASK, s->mask);
    s->blend = glIsEnabled(GL_BLEND);
    s->scissor = glIsEnabled(GL_SCISSOR_TEST);
    s->depth = glIsEnabled(GL_DEPTH_TEST);
    s->cull = glIsEnabled(GL_CULL_FACE);
    s->stencil = glIsEnabled(GL_STENCIL_TEST);
    s->dither = glIsEnabled(GL_DITHER);
    s->coverage = glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &s->active);
    for (int i = 0; i < 16; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &s->tex[i]);
        glGetIntegerv(GL_SAMPLER_BINDING, &s->sampler[i]);
    }
    glActiveTexture((GLenum)s->active);
}

static void gl_restore(const saved_gl *s)
{
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)s->draw_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)s->read_fbo);
    glUseProgram((GLuint)s->program);
    glBindVertexArray((GLuint)s->vao);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)s->array_buf);
    glViewport(s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3]);
    glScissor(s->scissor_box[0], s->scissor_box[1], s->scissor_box[2], s->scissor_box[3]);
    if (s->scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (s->depth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (s->cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (s->stencil) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
    if (s->dither) glEnable(GL_DITHER); else glDisable(GL_DITHER);
    if (s->coverage) glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE); else glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    glColorMask(s->mask[0], s->mask[1], s->mask[2], s->mask[3]);
    glBlendFuncSeparate((GLenum)s->blend_src, (GLenum)s->blend_dst, (GLenum)s->blend_src_a, (GLenum)s->blend_dst_a);
    glBlendEquationSeparate((GLenum)s->eq, (GLenum)s->eq_a);
    if (s->blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glClearColor(s->clear_color[0], s->clear_color[1], s->clear_color[2], s->clear_color[3]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, s->unpack);
    glPixelStorei(GL_PACK_ALIGNMENT, s->pack);
    for (int i = 0; i < 16; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, (GLuint)s->tex[i]);
        glBindSampler((GLuint)i, (GLuint)s->sampler[i]);
    }
    glActiveTexture((GLenum)s->active);
}

static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, uint32_t color)
{
    struct { float x, y, z, rhw; uint32_t c; float u, v; } v[4] = {
        { x0, y0, 0.f, 1.f, color, u0, v0 },
        { x1, y0, 0.f, 1.f, color, u1, v0 },
        { x0, y1, 0.f, 1.f, color, u0, v1 },
        { x1, y1, 0.f, 1.f, color, u1, v1 },
    };
    gsr_draw_up(GSR_PT_TRIANGLESTRIP, 2, v, 28);
}

/* Pixel i spans [i-0.5, i+0.5] after the d3d9_ff.c half-pixel add.
 * -0.5..size-0.5 covers every pixel. */
static void full_quad(uint32_t color)
{
    quad(-0.5f, -0.5f, (float)ST_W - 0.5f, (float)ST_H - 0.5f, 0.f, 0.f, 1.f, 1.f, color);
}

static int read_top(uint8_t *dst)
{
    uint8_t raw[ST_W * ST_H * 4];
    gsr_flush();
    glFinish();
    GLint pack = 4;
    glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, ST_W, ST_H, GL_RGBA, GL_UNSIGNED_BYTE, raw);
    glPixelStorei(GL_PACK_ALIGNMENT, pack);
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        void_log("[gsr] selftest FAIL read");
        void_log("[gsr] selftest gl error %04X", err);
        return 0;
    }
    for (int y = 0; y < ST_H; ++y)
        memcpy(dst + (size_t)y * ST_W * 4, raw + (size_t)(ST_H - 1 - y) * ST_W * 4, ST_W * 4);
    return 1;
}

static int expect_span(const char *name, const uint8_t *img, int x0, int x1, const uint8_t exp[4])
{
    for (int y = 0; y < ST_H; ++y) {
        for (int x = x0; x < x1; ++x) {
            const uint8_t *g = img + ((size_t)y * ST_W + x) * 4;
            if (memcmp(g, exp, 4) == 0) continue;
            void_log("[gsr] selftest FAIL %s", name);
            void_log("[gsr] selftest pixel %d,%d got %02X %02X %02X %02X expected %02X %02X %02X %02X",
                x, y, g[0], g[1], g[2], g[3], exp[0], exp[1], exp[2], exp[3]);
            return 0;
        }
    }
    return 1;
}

static void point_clamp(void)
{
    gsr_set_ss(0, GSR_SAMP_MINFILTER, GSR_FILTER_POINT);
    gsr_set_ss(0, GSR_SAMP_MAGFILTER, GSR_FILTER_POINT);
    gsr_set_ss(0, GSR_SAMP_ADDRESSU, GSR_ADDR_CLAMP);
    gsr_set_ss(0, GSR_SAMP_ADDRESSV, GSR_ADDR_CLAMP);
}

static void run_cases(void)
{
    /* The cases below leave blend, alpha test, the sampler and stage 0's
     * texture behind. The next game draw trusts its own cache and will not
     * resend a value it thinks is already current, and freeing the bound
     * texture is the one-shot "missing texture" after PASS. */
    static const uint32_t rs_id[] = {
        GSR_RS_COLORWRITEENABLE, GSR_RS_ALPHABLENDENABLE, GSR_RS_SRCBLEND, GSR_RS_DESTBLEND,
        GSR_RS_BLENDOP, GSR_RS_ALPHATESTENABLE, GSR_RS_ALPHAFUNC, GSR_RS_ALPHAREF,
        GSR_RS_SEPARATEALPHABLENDENABLE, GSR_RS_SRCBLENDALPHA, GSR_RS_DESTBLENDALPHA,
        GSR_RS_BLENDOPALPHA, GSR_RS_BLENDFACTOR
    };
    static const uint32_t ss_id[] = {
        GSR_SAMP_ADDRESSU, GSR_SAMP_ADDRESSV, GSR_SAMP_ADDRESSW, GSR_SAMP_MAGFILTER, GSR_SAMP_MINFILTER
    };
    uint32_t rs_v[sizeof rs_id / sizeof rs_id[0]];
    uint32_t ss_v[sizeof ss_id / sizeof ss_id[0]];
    for (int i = 0; i < (int)(sizeof rs_id / sizeof rs_id[0]); ++i) rs_v[i] = gsr_get_rs(rs_id[i]);
    for (int i = 0; i < (int)(sizeof ss_id / sizeof ss_id[0]); ++i) ss_v[i] = gsr_get_ss(0, ss_id[i]);
    gsr_filter saved_filter;
    gsr_get_filter(&saved_filter);
    gsr_filter filter = {0, {1,1,1,1}, {1,1,1,1}};
    gsr_set_filter(&filter);
    uint32_t saved_tex = gsr_get_texture(0);
    uint32_t saved_rt = gsr_get_render_target();
    static const uint8_t white_px[4] = { 255, 255, 255, 255 };
    static const uint8_t red_px[4] = { 0, 0, 255, 255 };
    static const uint8_t green_px[4] = { 0, 255, 0, 255 };
    static const uint8_t split_px[8] = { 255, 255, 255, 0, 255, 255, 255, 255 };
    static const uint8_t rgba_white[4] = { 255, 255, 255, 255 };
    static const uint8_t rgba_red[4] = { 255, 0, 0, 255 };
    static const uint8_t rgba_green[4] = { 0, 255, 0, 255 };
    static const uint8_t rgba_blend[4] = { 255, 128, 0, 255 };
    static const uint8_t rgba_clear[4] = { 0, 0, 0, 0 };
    static const uint8_t rgba_blue[4] = { 0, 0, 255, 255 };
    uint32_t rt = gsr_tex_create(ST_W, ST_H, GSR_FMT_A8R8G8B8, GSR_TEX_RENDERTARGET);
    uint32_t white = gsr_tex_create(1, 1, GSR_FMT_A8R8G8B8, 0);
    uint32_t red = gsr_tex_create(1, 1, GSR_FMT_A8R8G8B8, 0);
    uint32_t green = gsr_tex_create(1, 1, GSR_FMT_A8R8G8B8, 0);
    uint32_t split = gsr_tex_create(2, 1, GSR_FMT_A8R8G8B8, 0);
    if (!rt || !white || !red || !green || !split) {
        void_log("[gsr] selftest FAIL init");
        goto done;
    }
    gsr_tex_upload(white, 0, 0, 1, 1, white_px, 4);
    gsr_tex_upload(red, 0, 0, 1, 1, red_px, 4);
    gsr_tex_upload(green, 0, 0, 1, 1, green_px, 4);
    gsr_tex_upload(split, 0, 0, 2, 1, split_px, 8);
    gsr_set_render_target(rt);
    gsr_set_rs(GSR_RS_COLORWRITEENABLE, 0xF);
    uint8_t img[ST_W * ST_H * 4];

    gsr_set_rs(GSR_RS_ALPHABLENDENABLE, 0);
    gsr_set_rs(GSR_RS_ALPHATESTENABLE, 0);
    point_clamp();
    gsr_set_texture(0, white);
    gsr_clear(GSR_CLEAR_TARGET, 0, 0.f, 0);
    full_quad(0xFFFFFFFFu);
    if (!read_top(img) || !expect_span("clear-white", img, 0, ST_W, rgba_white)) goto done;

    gsr_clear(GSR_CLEAR_TARGET, 0, 0.f, 0);
    full_quad(0xFFFF0000u);
    if (!read_top(img) || !expect_span("vertex-red", img, 0, ST_W, rgba_red)) goto done;

    gsr_clear(GSR_CLEAR_TARGET, 0, 0.f, 0);
    gsr_set_texture(0, red);
    quad(-0.5f, -0.5f, 3.5f, (float)ST_H - 0.5f, 0.f, 0.f, 1.f, 1.f, 0xFFFFFFFFu);
    gsr_set_texture(0, green);
    quad(3.5f, -0.5f, (float)ST_W - 0.5f, (float)ST_H - 0.5f, 0.f, 0.f, 1.f, 1.f, 0xFFFFFFFFu);
    if (!read_top(img) || !expect_span("two-slot", img, 0, 4, rgba_red) ||
        !expect_span("two-slot", img, 4, ST_W, rgba_green)) goto done;

    gsr_set_texture(0, white);
    gsr_clear(GSR_CLEAR_TARGET, 0, 0.f, 0);
    full_quad(0xFFFF0000u);
    gsr_set_rs(GSR_RS_ALPHABLENDENABLE, 1);
    gsr_set_rs(GSR_RS_SRCBLEND, GSR_BLEND_SRCALPHA);
    gsr_set_rs(GSR_RS_DESTBLEND, GSR_BLEND_ONE);
    gsr_set_rs(GSR_RS_BLENDOP, GSR_BLENDOP_ADD);
    full_quad(0x8000FF00u);
    if (!read_top(img) || !expect_span("blend-add", img, 0, ST_W, rgba_blend)) goto done;

    gsr_set_rs(GSR_RS_ALPHABLENDENABLE, 0);
    gsr_set_rs(GSR_RS_ALPHATESTENABLE, 1);
    gsr_set_rs(GSR_RS_ALPHAFUNC, GSR_CMP_GREATEREQUAL);
    gsr_set_rs(GSR_RS_ALPHAREF, 128);
    gsr_set_texture(0, split);
    gsr_clear(GSR_CLEAR_TARGET, 0, 0.f, 0);
    /* UVs 0..1 across x=-0.5..7.5 put the POINT split between columns 3 and 4 (u 0.4375 / 0.5625). */
    full_quad(0xFFFFFFFFu);
    if (!read_top(img) || !expect_span("alpha-test", img, 0, 4, rgba_clear) ||
        !expect_span("alpha-test", img, 4, ST_W, rgba_white)) goto done;

    gsr_set_rs(GSR_RS_ALPHATESTENABLE, 0);
    point_clamp();
    gsr_clear(GSR_CLEAR_TARGET, 0xFF0000FFu, 0.f, 0);
    uint32_t draws_before = gsr_frame_stats()->gl_draws;
    gsr_set_texture(0, red);
    quad(-0.5f, -0.5f, 2.5f, (float)ST_H - 0.5f, 0.f, 0.f, 1.f, 1.f, 0xFFFFFFFFu);
    gsr_set_ss(0, GSR_SAMP_MINFILTER, GSR_FILTER_LINEAR);
    gsr_set_ss(0, GSR_SAMP_MAGFILTER, GSR_FILTER_LINEAR);
    gsr_set_ss(0, GSR_SAMP_ADDRESSU, GSR_ADDR_WRAP);
    gsr_set_ss(0, GSR_SAMP_ADDRESSV, GSR_ADDR_WRAP);
    gsr_set_texture(0, green);
    quad(2.5f, -0.5f, 5.5f, (float)ST_H - 0.5f, 0.f, 0.f, 1.f, 1.f, 0xFFFFFFFFu);
    point_clamp();
    gsr_set_rs(GSR_RS_ALPHATESTENABLE, 1);
    gsr_set_texture(0, white);
    quad(5.5f, -0.5f, (float)ST_W - 0.5f, (float)ST_H - 0.5f, 0.f, 0.f, 1.f, 1.f, 0x00FFFFFFu);
    if (!read_top(img) || !expect_span("one-batch", img, 0, 3, rgba_red) ||
        !expect_span("one-batch", img, 3, 6, rgba_green) ||
        !expect_span("one-batch", img, 6, ST_W, rgba_blue)) goto done;
    const char *unbatched = getenv("VOID_GSR_NO_BATCH");
    uint32_t expected_draws = unbatched && !strcmp(unbatched, "1") ? 3u : 1u;
    if (gsr_frame_stats()->gl_draws - draws_before != expected_draws) {
        void_log("[gsr] selftest FAIL one-batch");
        void_log("[gsr] selftest gl draws %u expected %u", gsr_frame_stats()->gl_draws - draws_before, expected_draws);
        goto done;
    }
    /* Same texture and sampler across state changes must still split batches.
     * Base1 ignores vertex tint; Color1 filters the modulated input. */
    gsr_set_rs(GSR_RS_ALPHATESTENABLE, 0);
    gsr_set_texture(0, red);
    gsr_clear(GSR_CLEAR_TARGET, 0, 0.f, 0);
    filter.mode = 6;
    gsr_set_filter(&filter);
    quad(-0.5f, -0.5f, 3.5f, ST_H - 0.5f, 0, 0, 1, 1, 0xFF00FF00u);
    filter.mode = 0;
    gsr_set_filter(&filter);
    quad(3.5f, -0.5f, ST_W - 0.5f, ST_H - 0.5f, 0, 0, 1, 1, 0xFFFFFFFFu);
    static const uint8_t gray_red[4] = {76,76,76,255};
    if (!read_top(img) || !expect_span("mono-next-to-plain", img, 0, 4, gray_red) ||
            !expect_span("mono-next-to-plain", img, 4, ST_W, rgba_red)) goto done;
    filter.mode = 10;
    filter.blend[0] = 0.25f; filter.blend[1] = 0.5f; filter.blend[2] = 1.f;
    gsr_set_filter(&filter);
    full_quad(0xFFFFFFFFu);
    static const uint8_t negative_red[4] = {191,128,255,255};
    if (!read_top(img) || !expect_span("negative-vector-blend", img, 0, ST_W, negative_red)) goto done;
    filter.mode = 8;
    filter.blend[0] = filter.blend[1] = filter.blend[2] = 1.f;
    gsr_set_filter(&filter);
    full_quad(0x8000FF00u);
    static const uint8_t black_alpha[4] = {0,0,0,128};
    if (!read_top(img) || !expect_span("mono-modulate-alpha", img, 0, ST_W, black_alpha)) goto done;
    void_log("[gsr] selftest PASS");
done:
    gsr_set_filter(&saved_filter);
    gsr_set_render_target(saved_rt);
    gsr_set_texture(0, saved_tex);
    for (int i = 0; i < (int)(sizeof rs_id / sizeof rs_id[0]); ++i) gsr_set_rs(rs_id[i], rs_v[i]);
    for (int i = 0; i < (int)(sizeof ss_id / sizeof ss_id[0]); ++i) gsr_set_ss(0, ss_id[i], ss_v[i]);
    gsr_tex_free(split);
    gsr_tex_free(green);
    gsr_tex_free(red);
    gsr_tex_free(white);
    gsr_tex_free(rt);
    while (glGetError() != GL_NO_ERROR) {}
}

void gsr_selftest(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *env = getenv("VOID_GSR_SELFTEST");
        mode = env && env[0] == '1' && env[1] == 0;
    }
    if (mode != 1) return;
    /* The first context bind is a worker context with no color FBO. Drawing
     * there locks gsr to that context and every later present skips GL. */
    if (!gsr_render_ready()) return;
    mode = 2;
    saved_gl saved;
    memset(&saved, 0, sizeof saved);
    gl_save(&saved);
    while (glGetError() != GL_NO_ERROR) {}
    run_cases();
    gl_restore(&saved);
    gsr_end_frame();
}

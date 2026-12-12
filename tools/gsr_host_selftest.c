/* Host-only surfaceless EGL runner for the production renderer/selftest.
 * Example: cc -D_GNU_SOURCE -D__arm__ -DUSE_OZONE -Ibuild/tests/gsr-include
 * -Iapp/native/runtime tools/gsr_host_selftest.c -l:libEGL.so.1 -l:libGL.so.1
 * -lpthread -lm -o build/tests/gsr-host-selftest
 */
#include <assert.h>
#include <stdarg.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include "../app/native/host/gsr.c"
#include "../app/native/host/gsr_selftest.c"

int g_gsr_native;
static int passed, failed;
void void_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); putchar('\n');
    if (strstr(fmt, "selftest PASS")) ++passed;
    if (strstr(fmt, "FAIL") || strstr(fmt, "compile failed") || strstr(fmt, "link failed")) ++failed;
}
uint32_t void_thread_id(void) { return (uint32_t)gettid(); }
int d3d_gl_gsr_sync(GLuint *fbo, int *w, int *h, int migrate) { return -1; }
int d3d_gl_gsr_begin(void) { return 1; }
void d3d_gl_gsr_end(int how) {}
void d3d_gl_forget_program(void) {}

static void all_filter_pixels(void)
{
    const uint8_t sample[4] = {64,128,192,128};
    const float vertex[4] = {96.f/255,160.f/255,224.f/255,128.f/255};
    uint32_t tex = gsr_tex_create(1,1,GSR_FMT_A8R8G8B8,0);
    gsr_tex_upload_rgba(tex,0,0,1,1,sample,4);
    gsr_set_texture(0,tex);
    gsr_set_rs(GSR_RS_ALPHABLENDENABLE,0);
    gsr_set_rs(GSR_RS_ALPHATESTENABLE,0);
    point_clamp();
    for (uint32_t mode = 1; mode <= 12; ++mode) for (int step = -1; step <= 3; ++step) {
        gsr_filter f = {mode, {step*.5f,step*.25f,step*.75f,-7.f}, {.2f,.4f,.8f,.6f}};
        gsr_set_filter(&f);
        full_quad(0x8060A0E0u);
        uint8_t img[ST_W*ST_H*4];
        assert(read_top(img));
        float x[4];
        for (int k = 0; k < 4; ++k) {
            switch ((mode-1)%4) {
            case 0: x[k] = f.diffuse[k]; break;
            case 1: x[k] = sample[k]/255.f; break;
            case 2: x[k] = vertex[k]; break;
            default: x[k] = sample[k]/255.f*vertex[k]; break;
            }
        }
        float l = x[0]*.298912f+x[1]*.586611f+x[2]*.114478f;
        for (int k = 0; k < 4; ++k) {
            float y = x[k];
            if (k < 3 && mode >= 9) y += f.blend[k]*(1-2*y);
            else if (k < 3 && mode >= 5) y += f.blend[k]*(l-y);
            int expected = (int)lroundf(fminf(1.f,fmaxf(0.f,y))*255.f);
            if (abs(img[k]-expected)>1) {
                fprintf(stderr,"mode %u step %d channel %d got %u expected %d\n",mode,step,k,img[k],expected);
                abort();
            }
        }
    }
    gsr_filter f = {6, {0,0,0,0}, {1,1,1,1}};
    gsr_set_filter(&f);
    quad(-.5f,-.5f,3.5f,7.5f,0,0,1,1,0xFFFFFFFFu);
    f.blend[0]=f.blend[1]=f.blend[2]=1.f;
    gsr_set_filter(&f);
    quad(3.5f,-.5f,7.5f,7.5f,0,0,1,1,0xFFFFFFFFu);
    uint8_t img[ST_W*ST_H*4];
    const uint8_t mono[4]={116,116,116,128};
    assert(read_top(img));
    assert(expect_span("constant-boundary",img,0,4,sample));
    assert(expect_span("constant-boundary",img,4,8,mono));
    gsr_tex_free(tex);
    puts("PASS: all 12 filter modes, 60 GLES readbacks, vector/extrapolated blend and alpha");
}

static void x8_render_target_alpha(void)
{
    uint32_t rt=gsr_tex_create(8,8,GSR_FMT_X8R8G8B8,GSR_TEX_RENDERTARGET);
    gsr_filter plain={0}; gsr_set_filter(&plain);
    gsr_set_texture(0,0);
    gsr_set_rs(GSR_RS_ALPHABLENDENABLE,0);
    gsr_set_rs(GSR_RS_ALPHATESTENABLE,0);
    gsr_set_render_target(rt);
    full_quad(0x804080C0u); gsr_flush();
    uint8_t img[ST_W*ST_H*4];
    const uint8_t translucent[4]={64,128,192,128};
    assert(read_top(img) && expect_span("x8-rt-translucent-storage",img,0,ST_W,translucent));
    gsr_set_render_target(0);
    gsr_set_texture(0,rt); point_clamp();
    full_quad(0xFFFFFFFFu);
    const uint8_t expected[4]={64,128,192,255};
    assert(read_top(img) && expect_span("x8-rt-sampled-alpha-one",img,0,ST_W,expected));
    gsr_set_texture(0,0); gsr_tex_free(rt);
    puts("PASS: translucent X8R8G8B8 render target samples alpha 1");
}

int main(void)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    assert(get_display);
    EGLDisplay display = get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    EGLint major, minor;
    assert(eglInitialize(display, &major, &minor));
    assert(eglBindAPI(EGL_OPENGL_ES_API));
    const EGLint attr[] = {EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_NONE};
    EGLConfig config; EGLint count;
    assert(eglChooseConfig(display, attr, &config, 1, &count) && count);
    const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION,3,EGL_NONE};
    EGLContext ctx = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attr);
    assert(ctx != EGL_NO_CONTEXT);
    const EGLint surf_attr[] = {EGL_WIDTH,8,EGL_HEIGHT,8,EGL_NONE};
    EGLSurface surf = eglCreatePbufferSurface(display, config, surf_attr);
    assert(surf != EGL_NO_SURFACE);
    assert(eglMakeCurrent(display, surf, surf, ctx));
    printf("GL: %s / %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
    GLuint target, fbo;
    glGenTextures(1, &target); glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    gsr_set_backbuffer(fbo, 8, 8);
    setenv("VOID_GSR_SELFTEST", "1", 1);
    assert(ensure_gl(1));
    assert(passed == 1 && failed == 0);
    all_filter_pixels();
    x8_render_target_alpha();
    /* Restore logical state and invalidate GL state as presentation does. */
    gsr_saved_state saved;
    gsr_filter wanted = {6, {.2f,.4f,.6f,.8f}, {.1f,.3f,.5f,.7f}};
    gsr_set_filter(&wanted);
    gsr_capture_state(&saved);
    gsr_filter changed = {0};
    gsr_set_filter(&changed);
    gsr_apply_state(&saved);
    gsr_filter got;
    gsr_get_filter(&got);
    assert(!memcmp(&got, &wanted, sizeof got));
    gsr_release_gl_state();
    assert(ensure_gl(1));
    gsr_get_filter(&got);
    assert(!memcmp(&got, &wanted, sizeof got));
    assert(glGetError() == GL_NO_ERROR);
    puts("PASS: renderer pixels, batching, filter snapshot, GL shadow invalidation");
    return 0;
}

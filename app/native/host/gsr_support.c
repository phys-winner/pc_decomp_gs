/* Symbols the native renderer still calls, without the D3D9 COM front end.
 * Compiled only for the Android host (GSR_NO_LEGACY). The selftests include
 * the old translation units and do not define this flag. */
#ifdef GSR_NO_LEGACY
#include "d3d9_internal.h"
#include <string.h>

d3d_device *g_d3d_device;
uint32_t d3d_constant_generation = 1;

/* PC caps blob from d3d9_device.c. Limits the GPU cannot reach follow GL. */
static const char pc_caps_hex[] =
    "010000000000000000000200000002E0A00300000F00008001000000F0BE1B00F2CE2F0091217307FF000000FF3F0000FF3F0000FF000000"
    "08420800C5EC01000007030300030303000303033F0000003F0000001F000000004000000040000000080000002000000040000010000000"
    "F902155020BCBECC20BCBECC20BCBE4C20BCBE4C00000000FF01000008001800FFFFFE0308000000080000003B0100000800000008000000"
    "040000000000000000000046FFFFFF00FFFFFF0010000000FF0000000003FEFF000100000003FFFF00E07F47510000000000000000000000"
    "0000000000000000020000000F0300000400000000030003010000001800000020000000040000001F000000180000002000000004000000"
    "0002000000070303FFFF0000FFFF00000010000000100000";

static int hex_digit(char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }

static void fill_caps(uint32_t out)
{
    size_t n = strlen(pc_caps_hex) / 2;
    for (size_t i = 0; i < n && i < 304; ++i)
        MEM8(out + (uint32_t)i) = (uint8_t)(hex_digit(pc_caps_hex[2 * i]) * 16 + hex_digit(pc_caps_hex[2 * i + 1]));
    uint32_t tex = d3d_gl_limits.max_texture ? d3d_gl_limits.max_texture : 8192;
    uint32_t vol = d3d_gl_limits.max_3d_texture ? d3d_gl_limits.max_3d_texture : 2048;
    uint32_t rts = d3d_gl_limits.max_draw_buffers ? d3d_gl_limits.max_draw_buffers : 4;
    if (MEM32(out + 88) > tex) MEM32(out + 88) = tex;
    if (MEM32(out + 92) > tex) MEM32(out + 92) = tex;
    if (MEM32(out + 96) > vol) MEM32(out + 96) = vol;
    if (MEM32(out + 104) > tex) MEM32(out + 104) = tex;
    if (MEM32(out + 260) > rts) MEM32(out + 260) = rts;
}

void d3d_fill_caps(uint32_t out) { fill_caps(out); }

GLuint d3d_surface_gl_texture(d3d_surface *s, GLenum *target, GLint *level, GLint *layer)
{
    if (s->container) {
        *target = s->container->rtype == D3DRTYPE_CUBETEXTURE
            ? (GLenum)(GL_TEXTURE_CUBE_MAP_POSITIVE_X + s->face) : s->container->target;
        *level = (GLint)s->level;
        *layer = (GLint)s->face;
        return s->container->gl;
    }
    *target = GL_TEXTURE_2D;
    *level = 0;
    *layer = 0;
    return s->gl;
}

void d3d_shader_forget_current(void) {}
void d3d_ff_invalidate_uniforms(void) {}

/* SM1 bytecode length. Same walker as d3d9_shader.c; no MojoShader. */
static const int8_t sm1_operands[] = {
     0,  2,  3,  3,  4,  3,  2,  2,  3,  3,  3,  3,  3,  3,  2,  2,
     2,  3,  4,  2,  3,  3,  3,  3,  3,  1,  2,  2,  0,  0,  1,  2,
     3,  3,  4,  2,  2,  4,  1,  0,  1,  2,  0,  0,  0,  2,  2,  2,
     5, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
     1,  1,  1,  2,  2,  2,  2,  2,  2,  2,  2, -1,  3,  2,  2,  2,
     4,  5,  2,  2,  2,  2,  2,  1,  4,  3,  4,  2,  2,  5,  3,  3,
     1,
};

uint32_t d3d_shader_bytecode_size(uint32_t va)
{
    if (!va || (va & 3) || !void_vm_readable(va, 4)) return 0;
    uint32_t version = MEM32(va), type = version >> 16;
    uint32_t major = (version >> 8) & 255, minor = version & 255;
    if ((type != 0xFFFF && type != 0xFFFE) || major < 1 || major > 3 || (major == 1 && minor > 4)) return 0;
    const uint32_t limit = 1u << 20;
    for (uint32_t offset = 1; offset < limit;) {
        uint64_t address = (uint64_t)va + 4ull * offset;
        if (address + 4 > 0x100000000ull || !void_vm_readable((uint32_t)address, 4)) return 0;
        uint32_t token = MEM32((uint32_t)address);
        if (token == 0x0000FFFFu) return 4 * (offset + 1);
        if (token & 0x80000000u) return 0;
        uint32_t opcode = token & 0xFFFF;
        uint32_t operands;
        if (opcode == 0xFFFE) operands = (token >> 16) & 0x7FFF;
        else if (token == 0x0000FFFDu) {
            if (type != 0xFFFF || major != 1 || minor != 4) return 0;
            operands = 0;
        } else {
            if (opcode >= sizeof sm1_operands / sizeof sm1_operands[0] || sm1_operands[opcode] < 0) return 0;
            uint32_t minimum = (uint32_t)sm1_operands[opcode];
            if (major == 1) {
                if (token & 0x1F000000u) return 0;
                operands = ((opcode == 64 || opcode == 66) && type == 0xFFFF && minor == 4) ? 2 : minimum;
            } else {
                if (opcode == 64) minimum = 2;
                if (opcode == 66) minimum = 3;
                if (opcode == 37 && major >= 3) minimum = 2;
                if (token & 0x10000000u) { if (major < 3) return 0; ++minimum; }
                operands = (token >> 24) & 15;
                if (operands < minimum) return 0;
            }
        }
        uint32_t words = 1 + operands;
        if (words > limit - offset || address + 4ull * words > 0x100000000ull ||
            !void_vm_readable((uint32_t)address, 4 * words)) return 0;
        if (opcode == 0xFFFE && words > 1 && MEM32((uint32_t)address + 4u * (words - 1)) == 0x0000FFFFu)
            return 4 * (offset + words);
        offset += words;
    }
    return 0;
}

WINAPI_EXPORT("d3d9.dll", Direct3DCreate9, 1)
{
    void_log("[gsr] FATAL legacy entry Direct3DCreate9");
    (void)ARG(0);
    return 0;
}

WINAPI_EXPORT("d3d9.dll", D3DPERF_SetOptions, 1) { return 0; }
WINAPI_EXPORT("d3d9.dll", D3DPERF_BeginEvent, 2) { return 0; }
WINAPI_EXPORT("d3d9.dll", D3DPERF_EndEvent, 0) { return 0; }
WINAPI_EXPORT("d3d9.dll", D3DPERF_GetStatus, 0) { return 0; }
#endif

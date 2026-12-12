#version 300 es
precision highp float;
precision highp int;
precision highp sampler2D;

uniform int u_filter;
uniform vec4 u_filter_blend;
uniform vec4 u_filter_diffuse;

uniform sampler2D u_tex0;
uniform sampler2D u_tex1;
uniform sampler2D u_tex2;
uniform sampler2D u_tex3;
uniform sampler2D u_tex4;
uniform sampler2D u_tex5;
uniform sampler2D u_tex6;
uniform sampler2D u_tex7;
uniform sampler2D u_tex8;
uniform sampler2D u_tex9;
uniform sampler2D u_tex10;
uniform sampler2D u_tex11;
uniform sampler2D u_tex12;
uniform sampler2D u_tex13;
uniform sampler2D u_tex14;
uniform sampler2D u_tex15;

flat in float v_slot;
flat in float v_at_on;
flat in float v_at_ref;
in vec4 v_color;
in vec2 v_uv;
layout(location = 0) out vec4 o_color;

void main() {
    /* Stage 0 is MODULATE(TEX, DIFFUSE). GLES 3.0 cannot index a sampler
     * array with a varying, so the per-vertex slot selects with a chain.
     * Alpha test is the modulated alpha and stays per vertex. Blend is the
     * batch key, not a second pass. */
    vec4 tex;
    int slot = int(v_slot + 0.5);
    if (slot == 0) tex = texture(u_tex0, v_uv);
    else if (slot == 1) tex = texture(u_tex1, v_uv);
    else if (slot == 2) tex = texture(u_tex2, v_uv);
    else if (slot == 3) tex = texture(u_tex3, v_uv);
    else if (slot == 4) tex = texture(u_tex4, v_uv);
    else if (slot == 5) tex = texture(u_tex5, v_uv);
    else if (slot == 6) tex = texture(u_tex6, v_uv);
    else if (slot == 7) tex = texture(u_tex7, v_uv);
    else if (slot == 8) tex = texture(u_tex8, v_uv);
    else if (slot == 9) tex = texture(u_tex9, v_uv);
    else if (slot == 10) tex = texture(u_tex10, v_uv);
    else if (slot == 11) tex = texture(u_tex11, v_uv);
    else if (slot == 12) tex = texture(u_tex12, v_uv);
    else if (slot == 13) tex = texture(u_tex13, v_uv);
    else if (slot == 14) tex = texture(u_tex14, v_uv);
    else tex = texture(u_tex15, v_uv);
    vec4 c = tex * v_color;
    if (u_filter != 0) {
        int source = (u_filter - 1) % 4;
        if (source == 0) c = u_filter_diffuse;
        else if (source == 1) c = tex;
        else if (source == 2) c = v_color;
        /* source 3 is the existing texture*vertex value. No shader saturates
         * or premultiplies; the framebuffer clamps after alpha testing. */
        if (u_filter >= 9) c.rgb += u_filter_blend.rgb * (vec3(1.0) - 2.0 * c.rgb);
        else if (u_filter >= 5) {
            float l = c.g * 0.5866109728813171;
            l += c.r * 0.298911988735199;
            l += c.b * 0.11447799950838089;
            c.rgb += u_filter_blend.rgb * (vec3(l) - c.rgb);
        }
    }
    if (v_at_on > 0.5 && c.a < v_at_ref / 255.0) discard;
    o_color = c;
}

#version 300 es
precision highp float;

layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec4 a_color; /* memory B,G,R,A as normalized bytes */
layout(location = 2) in vec2 a_uv;
layout(location = 3) in float a_slot;
layout(location = 4) in float a_at_on;
layout(location = 5) in float a_at_ref;

uniform vec2 u_rt;

flat out float v_slot;
flat out float v_at_on;
flat out float v_at_ref;
out vec4 v_color;
out vec2 v_uv;

void main() {
    /* d3d9_ff.c pretransformed path. Viewport is the whole target (origin
     * 0,0, size u_rt). Map, negate Y, then add one pixel in clip space so a
     * pixel center at integer (x, y) lands on that pixel. rhw is a_pos.w.
     * The present blit maps framebuffer y=0 onto the top of the window. */
    float w = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;
    vec4 p = vec4(a_pos.x / u_rt.x * 2.0 - 1.0,
                  1.0 - a_pos.y / u_rt.y * 2.0,
                  a_pos.z, 1.0) * w;
    p.y = -p.y;
    p.z = p.z * 2.0 - p.w;
    p.xy += vec2(1.0 / u_rt.x, 1.0 / u_rt.y) * p.w;
    gl_Position = p;
    v_color = a_color.bgra;
    v_uv = a_uv;
    v_slot = a_slot;
    v_at_on = a_at_on;
    v_at_ref = a_at_ref;
}

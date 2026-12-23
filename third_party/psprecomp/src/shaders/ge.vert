#version 450
/* Vertices arrive in PSP screen space, already transformed and lit on the CPU. */
layout(location = 0) in vec4 a_pos;   /* x, y, z 0..65535, 1/w */
layout(location = 1) in vec3 a_uvf;   /* u, v in texels, fog */
layout(location = 2) in vec4 a_col;

layout(push_constant) uniform P {
    vec4 scr;        /* 2/width, 2/height of the target in PSP pixels */
    vec4 tex;        /* uv scale, uv offset */
    vec4 box;        /* uv clamp box when the texture is a render target */
    uint flags, atest, env, fogc, fix;
} p;

layout(location = 0) out vec2 v_uv;
layout(location = 1) noperspective out vec4 v_col;
layout(location = 2) noperspective out float v_fog;

void main() {
    float w = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;
    vec2 ndc = a_pos.xy * p.scr.xy - 1.0;
    gl_Position = vec4(ndc * w, clamp(a_pos.z / 65535.0, 0.0, 1.0) * w, w);
    v_uv = a_uvf.xy * p.tex.xy + p.tex.zw;
    v_col = a_col;
    v_fog = a_uvf.z;
}

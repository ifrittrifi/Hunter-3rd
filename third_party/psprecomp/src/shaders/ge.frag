#version 450
/* PSP pixel stage: texture function, alpha test, fog, and the blend factors
 * Vulkan's fixed function lacks. Built twice: with and without discard. */
layout(constant_id = 0) const bool ALPHA_TEST = false;
layout(constant_id = 1) const bool STENCIL_TEST = false;

layout(location = 0) in vec2 v_uv;
layout(location = 1) noperspective in vec4 v_col;
layout(location = 2) noperspective in float v_fog;

layout(set = 0, binding = 0) uniform sampler2D u_tex;
layout(set = 1, binding = 0) uniform sampler2D u_st;    /* copy of the target, for the stencil test */

layout(push_constant) uniform P {
    vec4 scr;
    vec4 tex;
    vec4 box;
    uint flags, atest, env, fogc, fix, sten;
} p;

layout(location = 0, index = 0) out vec4 o_col;
layout(location = 0, index = 1) out vec4 o_fac;   /* destination factor of 2*alpha */

void main() {
    uint f = p.flags;
    vec4 c = v_col;
    if ((f & 1u) != 0u) {
        vec2 uv = (f & 64u) != 0u ? clamp(v_uv, p.box.xy, p.box.zw) : v_uv;
        vec4 t = texture(u_tex, uv);
        uint fn = (f >> 1) & 7u;
        bool ta = (f & 16u) != 0u;
        float a = ta ? c.a * t.a : c.a;
        if (fn == 0u)      c = vec4(c.rgb * t.rgb, a);
        else if (fn == 1u) c = vec4(ta ? mix(c.rgb, t.rgb, t.a) : t.rgb, c.a);
        else if (fn == 2u) c = vec4(mix(c.rgb, unpackUnorm4x8(p.env).rgb, t.rgb), a);
        else if (fn == 3u) c = vec4(t.rgb, ta ? t.a : c.a);
        else               c = vec4(min(c.rgb + t.rgb, vec3(1.0)), a);
        if ((f & 32u) != 0u) c.rgb = min(c.rgb * 2.0, vec3(1.0));
    }
    if (ALPHA_TEST) {
        uint mask = (p.atest >> 8) & 255u;
        uint a = uint(c.a * 255.0 + 0.5) & mask, r = p.atest & 255u, fn = (p.atest >> 16) & 7u;
        bool pass = fn == 1u || (fn == 2u && a == r) || (fn == 3u && a != r) || (fn == 4u && a < r) ||
                    (fn == 5u && a <= r) || (fn == 6u && a > r) || (fn == 7u && a >= r);
        if (!pass) discard;
    }
    if (STENCIL_TEST) {          /* stencil test against the buffer's alpha */
        uint mask = (p.sten >> 8) & 255u, fn = (p.sten >> 16) & 7u;
        uint s = (f & 4096u) != 0u ? 0u : uint(texelFetch(u_st, ivec2(gl_FragCoord.xy), 0).a * 255.0 + 0.5) & mask;
        uint r = p.sten & 255u & mask;
        bool pass = fn == 1u || (fn == 2u && r == s) || (fn == 3u && r != s) || (fn == 4u && r < s) ||
                    (fn == 5u && r <= s) || (fn == 6u && r > s) || (fn == 7u && r >= s);
        if (!pass) discard;
    }
    if ((f & 128u) != 0u)
        c.rgb = mix(unpackUnorm4x8(p.fogc).rgb, c.rgb, clamp(v_fog, 0.0, 1.0));

    float two = min(2.0 * c.a, 1.0);
    o_fac = vec4(two);
    uint pre = (f >> 8) & 3u;          /* source factor applied here, blended with ONE */
    if (pre == 1u)      c.rgb *= two;
    else if (pre == 2u) c.rgb *= 1.0 - two;
    else if (pre == 3u) c.rgb *= unpackUnorm4x8(p.fix).rgb;
    /* The buffer's alpha is the stencil. Only set for draws that don't blend
     * with the fragment's alpha (see vk_draw). */
    if ((f & 2048u) != 0u) c.a = float(p.sten >> 24) / 255.0;
    o_col = c;
}

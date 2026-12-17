#version 450
// NV2A pixel stage for Project Delta: texture stages + register combiners, interpreted from the combiner
// registers uploaded with each draw (one precompiled shader, no runtime shader compiler). Combiner semantics as in
// Project Gauntlet's generated HLSL (gpu_d3d11.c gen_ps).

layout(std140, set = 0, binding = 0) uniform Draw {
    vec4 comp[4];
    vec4 texm[16];
    vec4 vpo;
    vec4 surf;
    vec4 zr;
    uvec4 mode;
    uvec4 comb[9];         // [0] = control, final cw0, final cw1, -; [1+st] = color icw, color ocw, alpha icw, alpha ocw
    vec4 cfac[16];         // [st] = factor 0 of stage st, [8+st] = factor 1
    vec4 fogc;             // fog color rgb
    vec4 alpha;            // ref (0..255), func (0..7), test enable, output alpha scale
    vec4 tsz[4];           // 1/w, 1/h of linear (rect) textures
    uvec4 tmode;           // per stage: 0 none, 1 2D, 2 2D rect (unnormalized coords), 3 pass-through, 4 shadow map, 5 cube,
                           // 6 bump env map, 7 bump env map + luminance
    vec4 sfac[2];          // final combiner c0, c1 (SET_SPECULAR_FOG_FACTOR)
    vec4 fogp;             // fog params 0, 1; function (0 off, 1 linear, 2 exp, 3 exp2); abs
    vec4 bump[4];          // per stage: bump environment matrix registers m00 m01 m11 m10
    vec4 bumpl[4];         // per stage: luminance scale, offset; du/dv encoding of the previous stage (1 5-bit, 2 8-bit); rect
    uvec4 vmap;            // from here on as nv2a.vert, for FX
    vec4 mv[4];
    vec4 imv[4];
    uvec4 tgen;
    uvec4 lctl;
    vec4 tplane[16];
    vec4 pparm[2];
    vec4 fogpl;
    uvec4 fogm;
    vec4 fxk;              // direction to the key light (eye space), strength of the hero light
    vec4 lamb;             // only for lit draws
    vec4 lemi;
    vec4 lgt[32];
    vec4 lspot[16];
} D;

// Smooth characters, materials and hero light (gpu_vulkan.c fx_kind): bits 1 the game's lights per pixel instead of per vertex,
// 2 relief and gloss from the texture, 4 a cool light on the edges, 8 lit by the game's lights alone (characters and things,
// not the level). 0: as the Xbox.
layout(constant_id = 26) const uint FX = 0u;

// One combiner setup baked into a pipeline (gpu_vulkan.c fspec): the driver folds the interpreter below into straight
// code, which is what makes it cheap on phone GPUs. SPEC = 0: everything is read from the draw's uniforms.
layout(constant_id = 0) const uint SPEC = 0u;
layout(constant_id = 1) const uint S_CTL = 0u;     // D.comb[0].xyz
layout(constant_id = 2) const uint S_F0 = 0u;
layout(constant_id = 3) const uint S_F1 = 0u;
layout(constant_id = 4) const uint S_TM0 = 0u;     // D.tmode
layout(constant_id = 5) const uint S_TM1 = 0u;
layout(constant_id = 6) const uint S_TM2 = 0u;
layout(constant_id = 7) const uint S_TM3 = 0u;
layout(constant_id = 8) const uint S_AF = 0u;      // 0: no alpha test, else 1 + function
layout(constant_id = 10) const uint SW0 = 0u; layout(constant_id = 11) const uint SW1 = 0u; layout(constant_id = 12) const uint SW2 = 0u; layout(constant_id = 13) const uint SW3 = 0u;
layout(constant_id = 14) const uint SW4 = 0u; layout(constant_id = 15) const uint SW5 = 0u; layout(constant_id = 16) const uint SW6 = 0u; layout(constant_id = 17) const uint SW7 = 0u;
layout(constant_id = 18) const uint SW8 = 0u; layout(constant_id = 19) const uint SW9 = 0u; layout(constant_id = 20) const uint SW10 = 0u; layout(constant_id = 21) const uint SW11 = 0u;
layout(constant_id = 22) const uint SW12 = 0u; layout(constant_id = 23) const uint SW13 = 0u; layout(constant_id = 24) const uint SW14 = 0u; layout(constant_id = 25) const uint SW15 = 0u;

layout(set = 0, binding = 2) uniform sampler2D tex0;
layout(set = 0, binding = 3) uniform sampler2D tex1;
layout(set = 0, binding = 4) uniform sampler2D tex2;
layout(set = 0, binding = 5) uniform sampler2D tex3;
layout(set = 0, binding = 6) uniform samplerCube cube0;
layout(set = 0, binding = 7) uniform samplerCube cube1;
layout(set = 0, binding = 8) uniform samplerCube cube2;
layout(set = 0, binding = 9) uniform samplerCube cube3;

layout(location = 0) in vec4 i_d0;
layout(location = 1) in vec4 i_d1;
layout(location = 2) in vec4 i_t0;
layout(location = 3) in vec4 i_t1;
layout(location = 4) in vec4 i_t2;
layout(location = 5) in vec4 i_t3;
layout(location = 6) in float i_fog;
layout(location = 7) in vec3 i_n;
layout(location = 8) in vec3 i_e;

layout(location = 0) out vec4 o_color;

// combiner registers: 0 zero, 1 c0, 2 c1, 3 fog, 4 v0, 5 v1, 6/7 zero, 8-11 t0-t3, 12 r0, 13 r1, 14 sum, 15 ef
vec4 REG[16];

vec2 g_shadow_dbg = vec2(-1.0);
vec4 g_shadow_raw = vec4(-1.0);   // RC_DBGCOLOR=7: uv, raw ref / 4   // RC_DBGCOLOR=6: ref, stored depth of the last shadow stage

// shadow compare: stored OP ref, D3D order (1 less, 2 equal, 3 lequal, 4 greater, 5 notequal, 6 gequal, 7 always)
bool shadow_cmp(int f, float d, float r) {
    return f == 1 ? d < r : f == 2 ? d == r : f == 3 ? d <= r : f == 4 ? d > r : f == 5 ? d != r : f == 6 ? d >= r : f == 7;
}

vec4 stage_tex(int s, uint m, vec4 tc) {
    if (m == 0u) return vec4(0.0, 0.0, 0.0, 1.0);   // stage off: opaque black (alpha 0 made the alpha test drop walls whose texture is missing)
    if (m == 3u) return clamp(tc, 0.0, 1.0);
    if (m == 5u) {   // cube map: direction = texcoord s, t, r (not projected)
        vec3 dir = tc.xyz;
        if (dot(dir, dir) == 0.0) dir = vec3(0.0, 0.0, 1.0);
        return s == 0 ? texture(cube0, dir) : s == 1 ? texture(cube1, dir) : s == 2 ? texture(cube2, dir) : texture(cube3, dir);
    }
    vec2 uv = tc.xy / (tc.w != 0.0 ? tc.w : 1.0);
    if (m == 2u || m == 4u) uv *= D.tsz[s].xy;
    vec4 t = s == 0 ? texture(tex0, uv) : s == 1 ? texture(tex1, uv) : s == 2 ? texture(tex2, uv) : texture(tex3, uv);
    if (m != 4u) return t;
    if (SPEC == 0u && D.mode.w == 8u) return vec4(1.0);   // RC_DBGCOLOR=8: every shadow lookup lit (debug)
    // shadow map: compare the texcoord depth (Z-buffer units, projected) with the stored depth -> 1 lit / 0 shadowed
    float rr = tc.z / (tc.w != 0.0 ? tc.w : 1.0) * D.tsz[s].z;
    float r = clamp(rr, 0.0, 1.0), d = t.r;   // fixed-point ref saturates
    g_shadow_dbg = vec2(r, d);
    g_shadow_raw = vec4(uv, rr, tc.w);
    // Lit: outside the shadow map (uv beyond [0,1]), behind the light (w <= 0), or no caster at that texel (cleared depth:
    // past the light's far plane the saturated ref equals it, and "stored > ref" would darken the rest of the map's square).
    // The ref itself saturates: the far half of a long shadow (ref > 1) still compares with the caster's depth.
    if (tc.w <= 0.0 || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) return vec4(1.0);
    int fw = int(D.tsz[s].w), f = fw & 7;
    if (fw < 8) return vec4(d >= 1.0 || shadow_cmp(f, d, r) ? 1.0 : 0.0);
    // Linear mag filter (tsz.w + 8): compare the 2x2 texels around uv, then blend the four results bilinearly
    // (percentage-closer filtering, as xemu's linear shadow sampler). Each texel without a caster counts as lit.
    vec2 sz = vec2(s == 0 ? textureSize(tex0, 0) : s == 1 ? textureSize(tex1, 0) : s == 2 ? textureSize(tex2, 0) : textureSize(tex3, 0));
    vec2 fr = fract(uv * sz - 0.5);
    vec4 g = s == 0 ? textureGather(tex0, uv) : s == 1 ? textureGather(tex1, uv) : s == 2 ? textureGather(tex2, uv) : textureGather(tex3, uv);
    vec4 lit;   // gather order: (u0,v1) (u1,v1) (u1,v0) (u0,v0)
    for (int i = 0; i < 4; i++) lit[i] = g[i] >= 1.0 || shadow_cmp(f, g[i], r) ? 1.0 : 0.0;
    return vec4(mix(mix(lit.w, lit.z, fr.x), mix(lit.x, lit.y, fr.x), fr.y));
}

// signed du/dv stored offset-binary (gpu_vulkan.c texel(): sign bit flipped, so filtering works): 1 = 5-bit (L6V5U5),
// else 8-bit (V8U8)
float bump_s(float x, float enc) {
    return enc < 1.5 ? (x * 31.0 - 16.0) / 15.0 : (x * 255.0 - 128.0) / 127.0;
}

// BUMPENVMAP (6) / BUMPENVMAP_LUMINANCE (7): 2D fetch at texcoord + matrix * (du, dv) of the previous stage's texel
// (du = blue, dv = green, luminance = red; as xemu's dsdt = t.bg), the luminance variant scaled by L * scale + offset
vec4 bump_tex(int s, uint m, vec4 tc, vec4 prev) {
    if (m != 6u && m != 7u) return stage_tex(s, m, tc);
    vec4 b = D.bump[s], l = D.bumpl[s];
    vec2 d = vec2(bump_s(prev.b, l.z), bump_s(prev.g, l.z));
    // registers 0x1B28.. hold m00 m01 m11 m10 (the XDK's D3DTSS_BUMPENVMAT00/01/11/10 order): du' = m00 du + m10 dv,
    // dv' = m01 du + m11 dv. Reading slot 2 as m10 put both du and dv into u (diagonal 0.65 0 0.65 0 matrices on the
    // squad's armor and weapons smeared the env map into a marbled pattern)
    vec2 uv = tc.xy / (tc.w != 0.0 ? tc.w : 1.0) + vec2(b.x * d.x + b.w * d.y, b.y * d.x + b.z * d.y);
    if (l.w > 0.5) uv *= D.tsz[s].xy;   // linear texture: texel coordinates (offset in texels too, as xemu's texScale)
    vec4 t = s == 1 ? texture(tex1, uv) : s == 2 ? texture(tex2, uv) : texture(tex3, uv);
    if (m == 7u) t.rgb *= clamp(prev.r * l.x + l.y, 0.0, 1.0);   // D3D saturates the luminance factor
    return t;
}

// input mapping (bits 7:5) of a combiner input byte; alpha_portion reads .b / .a instead of .rgb / .aaa
vec3 inp_rgb(uint b) {
    vec4 r = REG[b & 15u];
    vec3 x = (b & 16u) != 0u ? r.aaa : r.rgb;
    switch ((b >> 5) & 7u) {
    case 0u: return clamp(x, 0.0, 1.0);
    case 1u: return 1.0 - clamp(x, 0.0, 1.0);
    case 2u: return 2.0 * clamp(x, 0.0, 1.0) - 1.0;
    case 3u: return 1.0 - 2.0 * clamp(x, 0.0, 1.0);
    case 4u: return clamp(x, 0.0, 1.0) - 0.5;
    case 5u: return 0.5 - clamp(x, 0.0, 1.0);
    case 6u: return x;
    default: return -x;
    }
}
float inp_a(uint b) {
    vec4 r = REG[b & 15u];
    float x = (b & 16u) != 0u ? r.a : r.b;
    switch ((b >> 5) & 7u) {
    case 0u: return clamp(x, 0.0, 1.0);
    case 1u: return 1.0 - clamp(x, 0.0, 1.0);
    case 2u: return 2.0 * clamp(x, 0.0, 1.0) - 1.0;
    case 3u: return 1.0 - 2.0 * clamp(x, 0.0, 1.0);
    case 4u: return clamp(x, 0.0, 1.0) - 0.5;
    case 5u: return 0.5 - clamp(x, 0.0, 1.0);
    case 6u: return x;
    default: return -x;
    }
}

// output scale/bias: bit 15 bias, bits 17:16 scale (x1, x2, x4, x0.5); clamp to [-1, 1]
vec3 outop3(vec3 x, uint ocw) {
    if ((ocw & 0x8000u) != 0u) x -= 0.5;
    uint sc = (ocw >> 16) & 3u;
    x *= sc == 1u ? 2.0 : sc == 2u ? 4.0 : sc == 3u ? 0.5 : 1.0;
    return clamp(x, -1.0, 1.0);
}
float outop1(float x, uint ocw) {
    if ((ocw & 0x8000u) != 0u) x -= 0.5;
    uint sc = (ocw >> 16) & 3u;
    x *= sc == 1u ? 2.0 : sc == 2u ? 4.0 : sc == 3u ? 0.5 : 1.0;
    return clamp(x, -1.0, 1.0);
}

void stage(int st, uint ctl, uint ci, uint co, uint ai, uint ao) {
        if ((ctl & 0x1000u) != 0u) REG[1] = D.cfac[st];
        if ((ctl & 0x10000u) != 0u) REG[2] = D.cfac[8 + st];
        vec3 A = inp_rgb(ci >> 24), B = inp_rgb((ci >> 16) & 0xFFu), C = inp_rgb((ci >> 8) & 0xFFu), Dd = inp_rgb(ci & 0xFFu);
        vec3 cab = (co & 0x2000u) != 0u ? vec3(dot(A, B)) : A * B;
        vec3 ccd = (co & 0x1000u) != 0u ? vec3(dot(C, Dd)) : C * Dd;
        vec3 csum = (co & 0x4000u) != 0u ? (REG[12].a >= 0.5 ? ccd : cab) : cab + ccd;
        cab = outop3(cab, co); ccd = outop3(ccd, co); csum = outop3(csum, co);
        float a = inp_a(ai >> 24), b = inp_a((ai >> 16) & 0xFFu), c = inp_a((ai >> 8) & 0xFFu), d = inp_a(ai & 0xFFu);
        float aab = a * b, acd = c * d;
        float asum = (ao & 0x4000u) != 0u ? (REG[12].a >= 0.5 ? acd : aab) : aab + acd;
        aab = outop1(aab, ao); acd = outop1(acd, ao); asum = outop1(asum, ao);
        uint cd_dst = co & 15u, ab_dst = (co >> 4) & 15u, sum_dst = (co >> 8) & 15u;
        if (cd_dst != 0u) REG[cd_dst].rgb = ccd;
        if (ab_dst != 0u) REG[ab_dst].rgb = cab;
        if (sum_dst != 0u) REG[sum_dst].rgb = csum;
        uint acd_dst = ao & 15u, aab_dst = (ao >> 4) & 15u, asum_dst = (ao >> 8) & 15u;
        if (acd_dst != 0u) REG[acd_dst].a = acd;
        if (aab_dst != 0u) REG[aab_dst].a = aab;
        if (asum_dst != 0u) REG[asum_dst].a = asum;
        if ((co & 0x80000u) != 0u && ab_dst != 0u) REG[ab_dst].a = cab.b;   // AB blue to alpha
        if ((co & 0x40000u) != 0u && cd_dst != 0u) REG[cd_dst].a = ccd.b;   // CD blue to alpha
}

vec3 fx_add = vec3(0.0);     // added to the pixel
float fx_mul = 1.0;          // and what it is multiplied by first
vec3 fx_sheen = vec3(0.0);   // x: part of the pixel's own brightness that shines back

float fx_luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
// the colour of the texture says what it is: grey and bright parts (armour, metal, panels) shine, coloured ones (rock, cloth) hardly
float fx_gloss(vec3 c) {
    float hi = max(c.r, max(c.g, c.b)), lo = min(c.r, min(c.g, c.b)), g = 1.0 - clamp((hi - lo) / (hi + 0.02) * 1.8, 0.0, 1.0);
    return g * g * smoothstep(0.02, 0.55, hi);
}
// the normal leaned by the texture: its bright parts are taken as higher
// size: the size the texture is looked at with. Figures take a coarse one and a low relief: on a 2048 HD armour every painted
// scratch became a bump (a helmet like sandpaper), and the dark eyes of a face became holes
vec3 fx_relief(vec3 n, float size, float high) {
    vec2 uv = i_t0.xy / (i_t0.w != 0.0 ? i_t0.w : 1.0), dx = dFdx(uv), dy = dFdy(uv), ts = vec2(textureSize(tex0, 0));
    float lod = max(0.0, log2(max(ts.x, ts.y) / size));
    ts /= exp2(lod);
    vec3 px = dFdx(i_e), py = dFdy(i_e);
    float s = max(1.0, 1.0 / max(max(length(dx * ts), length(dy * ts)), 1e-4));   // at least a texel apart
    if (s > 64.0) return n;
    lod = max(lod, textureQueryLod(tex0, uv).y);
    float h = fx_luma(textureLod(tex0, uv, lod).rgb), hx = fx_luma(textureLod(tex0, uv + dx * s, lod).rgb) - h, hy = fx_luma(textureLod(tex0, uv + dy * s, lod).rgb) - h;
    vec3 r1 = cross(py, n), r2 = cross(n, px);
    float det = dot(px, r1);
    if (abs(det) < 1e-9) return n;
    vec3 g = (hx * r1 + hy * r2) * (sign(det) / (abs(det) * s)) * high;           // units from black to white
    float l = length(g);
    return normalize(n - g * (0.55 / (0.55 + l)));
}
// replaces the light of the vertices, d0
vec4 fx_shade(vec4 t0, uint m0, vec4 d0) {
    vec3 n = normalize(i_n), v = -normalize(i_e), nb = n;
    if (dot(i_n, i_n) < 0.25) return d0;
    bool tex = (FX & 2u) != 0u && m0 == 1u;
    float gl = 0.0, pw = 24.0;
    bool fig = (FX & 8u) != 0u;
    if (tex) { nb = fx_relief(n, fig ? 256.0 : 512.0, fig ? 0.4 : 1.2); gl = fx_gloss(t0.rgb); pw = 12.0 + 44.0 * gl; }
    float nv = clamp(dot(nb, v), 0.0, 1.0), fr = 1.0 - nv;
    if ((FX & 8u) != 0u && (FX & 3u) != 0u) {
        vec3 c = D.lamb.rgb, spec = vec3(0.0);
        for (int i = 0; i < 8; i++) {
            uint t = (D.lctl.z >> uint(i * 2)) & 3u;
            if (t == 0u) continue;
            vec3 l = D.lgt[i * 4 + 2].xyz;
            float att = 1.0;
            if (t != 1u) {
                l -= i_e;
                float r = length(l);
                if (r > D.lgt[i * 4 + 1].w) continue;
                vec3 k = D.lgt[i * 4 + 3].xyz;
                float q = k.x + k.y * r + k.z * r * r;
                att = q > 0.0 ? 1.0 / q : 1.0;
                if (t == 3u) {
                    vec4 sd = D.lspot[i * 2 + 1];
                    vec3 fo = D.lspot[i * 2].xyz;
                    float sp = dot(sd.xyz, r > 0.0 ? l / r : l) + sd.w;
                    if (sp <= 0.0) att = 0.0;
                    else if (sp < 1.0) {
                        float f = 0.0, den = fo.y * sp + fo.z;
                        if (sp > -fo.x) f = den == 0.0 ? 1.0 : den > 0.0 ? clamp((sp + fo.x) / den, 0.0, 1.0) : 0.0;
                        att *= f;
                    }
                }
            }
            l = dot(l, l) > 0.0 ? normalize(l) : vec3(0.0);
            vec3 dif = D.lgt[i * 4 + 1].rgb * min(att, 4.0);
            float nl = max(dot(nb, l), 0.0);
            c += D.lgt[i * 4].rgb * att + dif * nl;
            spec += dif * (nl > 0.0 ? pow(clamp(dot(nb, normalize(l + v)), 0.0, 1.0), pw) : 0.0);
        }
        d0 = vec4(clamp(c, 0.0, 1.0), d0.a);
        fx_add += spec * gl * 0.7;
        // their shape: a little darker where they face away from the upper left in front
        if ((FX & 1u) != 0u) fx_mul = 0.84 + 0.30 * clamp(dot(nb, normalize(vec3(-0.45, 0.7, -0.55))) * 0.5 + 0.5, 0.0, 1.0);
        fx_sheen.x = gl * fr * fr * fr * 0.5;
    } else if (tex) {
        // the level: its light is baked in. The relief is seen by the key light, the shine is a part of the baked light
        fx_mul = clamp(1.0 + 0.8 * (dot(nb, D.fxk.xyz) - dot(n, D.fxk.xyz)), 0.55, 1.5);
        fx_sheen.x = gl * (pow(clamp(dot(nb, normalize(D.fxk.xyz + v)), 0.0, 1.0), pw) * 0.7 + fr * fr * fr * 0.45);
    }
    if ((FX & 4u) != 0u) {
        float no = dot(n, v), fe = (1.0 - clamp(no, 0.0, 1.0)) * smoothstep(-0.02, 0.22, no);   // none where the normal has turned away: it speckles
        fx_add += vec3(0.30, 0.42, 0.75) * (D.fxk.w * 1.5 * fe * fe * fe * clamp(dot(n, normalize(vec3(0.55, 0.6, 0.35))) * 0.6 + 0.4, 0.0, 1.0));
    }
    return d0;
}

void main() {
    bool sp = SPEC != 0u;
    vec4 t0 = stage_tex(0, sp ? S_TM0 : D.tmode.x, i_t0), t1 = bump_tex(1, sp ? S_TM1 : D.tmode.y, i_t1, t0);
    // point sprites (D.zr.w < 0): stage 3 texcoords are the position in the point (0..1; texels for linear textures)
    uint m3 = sp ? S_TM3 : D.tmode.w;
    vec4 tc3 = i_t3;
    if (D.zr.w < 0.0) tc3 = vec4(gl_PointCoord / (m3 == 2u || m3 == 4u ? D.tsz[3].xy : vec2(1.0)), 1.0, 1.0);   // as xemu pT3
    vec4 t2 = bump_tex(2, sp ? S_TM2 : D.tmode.z, i_t2, t1);
    vec4 t3 = bump_tex(3, m3, tc3, t2);
    uint ctl = sp ? S_CTL : D.comb[0].x;
    REG[0] = vec4(0.0); REG[1] = D.cfac[0]; REG[2] = D.cfac[8]; REG[3] = vec4(D.fogc.rgb, D.fogp.z != 0.0 ? i_fog : 1.0);   // fog disabled: factor 1 (no fog)
    vec4 d0 = i_d0;
    if (FX != 0u) d0 = fx_shade(t0, sp ? S_TM0 : D.tmode.x, d0);
    REG[4] = d0; REG[5] = i_d1; REG[6] = vec4(0.0); REG[7] = vec4(0.0);
    REG[8] = t0; REG[9] = t1; REG[10] = t2; REG[11] = t3;
    REG[12] = vec4(0.0, 0.0, 0.0, t0.a); REG[13] = vec4(0.0); REG[14] = vec4(0.0); REG[15] = vec4(0.0);
    int count = int(min(ctl & 0xFFu, 8u));
    if (sp) {
        if (count > 0) stage(0, ctl, SW0, SW1, SW2, SW3);
        if (count > 1) stage(1, ctl, SW4, SW5, SW6, SW7);
        if (count > 2) stage(2, ctl, SW8, SW9, SW10, SW11);
        if (count > 3) stage(3, ctl, SW12, SW13, SW14, SW15);
    } else
        for (int st = 0; st < count; st++) { uvec4 w = D.comb[1 + st]; stage(st, ctl, w.x, w.y, w.z, w.w); }
    // final combiner: rgb = A*B + (1-A)*C + D, alpha = G; sum = r0 + v1, ef = E*F
    uint f0 = sp ? S_F0 : D.comb[0].y, f1 = sp ? S_F1 : D.comb[0].z;
    REG[1] = D.sfac[0]; REG[2] = D.sfac[1];   // the final combiner has its own constants
    REG[14].rgb = (f1 & 0x80u) != 0u ? clamp(REG[12].rgb + REG[5].rgb, 0.0, 1.0) : REG[12].rgb + REG[5].rgb;
    REG[15].rgb = inp_rgb(f1 >> 24) * inp_rgb((f1 >> 16) & 0xFFu);
    vec3 A = inp_rgb(f0 >> 24), B = inp_rgb((f0 >> 16) & 0xFFu), C = inp_rgb((f0 >> 8) & 0xFFu), Dd = inp_rgb(f0 & 0xFFu);
    vec4 o;
    o.rgb = clamp(A * B + (1.0 - A) * C + Dd, 0.0, 1.0);
    o.a = clamp(inp_a((f1 >> 8) & 0xFFu), 0.0, 1.0);
    if (sp ? S_AF != 0u : D.alpha.z > 0.0) {
        float av = floor(o.a * 255.0 + 0.5), r = D.alpha.x;
        int f = sp ? int(S_AF) - 1 : int(D.alpha.y);
        bool p = true;
        if (f == 0) p = false; else if (f == 1) p = av < r; else if (f == 2) p = av == r; else if (f == 3) p = av <= r;
        else if (f == 4) p = av > r; else if (f == 5) p = av != r; else if (f == 6) p = av >= r;
        if (!p) discard;
    }
    o.a *= D.alpha.w;
    if ((FX & 16u) != 0u) o.a = 1.0;   // the HUD, drawn without blending: covers what is behind it (fx_fg.h)
    if ((FX & 15u) != 0u) {
        float fogf = D.fogp.z != 0.0 ? clamp(i_fog, 0.0, 1.0) : 1.0;
        o.rgb = clamp(o.rgb * mix(1.0, fx_mul, fogf) + (o.rgb * fx_sheen.x + fx_add * (o.a > 0.0 ? 1.0 : 0.0)) * fogf, 0.0, 1.0);
    }
    if (sp) { o_color = o; return; }
    if ((D.mode.w & 255u) == 10u)                                       // RC_DBGCOLOR=10: draw index (gpu_vulkan.c)
        o = vec4(float((D.mode.w >> 8) & 255u) / 255.0, float((D.mode.w >> 16) & 255u) / 255.0, 0.5, 1.0);
    else if (D.mode.w == 1u) o = vec4(1.0, 0.0, 1.0, 1.0);            // RC_DBGCOLOR=1
    else if (D.mode.w == 2u) o = vec4(t0.rgb, 1.0);                     // RC_DBGCOLOR=2: stage 0 texel
    else if (D.mode.w == 3u) o = vec4(i_d0.rgb, 1.0);                   // RC_DBGCOLOR=3: diffuse
    else if (D.mode.w == 4u) o = vec4(REG[12].rgb, 1.0);                // RC_DBGCOLOR=4: r0 after the combiners
    else if (D.mode.w == 12u) {   // RC_DBGCOLOR=12: 8-pixel stripes t1, t2, t3, v0, v1, texcoord 2 direction
        int k = int(gl_FragCoord.y / 8.0) % 6;
        o = vec4(k == 0 ? t1.rgb : k == 1 ? t2.rgb : k == 2 ? t3.rgb : k == 3 ? i_d0.rgb : k == 4 ? i_d1.rgb :
                 normalize(i_t2.xyz + vec3(1e-6)) * 0.5 + 0.5, 1.0);
    }
    else if (D.mode.w == 5u) o = vec4(o.rgb, 1.0);                      // RC_DBGCOLOR=5: final rgb, opaque
    else if (D.mode.w == 6u && g_shadow_dbg.x >= -0.5) o = vec4(fract(g_shadow_dbg.x * 16.0), g_shadow_dbg.y < 0.9999 ? 1.0 : 0.0, g_shadow_dbg.x > g_shadow_dbg.y ? 1.0 : 0.0, 1.0);
    else if (D.mode.w == 9u) o = g_shadow_raw.x > -0.5 || g_shadow_raw.y > -0.5 ?   // RC_DBGCOLOR=9: signed ref, stored, w>0
        vec4(clamp(g_shadow_raw.z * 0.5 + 0.5, 0.0, 1.0), g_shadow_dbg.y, g_shadow_raw.w > 0.0 ? 1.0 : 0.0, 1.0) : vec4(1.0);
    else if (D.mode.w == 7u) o =g_shadow_raw.x > -0.5 ? vec4(fract(g_shadow_raw.x), fract(g_shadow_raw.y), clamp(g_shadow_raw.z * 0.25, 0.0, 1.0), 1.0) : vec4(1.0);
    o_color = o;
}

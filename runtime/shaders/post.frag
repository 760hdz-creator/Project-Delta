#version 450
// World post-processing (gpu_vulkan.c fx_apply), run between the 3D scene and the HUD: edge anti-aliasing (FXAA: luma
// edge search along the edge, then a sub-pixel shift across it) and the blurred ambient occlusion of ao.frag.
layout(std140, set = 0, binding = 0) uniform P {
    vec4 proj;   // see ao.frag
    vec4 zp;
    vec4 rt;
    vec4 opt;
    vec4 area;
    vec4 up, fog, fogc;   // see fxlight.frag
    vec4 par;             // x: lights, y: bloom strength (0 = off), z: fog on, w: debug view (RC_FXDEBUG 3 light, 4 bloom, 5 fog, 6 height)
} p;
layout(set = 0, binding = 1) uniform sampler2D depth_tex;
layout(set = 0, binding = 2) uniform sampler2D color_tex;   // copy of the scene, linear filter
layout(set = 0, binding = 3) uniform sampler2D ao_tex;
layout(set = 0, binding = 4) uniform sampler2D light_tex;
layout(set = 0, binding = 5) uniform sampler2D bloom_tex;
layout(set = 0, binding = 6) uniform sampler2D fog_tex;
layout(location = 0) out vec4 o_color;

vec3 rgb(vec2 px) { return textureLod(color_tex, clamp(px, p.area.xy + 0.5, p.area.zw - 0.5) * p.rt.zw, 0.0).rgb; }
float luma(vec2 px) { return dot(rgb(px), vec3(0.299, 0.587, 0.114)); }

vec3 fxaa(vec2 px) {
    vec3 mid = rgb(px);
    float m = dot(mid, vec3(0.299, 0.587, 0.114));
    float n = luma(px + vec2(0, -1)), s = luma(px + vec2(0, 1)), w = luma(px + vec2(-1, 0)), e = luma(px + vec2(1, 0));
    float lo = min(m, min(min(n, s), min(w, e))), hi = max(m, max(max(n, s), max(w, e))), range = hi - lo;
    if (range < max(0.0312, hi * 0.125)) return mid;
    float nw = luma(px + vec2(-1, -1)), ne = luma(px + vec2(1, -1)), sw = luma(px + vec2(-1, 1)), se = luma(px + vec2(1, 1));
    float eh = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);
    float ev = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);
    bool horz = eh >= ev;
    float l1 = horz ? n : w, l2 = horz ? s : e;
    float g1 = abs(l1 - m), g2 = abs(l2 - m);
    float side = g1 >= g2 ? -1.0 : 1.0;                 // the steeper neighbour
    float avg = 0.5 * ((side < 0.0 ? l1 : l2) + m), gs = 0.25 * max(g1, g2);
    vec2 across = horz ? vec2(0, side) : vec2(side, 0), along = horz ? vec2(1, 0) : vec2(0, 1);
    vec2 p0 = px + across * 0.5;
    const float steps[10] = float[10](1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 4.0, 8.0);
    float da = 0.0, db = 0.0, ea = 0.0, eb = 0.0;
    bool fa = false, fb = false;
    for (int i = 0; i < 10 && !(fa && fb); i++) {
        if (!fa) { da += steps[i]; ea = luma(p0 - along * da) - avg; fa = abs(ea) >= gs; }
        if (!fb) { db += steps[i]; eb = luma(p0 + along * db) - avg; fb = abs(eb) >= gs; }
    }
    float dist = min(da, db), end = da < db ? ea : eb;
    float off = ((m - avg) < 0.0) != (end < 0.0) ? 0.5 - dist / (da + db) : 0.0;
    float blur = clamp(abs((2.0 * (n + s + e + w) + nw + ne + sw + se) / 12.0 - m) / range, 0.0, 1.0);
    blur = smoothstep(0.0, 1.0, blur);
    return rgb(px + across * max(off, blur * blur * 0.4));
}

float lin(ivec2 c) {
    float z = texelFetch(depth_tex, clamp(c, ivec2(p.area.xy), ivec2(p.area.zw) - 1), 0).x;
    return z >= 1.0 ? 1e6 : p.zp.y / min(z - p.zp.x, -1e-7);
}

// 4x4 box (one period of ao.frag's pattern), samples across a depth step left out
float ao(ivec2 c) {
    int d = int(p.opt.x);
    float w = lin(c), sum = 0.0, wt = 0.0;
    ivec2 a = c / d, first = ivec2(p.area.xy) / d, last = (ivec2(p.area.zw) + d - 1) / d - 1;
    for (int y = -2; y < 2; y++)
        for (int x = -2; x < 2; x++) {
            ivec2 q = clamp(a + ivec2(x, y), first, last);
            float k = max(1.0 - abs(lin(q * d + d / 2) - w) / (2.0 + 0.03 * w), 0.0);
            sum += k * texelFetch(ao_tex, q, 0).x;
            wt += k;
        }
    return wt > 0.0 ? sum / wt : 1.0;
}

// a half or quarter size picture enlarged along the depth edges
vec4 grow(sampler2D t, ivec2 c) {
    ivec2 n = textureSize(t, 0);
    vec2 q = gl_FragCoord.xy * p.rt.zw * vec2(n) - 0.5, f = fract(q), k = p.rt.xy / vec2(n);
    float w = lin(c), ws = 0.0;
    vec4 s = vec4(0);
    for (int i = 0; i < 4; i++) {
        ivec2 o = ivec2(i & 1, i >> 1), a = clamp(ivec2(floor(q)) + o, ivec2(0), n - 1);
        vec2 l = mix(1.0 - f, f, vec2(o));
        float g = (l.x * l.y + 0.001) / (0.02 + abs(lin(ivec2((vec2(a) + 0.5) * k)) - w) / w);
        s += texelFetch(t, a, 0) * g;
        ws += g;
    }
    return s / ws;
}

void main() {
    ivec2 c = ivec2(gl_FragCoord.xy);
    vec4 src = texelFetch(color_tex, c, 0);
    vec3 col = p.opt.y != 0.0 ? fxaa(gl_FragCoord.xy) : src.rgb;
    vec4 ray = p.opt.z == 2.0 ? grow(light_tex, c) : vec4(0);   // ray traced (rt.comp): light and openness
    float occ = p.opt.z == 2.0 ? ray.a : p.opt.z != 0.0 ? ao(c) : 1.0;
    int view = int(p.par.w);
    vec3 bs = col * occ, lt = vec3(0), bl = vec3(0);
    vec4 fg = vec4(0, 0, 0, 1);
    if (p.par.x > 0.0) {
        lt = (p.opt.z == 2.0 ? ray.rgb : grow(light_tex, c).rgb) * p.par.x;
        // soft-capped by the headroom a pixel has: bright walls keep their texture instead of turning white
        vec3 ad = bs * lt + lt * 0.03;
        float lb = dot(bs, vec3(0.299, 0.587, 0.114)), la = dot(ad, vec3(0.299, 0.587, 0.114)), hr = max(0.9 - lb, 0.0) * mix(0.8, 0.2, smoothstep(0.25, 0.7, lb));   // little on what is bright: a hologram stays readable
        if (la > 1e-4) bs += ad * (hr > 1e-4 ? hr * (1.0 - exp(-la / hr)) / la : 0.0);
    }
    if (p.par.y > 0.0) {
        bl = textureLod(bloom_tex, gl_FragCoord.xy * p.rt.zw, 0.0).rgb * p.par.y;
        float m = max(bl.r, max(bl.g, bl.b));
        if (m > 1e-4) bl *= 0.3 * (1.0 - exp(-m / 0.3)) / m;   // a halo, never a white-out
        bl *= 1.0 - clamp(bs, 0.0, 1.0);                       // screen: what is white already stays as it is
    }
    if (p.par.z > 0.0) fg = grow(fog_tex, c);
    vec3 r = bs * fg.a + fg.rgb + bl;
    if (p.opt.w != 0.0) r = vec3(occ);
    if (view == 3 || view == 11) r = lt;
    if (view == 12) r = vec3(occ);
    if (view == 4) r = bl;
    if (view == 5) r = fg.rgb;
    if (view == 6) {   // height under (red) and over (green) the eye, 500 units = full
        float w = lin(c);
        float h = dot(p.up.xyz, vec3((vec2(c) + 0.5 - p.proj.zw) / p.proj.xy * w, w));
        r = vec3(clamp(-h / 500.0, 0.0, 1.0), clamp(h / 500.0, 0.0, 1.0), fract(w / 1000.0));
    }
    o_color = vec4(r, src.a);   // alpha kept: the HUD may blend with it
}

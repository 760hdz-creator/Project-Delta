#version 450
// Enhanced lighting and fog (gpu_vulkan.c fx_apply), several small passes picked by opt.w:
//   1 light of the frame's glowing sprites (bolts, sparks, fire: fx_light.h) on the surfaces the depth buffer shows
//   2 the bright parts of the picture, a quarter of its size    3 one direction of a wide blur (opt.xy = texel step)
//   4 haze and ground mist: what the air between the eye and the surface adds (rgb), what it lets through (a)
//   5 the depth buffer over the one kept from before the game cleared it (gpu_vulkan.c fx_merge_depth)
layout(std140, set = 0, binding = 0) uniform P {
    vec4 proj;   // see ao.frag
    vec4 zp;     // depth = x + y / w
    vec4 rt;     // size of the 3D picture, 1 / that
    vec4 opt;    // x, y: pass 1 and 4: host pixels per output pixel; pass 3: texel step. z: pass 2's threshold (< 0: everything)
    vec4 area;
    vec4 up;     // world up in view space (x right, y down, z into the screen); w: the eye's height over the floor
    vec4 fog;    // haze per unit, mist per unit at the floor, the height over which it thins to a third, how far it reaches
    vec4 fogc;   // rgb: the game's own fog colour here; w: number of lights
    vec4 par;    // light strength, bloom strength, debug view
    vec4 lp[24]; // position in view space, radius
    vec4 lc[24]; // colour times strength
} p;
layout(set = 0, binding = 1) uniform sampler2D depth_tex;
layout(set = 0, binding = 2) uniform sampler2D color_tex;
layout(location = 0) out vec4 o;

vec3 pos(vec2 px) {
    ivec2 c = clamp(ivec2(px), ivec2(p.area.xy), ivec2(p.area.zw) - 1);
    float z = texelFetch(depth_tex, c, 0).x;
    float w = z >= 1.0 ? 1e6 : p.zp.y / min(z - p.zp.x, -1e-7);
    return vec3((vec2(c) + 0.5 - p.proj.zw) / p.proj.xy * w, w);
}

void light() {
    vec2 px = gl_FragCoord.xy * p.opt.x;
    vec3 P = pos(px), s = vec3(0);
    o = vec4(0, 0, 0, 1);
    if (P.z > 2e4) return;
    vec2 e = vec2(p.opt.x, 0);
    vec3 l = P - pos(px - e.xy), r = pos(px + e.xy) - P, u = P - pos(px - e.yx), d = pos(px + e.yx) - P;
    vec3 n = cross(abs(l.z) < abs(r.z) ? l : r, abs(u.z) < abs(d.z) ? u : d);
    n = dot(n, n) > 0.0 ? normalize(n) : vec3(0, 0, -1);
    if (dot(n, P) > 0.0) n = -n;
    for (int i = 0; i < int(p.fogc.w); i++) {
        vec3 v = p.lp[i].xyz - P;
        float d2 = dot(v, v), a = max(1.0 - d2 / (p.lp[i].w * p.lp[i].w), 0.0);
        s += p.lc[i].rgb * (a * a * (max(dot(n, v) * inversesqrt(d2 + 1.0), 0.0) * 0.8 + 0.2));
    }
    o.rgb = s / (1.0 + 0.4 * max(s.r, max(s.g, s.b)));   // many lights close by (a hologram) do not drown the picture
}

void bright() {
    vec3 c = vec3(0);
    vec2 uv = gl_FragCoord.xy * p.opt.xy;
    for (int i = 0; i < 4; i++) c += textureLod(color_tex, uv + (vec2(i & 1, i >> 1) * 2.0 - 1.0) * p.opt.xy * 0.25, 0.0).rgb;
    c *= 0.25;
    o = vec4(p.opt.z < 0.0 ? c : c * smoothstep(p.opt.z, p.opt.z + 0.3, max(c.r, max(c.g, c.b))), 1);
}

void blur() {
    vec2 uv = gl_FragCoord.xy / vec2(textureSize(color_tex, 0));
    vec3 c = vec3(0);
    float ws = 0.0;
    for (int i = -7; i <= 7; i++) {
        float w = exp(-float(i * i) / 24.0);
        c += textureLod(color_tex, uv + p.opt.xy * float(i) * 1.5, 0.0).rgb * w;
        ws += w;
    }
    o = vec4(c / ws, 1);
}

void fog() {
    vec2 px = gl_FragCoord.xy * p.opt.x;
    vec3 P = pos(px), rd = normalize(P), sum = vec3(0);
    float far = min(length(P), p.fog.w), tr = 1.0;
    float jit = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    vec3 amb = textureLod(color_tex, px * p.rt.zw, 0.0).rgb;                   // the air takes the colour of the place
    amb = mix(vec3(dot(amb, vec3(0.299, 0.587, 0.114))), amb, 0.75) * 1.1 + p.fogc.rgb * 0.18 + 0.02;
    for (int i = 0; i < 20; i++) {                                             // short steps near the eye, long ones far off
        float a0 = float(i) / 20.0, a1 = float(i + 1) / 20.0, am = (float(i) + jit) / 20.0, dt = far * (a1 * a1 - a0 * a0);
        vec3 q = rd * (far * am * am), l = amb;
        float h = dot(p.up.xyz, q) + p.up.w;
        float d = p.fog.x + p.fog.y * exp(-max(h, 0.0) / p.fog.z);
        for (int j = 0; j < min(int(p.fogc.w), 12); j++) {
            vec3 e = p.lp[j].xyz - q;
            float g = max(1.0 - dot(e, e) / (p.lp[j].w * p.lp[j].w), 0.0);
            l += p.lc[j].rgb * (g * g * g * 0.5);
        }
        float a = exp(-d * dt);
        sum += l * (tr * (1.0 - a));
        tr *= a;
    }
    float k = 1.0 - tr, k2 = 0.6 * (1.0 - exp(-k / 0.6));                      // never more than about half covered: enemies stay visible
    o = vec4(sum * (k > 1e-4 ? k2 / k : 1.0), 1.0 - k2);
}

void main() {
    int m = int(p.opt.w);
    if (m == 1) light();
    else if (m == 2) bright();
    else if (m == 3) blur();
    else if (m == 4) fog();
    else {
        ivec2 c = ivec2(gl_FragCoord.xy);
        float z = texelFetch(depth_tex, c, 0).x;
        o = vec4(z < 1.0 ? z : texelFetch(color_tex, min(c, textureSize(color_tex, 0) - 1), 0).x, 0, 0, 1);
    }
}

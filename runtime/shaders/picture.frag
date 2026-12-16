#version 450
// Last pass over the whole picture, HUD included (gpu_vulkan.c picture_pass), at the size it is shown: sharpening, CRT
// look, then contrast, colour strength and colour mood. The same looks as Project Gauntlet's.
layout(std140, set = 0, binding = 0) uniform P {
    vec4 pp;   // x: sharpening 0..1; y: 0 = sharpen (contrast adaptive), 1 = RCAS after FSR 1, 2 = none (NIS did it); z: CRT; w: source lines
    vec4 cc;   // x: unused; y: contrast, z: colour strength (-0.5..0.5); w: mood 1 warm, 2 cold, 3 grim, 4 vivid
    vec4 rt;   // output size, 1 / that
} p;
layout(set = 0, binding = 1) uniform sampler2D tx;
layout(location = 0) out vec4 o_color;

vec3 S(float x, float y) { return textureLod(tx, (gl_FragCoord.xy + vec2(x, y)) * p.rt.zw, 0.0).rgb; }

vec3 grade(vec3 c) {
    if (p.cc.y == 0.0 && p.cc.z == 0.0 && p.cc.w == 0.0) return c;
    float g = dot(c, vec3(0.299, 0.587, 0.114));
    float sat = 1.0 + p.cc.z * (p.cc.z > 0.0 ? 1.6 : 2.0), con = 1.0 + p.cc.y;
    vec3 sh = vec3(1), hi = vec3(1);
    int m = int(p.cc.w);
    if (m == 1) { hi = vec3(1.06, 1.0, 0.88); sh = vec3(1.04, 0.99, 0.92); sat *= 1.06; }
    if (m == 2) { hi = vec3(0.93, 1.0, 1.08); sh = vec3(0.86, 0.98, 1.14); sat *= 0.92; }
    if (m == 3) { hi = vec3(1.04, 1.0, 0.94); sh = vec3(0.84, 0.98, 1.06); sat *= 0.68; con *= 1.14; }
    if (m == 4) { sat *= 1.28; con *= 1.06; }
    c = clamp(mix(vec3(g), c, sat) * mix(sh, hi, smoothstep(0.0, 0.6, g)), 0.0, 1.0);
    if (con > 1.0) c = mix(c, c * c * (3.0 - 2.0 * c), min((con - 1.0) * 1.6, 1.0));
    else if (con < 1.0) c = 0.5 + 0.5 * (2.0 * c - 1.0) * con;
    return clamp(c, 0.0, 1.0);
}

void main() {
    vec3 c = S(0, 0);
    if (p.pp.y < 1.5 && (p.pp.x > 0.0 || p.pp.y > 0.5)) {
        vec3 n = S(0, -1), s = S(0, 1), w = S(-1, 0), e = S(1, 0);
        if (p.pp.y > 0.5) {   // RCAS (FSR 1): 0.6 with the setting off, 1 at its highest
            vec3 mn = min(min(n, w), min(e, s)), mx = max(max(n, w), max(e, s));
            vec3 lo = -mn / max(4.0 * mx, 1e-5), hi = (1.0 - mx) / min(4.0 * mn - 4.0, -1e-5), w3 = max(lo, hi);
            float k = max(-0.1875, min(max(w3.r, max(w3.g, w3.b)), 0.0)) * mix(0.6, 1.0, p.pp.x);
            c = clamp((k * (n + w + e + s) + c) / (4.0 * k + 1.0), 0.0, 1.0);
        } else {
            vec3 mn = min(c, min(min(n, s), min(e, w))), mx = max(c, max(max(n, s), max(e, w)));
            vec3 k = -sqrt(clamp(min(mn, 1.0 - mx) / max(mx, 1e-4), 0.0, 1.0)) * mix(0.125, 0.2, p.pp.x);
            c = clamp((c + (n + s + e + w) * k) / (1.0 + 4.0 * k), 0.0, 1.0);
        }
    }
    if (p.pp.z > 0.0) {   // scanlines on the game's lines, a faint RGB mask, a soft vignette
        vec2 uv = gl_FragCoord.xy * p.rt.zw, v = uv * (1.0 - uv);
        float sl = sin(uv.y * p.pp.w * 3.14159265);
        sl = 0.62 + 0.38 * sl * sl;
        int m = int(gl_FragCoord.x) % 3;
        vec3 mask = vec3(m == 0 ? 1.0 : 0.9, m == 1 ? 1.0 : 0.9, m == 2 ? 1.0 : 0.9);
        c = clamp(c * sl * mask * clamp(pow(v.x * v.y * 16.0, 0.15), 0.0, 1.0) * 1.22, 0.0, 1.0);
    }
    o_color = vec4(grade(c), 1.0);
}

#version 450
// FSR 1 edge-adaptive upscaling (AMD FidelityFX Super Resolution 1.0, EASU, MIT: see runtime/src/fsr1_LICENSE.txt),
// written again here as a pixel shader, as in Project Gauntlet. Run by gpu_vulkan.c picture_pass (RC_UPSCALE=1..3);
// picture.frag sharpens the result (RCAS).
layout(std140, set = 0, binding = 0) uniform P { vec4 unused0, unused1; vec4 rt; } p;   // rt: output size, 1 / that
layout(set = 0, binding = 1) uniform sampler2D tx;
layout(location = 0) out vec4 o_color;

float Y(vec3 c) { return c.g + 0.5 * (c.r + c.b); }
float E(float a, float b, float c, float d) {
    float m = max(abs(c - b), abs(b - a)), e = clamp(abs(d) / max(m, 1e-5), 0.0, 1.0);
    return e * e;
}
// a above, b left, c here, d right, e below: direction, length
vec3 S(float w, float a, float b, float c, float d, float e) {
    return vec3(d - b, e - a, E(b, c, d, d - b) + E(a, c, e, e - a)) * w;
}
vec4 tap(vec2 o, vec3 c, vec2 dir, vec2 l2, float lob) {
    vec2 v = vec2(dot(o, dir), dot(o, vec2(-dir.y, dir.x))) * l2;
    float d = min(dot(v, v), 1.0 / lob), b = 0.4 * d - 1.0, a = lob * d - 1.0;
    b = 1.5625 * b * b - 0.5625;
    a = a * a * b;
    return vec4(c * a, a);
}

void main() {
    vec2 sz = vec2(textureSize(tx, 0)), q = gl_FragCoord.xy * p.rt.zw * sz - 0.5, f0 = floor(q), r = q - f0;
#define T(x, y) textureLod(tx, (f0 + vec2(x, y) + 0.5) / sz, 0.0).rgb
    vec3 b = T(0, -1), c = T(1, -1), e = T(-1, 0), f = T(0, 0), g = T(1, 0), h = T(2, 0);
    vec3 i = T(-1, 1), j = T(0, 1), k = T(1, 1), l = T(2, 1), n = T(0, 2), o = T(1, 2);
    float fY = Y(f), gY = Y(g), jY = Y(j), kY = Y(k);
    vec3 s = S((1.0 - r.x) * (1.0 - r.y), Y(b), Y(e), fY, gY, jY) + S(r.x * (1.0 - r.y), Y(c), fY, gY, Y(h), kY)
           + S((1.0 - r.x) * r.y, fY, Y(i), jY, kY, Y(n)) + S(r.x * r.y, gY, jY, kY, Y(l), Y(o));
    float d2 = dot(s.xy, s.xy);
    vec2 dir = d2 < 1.0 / 32768.0 ? vec2(1, 0) : s.xy / sqrt(max(d2, 1e-9));
    float len = s.z * 0.5;
    len *= len;
    float st = 1.0 / max(abs(dir.x), abs(dir.y));
    vec2 l2 = vec2(1.0 + (st - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 - 0.29 * len;
#define A(x, y, c) tap(vec2(x, y) - r, c, dir, l2, lob)
    vec4 a = A(0, -1, b) + A(1, -1, c) + A(-1, 0, e) + A(0, 0, f) + A(1, 0, g) + A(2, 0, h)
           + A(-1, 1, i) + A(0, 1, j) + A(1, 1, k) + A(2, 1, l) + A(0, 2, n) + A(1, 2, o);
    o_color = vec4(clamp(a.rgb / a.a, min(min(f, g), min(j, k)), max(max(f, g), max(j, k))), 1.0);
}

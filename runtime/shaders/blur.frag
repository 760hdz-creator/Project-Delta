#version 450
// Motion blur (RC_BLUR): the scene smeared along its motion vectors. Also the debug views of those vectors.
layout(std140, set = 0, binding = 0) uniform P { vec4 proj, zp, rt, opt, area; } p;   // opt: how much of the move, view, longest smear in pixels
layout(set = 0, binding = 1) uniform sampler2D motion_tex;
layout(set = 0, binding = 2) uniform sampler2D color_tex;
layout(set = 0, binding = 3) uniform sampler2D prev_tex;
layout(set = 0, binding = 4) uniform sampler2D depth_tex;
layout(location = 0) out vec4 o;

float lin(vec2 uv) {
    float z = textureLod(depth_tex, uv, 0.0).x;
    return z >= 1.0 ? 1e6 : p.zp.y / min(z - p.zp.x, -1e-7);
}

void main() {
    vec2 uv = gl_FragCoord.xy * p.rt.zw, mv = textureLod(motion_tex, uv, 0.0).xy * vec2(textureSize(color_tex, 0)) / vec2(textureSize(motion_tex, 0));
    vec4 c = texelFetch(color_tex, ivec2(gl_FragCoord.xy), 0);
    int view = int(p.opt.y);
    o = c;
    if (view == 8) { o.rgb = vec3(0.5 + mv * 0.02, 0.5); return; }
    if (view == 9) { o.rgb = abs(c.rgb - textureLod(prev_tex, uv + mv * p.rt.zw, 0.0).rgb) * 4.0; return; }
    if (view == 10) { o.rgb = abs(c.rgb - textureLod(prev_tex, uv, 0.0).rgb) * 4.0; return; }
    vec2 s = mv * p.opt.x;
    float l = length(s);
    if (l > p.opt.z) s *= p.opt.z / l;
    if (l < 0.5) return;
    float w0 = lin(uv), jit = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))), ws = 1.0;
    vec3 sum = c.rgb;
    for (int i = 0; i < 12; i++) {
        vec2 q = uv + s * ((float(i) + jit) / 12.0 - 0.5) * p.rt.zw;
        // what is clearly nearer does not smear over this pixel unless it moves as well (the weapon stays sharp)
        float w = lin(q) < w0 * 0.8 ? clamp(length(textureLod(motion_tex, q, 0.0).xy) / max(l, 1.0), 0.0, 1.0) : 1.0;
        w *= all(equal(clamp(q, vec2(0), vec2(1)), q)) ? 1.0 : 0.0;
        sum += textureLod(color_tex, q, 0.0).rgb * w;
        ws += w;
    }
    o.rgb = sum / ws;
}

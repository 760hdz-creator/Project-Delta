#version 450
// Motion vectors (fx_motion.h), in host pixels from here to the place in the last frame. MODE 0: the camera's move, for every
// pixel, from its depth. MODE 1: one moving object, only where it is what the depth buffer shows.
layout(constant_id = 0) const int MODE = 0;
layout(std140, set = 0, binding = 0) uniform P {
    vec4 now[4];    // MODE 0: this frame's screen (x, y, depth, 1) * w to the last one's
    vec4 prev[4];
    vec4 size;
    vec4 jit;
    ivec4 vtx;
} p;
layout(set = 0, binding = 3) uniform sampler2D depth_tex;
layout(location = 0) in vec3 i_now;
layout(location = 1) in vec3 i_prev;
layout(location = 0) out vec2 o;

void main() {
    float d = texelFetch(depth_tex, ivec2(gl_FragCoord.xy), 0).x;
    if (MODE == 0) {
        float w = d >= 1.0 ? 60000.0 : p.jit.w / min(d - p.jit.z, -1e-7);
        vec2 s = (gl_FragCoord.xy - p.jit.xy) / p.size.z;
        vec4 q = vec4(s * w, p.jit.z * w + p.jit.w, w);
        float pw = dot(p.now[3], q);
        o = pw > 1.0 ? (vec2(dot(p.now[0], q), dot(p.now[1], q)) / pw - s) * p.size.z : vec2(0);
    } else {
        // the same surface? compared as view distances, 2 % apart at most
        float a = p.jit.w / min(d - p.jit.z, -1e-7);
        if (d >= 1.0 || abs(a - i_now.z) > 0.02 * i_now.z || i_prev.z < 1.0) discard;
        o = (i_prev.xy / i_prev.z - i_now.xy / i_now.z) * p.size.z;
    }
    o = clamp(o, vec2(-4000), vec2(4000));
}

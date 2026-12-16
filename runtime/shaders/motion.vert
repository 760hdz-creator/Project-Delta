#version 450
// Motion vectors (fx_motion.h): a moving object again, with its vertices of this frame and of the last one
layout(std140, set = 0, binding = 0) uniform P {
    vec4 now[4];    // object to screen: x, y = guest pixels times w, depth times w, w
    vec4 prev[4];   // the same in the last frame
    vec4 size;      // guest size of the surface, host pixels per guest pixel
    vec4 jit;       // shift of this frame's picture in host pixels; z, w: depth = z + w / view distance
    ivec4 vtx;      // float4s per vertex, place of the position in it
} p;
layout(std430, set = 0, binding = 1) readonly buffer A { vec4 a[]; };
layout(std430, set = 0, binding = 2) readonly buffer B { vec4 b[]; };
layout(location = 0) out vec3 o_now;
layout(location = 1) out vec3 o_prev;

vec4 mul(vec4 m[4], vec4 v) { return vec4(dot(m[0], v), dot(m[1], v), dot(m[2], v), dot(m[3], v)); }

void main() {
    int i = 16 + gl_VertexIndex * p.vtx.x + p.vtx.y;
    vec4 n = mul(p.now, vec4(a[i].xyz, 1)), o = mul(p.prev, vec4(b[i].xyz, 1));
    o_now = n.xyw;
    o_prev = o.xyw;
    gl_Position = vec4(n.xy * 2.0 / p.size.xy - n.w + p.jit.xy * 2.0 / (p.size.xy * p.size.z) * n.w, n.z, n.w);
}

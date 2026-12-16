#version 450
// full-screen triangle for motion.frag MODE 0
layout(location = 0) out vec3 o_now;
layout(location = 1) out vec3 o_prev;
void main() {
    o_now = o_prev = vec3(0);
    gl_Position = vec4(float((gl_VertexIndex << 1) & 2) * 2.0 - 1.0, float(gl_VertexIndex & 2) * 2.0 - 1.0, 0, 1);
}

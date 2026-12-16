#version 450
// HDR output (gpu_vulkan.c hdr_pass): the finished SDR picture, menu included, into an scRGB window image (1.0 = 80 nits).
// The same curve as Project Gauntlet's: SDR white at paper white, the brightest channel pushed above it past a knee.
layout(std140, set = 0, binding = 0) uniform P {
    vec4 h;   // x: paper white / 80; y: peak / paper - 1 (0 = no highlights); z: knee
} p;
layout(set = 0, binding = 1) uniform sampler2D tx;
layout(location = 0) out vec4 o_color;

void main() {
    vec3 c = texelFetch(tx, ivec2(gl_FragCoord.xy), 0).rgb;
    vec3 l = pow(max(c, vec3(1e-5)), vec3(2.2));      // a plain 2.2 curve keeps blacks black
    float y = max(l.r, max(l.g, l.b)), e = max(y - p.h.z, 0.0) / (1.0 - p.h.z);
    o_color = vec4(l * (1.0 + p.h.y * e * e / max(y, 1e-4)) * p.h.x, 1.0);
}

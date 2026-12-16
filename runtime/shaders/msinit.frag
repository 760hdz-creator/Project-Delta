#version 450
// MSAA (gpu_vulkan.c ms_start): the single-sample colour and depth pictures into every sample of the multisampled ones
layout(set = 0, binding = 1) uniform sampler2D depth_tex;
layout(set = 0, binding = 2) uniform sampler2D color_tex;
layout(location = 0) out vec4 o;

void main() {
    ivec2 c = ivec2(gl_FragCoord.xy);
    o = texelFetch(color_tex, c, 0);
    gl_FragDepth = texelFetch(depth_tex, c, 0).x;
}

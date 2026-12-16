#version 450
// The 3D scene, drawn small, moves to the full-size surface the HUD is drawn on (fx_up.h): colour and depth
layout(std140, set = 0, binding = 0) uniform P { vec4 proj, zp, rt, opt, area; } p;   // opt.xy: used part of the colour image, zw: of the depth image
layout(set = 0, binding = 1) uniform sampler2D depth_tex;
layout(set = 0, binding = 2) uniform sampler2D color_tex;
layout(location = 0) out vec4 o;

void main() {
    vec2 uv = gl_FragCoord.xy * p.rt.zw;
    o = textureLod(color_tex, uv * p.opt.xy, 0.0);
    gl_FragDepth = texelFetch(depth_tex, ivec2(uv * p.opt.zw * vec2(textureSize(depth_tex, 0))), 0).x;
}

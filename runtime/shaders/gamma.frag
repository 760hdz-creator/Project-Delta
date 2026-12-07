#version 450
// Display gamma ramp (gpu_vulkan.c gamma_pass): the Xbox's video DAC maps every scanned-out 8-bit channel through the
// 256-entry RGB palette that D3D SetGammaRamp writes (nv2a.c g_gamma; the game's Brightness option). Run on the image
// that is about to be shown, so render targets and the HUD's own blending are unaffected.
layout(std140, set = 0, binding = 0) uniform P { vec4 unused; } p;
layout(set = 0, binding = 1) uniform sampler2D color_tex;   // final image, nearest texel (same size as the target)
layout(set = 0, binding = 2) uniform sampler2D lut_tex;     // 256 x 1, RGB = ramp
layout(set = 0, binding = 3) uniform sampler2D unused_tex;
layout(location = 0) out vec4 o_color;

void main() {
    vec3 c = texelFetch(color_tex, ivec2(gl_FragCoord.xy), 0).rgb;
    ivec3 i = ivec3(clamp(c * 255.0 + 0.5, 0.0, 255.0));
    o_color = vec4(texelFetch(lut_tex, ivec2(i.r, 0), 0).r, texelFetch(lut_tex, ivec2(i.g, 0), 0).g,
                   texelFetch(lut_tex, ivec2(i.b, 0), 0).b, 1.0);
}

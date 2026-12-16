#version 450
// Frame generation (fx_fg.h): the scene's motion vectors (MODE opt.x = 0) or depth (1) at the size and place of the game's
// picture in the window, in window pixels.
layout(std140, set = 0, binding = 0) uniform P { vec4 proj, zp, rt, opt, area; } p;   // area: place of the picture (x, y, w, h); opt.y: view
layout(set = 0, binding = 1) uniform sampler2D tex;
layout(location = 0) out vec4 o;

void main() {
    vec2 uv = (gl_FragCoord.xy - p.area.xy) / p.area.zw;
    bool in_pic = all(greaterThanEqual(uv, vec2(0))) && all(lessThan(uv, vec2(1)));
    vec2 size = vec2(textureSize(tex, 0));
    vec4 t = texelFetch(tex, ivec2(clamp(uv, vec2(0), vec2(0.99999)) * size), 0);
    if (p.opt.x < 0.5) o = in_pic ? vec4(t.xy * p.area.zw / size, 0, 0) : vec4(0);
    else o = in_pic ? vec4(t.x) : vec4(1);
}

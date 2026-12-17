#version 450
// Frame generation (fx_fg.h): the scene's motion vectors (MODE opt.x = 0) or depth (1) at the size and place of the game's
// picture in the window, in window pixels. The HUD as a layer of its own: 2: the scene with nothing over it yet (alpha 0);
// 3: how much the HUD covers (alpha of tex, opt.zw its size) and its colour, from the picture with (tex2) and without it
// (tex3); 4: that layer (tex2) over a picture (tex).
layout(std140, set = 0, binding = 0) uniform P { vec4 proj, zp, rt, opt, area; } p;   // area: place of the picture (x, y, w, h); opt.y: view
layout(set = 0, binding = 1) uniform sampler2D tex;
layout(set = 0, binding = 2) uniform sampler2D tex2;
layout(set = 0, binding = 3) uniform sampler2D tex3;
layout(location = 0) out vec4 o;

void main() {
    vec2 uv = (gl_FragCoord.xy - p.area.xy) / p.area.zw;
    bool in_pic = all(greaterThanEqual(uv, vec2(0))) && all(lessThan(uv, vec2(1)));
    ivec2 at = ivec2(gl_FragCoord.xy);
    if (p.opt.x == 2.0) { o = vec4(texelFetch(tex, at, 0).rgb, 0); return; }
    if (p.opt.x == 4.0) { vec4 u = texelFetch(tex2, at, 0); o = vec4(u.rgb + texelFetch(tex, at, 0).rgb * (1.0 - u.a), 1); return; }
    if (p.opt.x == 3.0) {
        if (!in_pic) { o = vec4(0); return; }
        vec2 k = p.opt.zw / p.area.zw, c = uv * p.opt.zw;
        int n = clamp(int(ceil(max(k.x, k.y))), 1, 8);
        float a = 0.0;
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++)
            a += texelFetch(tex, ivec2(clamp(c + ((vec2(x, y) + 0.5) / float(n) - 0.5) * k, vec2(0), p.opt.zw - 1.0)), 0).a;
        a /= float(n * n);
        o = vec4(clamp(texelFetch(tex2, at, 0).rgb - texelFetch(tex3, at, 0).rgb * (1.0 - a), 0.0, 1.0), a);
        return;
    }
    vec2 size = vec2(textureSize(tex, 0));
    vec4 t = texelFetch(tex, ivec2(clamp(uv, vec2(0), vec2(0.99999)) * size), 0);
    if (p.opt.x < 0.5) o = in_pic ? vec4(t.xy * p.area.zw / size, 0, 0) : vec4(0);
    else o = in_pic ? vec4(t.x) : vec4(1);
}

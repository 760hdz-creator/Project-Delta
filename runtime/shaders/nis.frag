#version 450
// NVIDIA Image Scaling (NIS) v1.0.3, scaler (MIT: see runtime/src/nis_LICENSE.txt), as the one-pass pixel shader of Project
// Gauntlet. Run by gpu_vulkan.c picture_pass (RC_UPSCALE=8..10). It sharpens while it scales.
layout(std140, set = 0, binding = 0) uniform U { vec4 k0, k1, k2; vec4 rt; } ub;   // nis.h nis_config; output size, 1 / that
layout(set = 0, binding = 1) uniform sampler2D tx;
layout(set = 0, binding = 2) uniform sampler2D lut;   // 4 x 64: scale taps 0-3, 4-5, sharpen taps 0-3, 4-5
layout(location = 0) out vec4 o_color;
#define kDetectRatio ub.k0.x
#define kDetectThres ub.k0.y
#define kMinContrastRatio ub.k0.z
#define kRatioNorm ub.k0.w
#define kSharpStartY ub.k1.x
#define kSharpScaleY ub.k1.y
#define kSharpStrengthMin ub.k1.z
#define kSharpStrengthScale ub.k1.w
#define kSharpLimitMin ub.k2.x
#define kSharpLimitScale ub.k2.y
#define kEps (1.0 / 255.0)
float getY(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
vec4 EdgeMap(float p[6][6], int i, int j) {
  float g_0 = abs(p[0 + i][0 + j] + p[0 + i][1 + j] + p[0 + i][2 + j] - p[2 + i][0 + j] - p[2 + i][1 + j] - p[2 + i][2 + j]);
  float g_45 = abs(p[1 + i][0 + j] + p[0 + i][0 + j] + p[0 + i][1 + j] - p[2 + i][1 + j] - p[2 + i][2 + j] - p[1 + i][2 + j]);
  float g_90 = abs(p[0 + i][0 + j] + p[1 + i][0 + j] + p[2 + i][0 + j] - p[0 + i][2 + j] - p[1 + i][2 + j] - p[2 + i][2 + j]);
  float g_135 = abs(p[1 + i][0 + j] + p[2 + i][0 + j] + p[2 + i][1 + j] - p[0 + i][1 + j] - p[0 + i][2 + j] - p[1 + i][2 + j]);
  float a_max = max(g_0, g_90), a_min = min(g_0, g_90), b_max = max(g_45, g_135), b_min = min(g_45, g_135);
  if (a_max + b_max == 0.0) return vec4(0);
  float e_a = min(a_max / (a_max + b_max), 1.0), e_b = 1.0 - e_a;
  bool c_a = (a_max > a_min * kDetectRatio) && (a_max > kDetectThres) && (a_max > b_min);
  bool c_b = (b_max > b_min * kDetectRatio) && (b_max > kDetectThres) && (b_max > a_min);
  bool c_ga = a_max == g_0, c_gb = b_max == g_45;
  float f_a = (c_a && c_b) ? e_a : 1.0, f_b = (c_a && c_b) ? e_b : 1.0;
  return vec4((c_a && c_ga) ? f_a : 0.0, (c_a && !c_ga) ? f_a : 0.0, (c_b && c_gb) ? f_b : 0.0, (c_b && !c_gb) ? f_b : 0.0);
}
void Coef(int t, int ph, out float c[6]) {
  vec4 a = texelFetch(lut, ivec2(t, ph), 0), b = texelFetch(lut, ivec2(t + 1, ph), 0);
  c[0] = a.x; c[1] = a.y; c[2] = a.z; c[3] = a.w; c[4] = b.x; c[5] = b.y;
}
float CalcLTI(float p0, float p1, float p2, float p3, float p4, float p5, int ph) {
  bool s = ph <= 32;
  float sel = s ? p0 : p3;
  float a_min = min(min(p1, p2), sel), a_max = max(max(p1, p2), sel);
  sel = s ? p2 : p5;
  float b_min = min(min(p3, p4), sel), b_max = max(max(p3, p4), sel);
  float a_cont = a_max - a_min, b_cont = b_max - b_min;
  float r = max(a_cont, b_cont) / (min(a_cont, b_cont) + kEps);
  return 1.0 - clamp((r - kMinContrastRatio) * kRatioNorm, 0.0, 1.0);
}
float EvalPoly6(float x[6], int ph) {
  float cS[6], cU[6]; Coef(0, ph, cS); Coef(2, ph, cU);
  float y = 0, u = 0;
  for (int i = 0; i < 6; ++i) { y += cS[i] * x[i]; u += cU[i] * x[i]; }
  float y_scale = 1.0 - clamp((y - kSharpStartY) * kSharpScaleY, 0.0, 1.0);
  u *= y_scale * kSharpStrengthScale + kSharpStrengthMin;
  float lim = (y_scale * kSharpLimitScale + kSharpLimitMin) * y;
  u = min(lim, max(-lim, u));
  u *= CalcLTI(x[0], x[1], x[2], x[3], x[4], x[5], ph);
  return y + u;
}
void main() {
  ivec2 WH = textureSize(tx, 0);
  vec2 q = gl_FragCoord.xy * ub.rt.zw * vec2(WH) - 0.5, fl = floor(q), fr = q - fl;
  ivec2 f0 = ivec2(fl), mx = WH - 1;
  float fx = fr.x, fy = fr.y; int fxi = min(int(fx * 64), 63), fyi = min(int(fy * 64), 63);
  float P[6][6]; vec3 c00 = vec3(0), c01 = vec3(0), c10 = vec3(0), c11 = vec3(0);
  for (int i = 0; i < 6; ++i) { for (int j = 0; j < 6; ++j) {
    vec3 c = texelFetch(tx, clamp(f0 + ivec2(j - 2, i - 2), ivec2(0), mx), 0).rgb;
    P[i][j] = getY(c);
    if (i == 2 && j == 2) c00 = c; if (i == 2 && j == 3) c01 = c; if (i == 3 && j == 2) c10 = c; if (i == 3 && j == 3) c11 = c;
  } }
  vec4 w = mix(mix(EdgeMap(P, 1, 1), EdgeMap(P, 1, 2), fx), mix(EdgeMap(P, 2, 1), EdgeMap(P, 2, 2), fx), fy);
  float cX[6], cY[6]; Coef(0, fxi, cX); Coef(0, fyi, cY);
  float h = 0;
  for (int j2 = 0; j2 < 6; ++j2) { float v = 0; for (int i2 = 0; i2 < 6; ++i2) v += P[i2][j2] * cY[i2]; h += v * cX[j2]; }
  float opY = h * (1.0 - w.x - w.y - w.z - w.w);
  float t6[6], t7[7];
  if (w.x > 0.0) {
    for (int a = 0; a < 6; ++a) t6[a] = mix(P[a][2], P[a][3], fx);
    opY += EvalPoly6(t6, fyi) * w.x;
  }
  if (w.y > 0.0) {
    for (int b = 0; b < 6; ++b) t6[b] = mix(P[2][b], P[3][b], fy);
    opY += EvalPoly6(t6, fxi) * w.y;
  }
  if (w.z > 0.0) {
    float pb = 0.5 + 0.5 * (fx - fy);
    t7[1] = mix(P[2][1], P[1][2], pb); t7[3] = mix(P[3][2], P[2][3], pb); t7[5] = mix(P[4][3], P[3][4], pb);
    pb -= 0.5; bool s = pb >= 0.0; float ab = abs(pb);
    t7[0] = mix(P[1][1], s ? P[0][2] : P[2][0], ab); t7[2] = mix(P[2][2], s ? P[1][3] : P[3][1], ab);
    t7[4] = mix(P[3][3], s ? P[2][4] : P[4][2], ab); t7[6] = mix(P[4][4], s ? P[3][5] : P[5][3], ab);
    float pp = fx + fy; int o = pp >= 1.0 ? 1 : 0; pp -= float(o);
    for (int d = 0; d < 6; ++d) t6[d] = o == 1 ? t7[d + 1] : t7[d];
    opY += EvalPoly6(t6, min(int(pp * 64), 63)) * w.z;
  }
  if (w.w > 0.0) {
    float pb = 0.5 * (fx + fy);
    t7[1] = mix(P[3][1], P[4][2], pb); t7[3] = mix(P[2][2], P[3][3], pb); t7[5] = mix(P[1][3], P[2][4], pb);
    pb -= 0.5; bool s = pb >= 0.0; float ab = abs(pb);
    t7[0] = mix(P[4][1], s ? P[5][2] : P[3][0], ab); t7[2] = mix(P[3][2], s ? P[4][3] : P[2][1], ab);
    t7[4] = mix(P[2][3], s ? P[3][4] : P[1][2], ab); t7[6] = mix(P[1][4], s ? P[2][5] : P[0][3], ab);
    float pp = 1.0 + (fx - fy); int o = pp >= 1.0 ? 1 : 0; pp -= float(o);
    for (int e = 0; e < 6; ++e) t6[e] = o == 1 ? t7[e + 1] : t7[e];
    opY += EvalPoly6(t6, min(int(pp * 64), 63)) * w.w;
  }
  vec3 op = mix(mix(c00, c01, fx), mix(c10, c11, fx), fy);
  o_color = vec4(clamp(op + (opY - getY(op)), 0.0, 1.0), 1.0);
}

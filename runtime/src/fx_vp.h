/* Where a vertex program puts its vertices, as a matrix (included by fx_rt.h). The game draws a few shiny walls and floors with
 * vertex programs; the rays need their place. The program is run on the CPU (run_program of nv2a.vert) for four points around
 * the first vertex: the position it gives is in pixels, divided by w, so x * w, y * w and w follow the vertex's place linearly. A
 * fifth point checks that: a program that bends its vertices gives no matrix. */
static uint32_t vpf(const uint32_t *ins, int w, int lo, int n) { return ins[w] >> lo & ((1u << n) - 1); }
static void vp_src(const uint32_t *ins, float r[13][4], const float *o0, const float in[16][4], int a0, uint32_t mux, uint32_t reg, uint32_t sw, uint32_t neg, float o[4]) {
    static const float zero[4] = {0, 0, 0, 0};
    const float *x = zero;
    if (mux == 1) x = reg == 12 ? o0 : reg < 12 ? r[reg] : zero;
    else if (mux == 2) x = in[vpf(ins, 1, 9, 4)];
    else if (mux == 3) { int c = (int)vpf(ins, 1, 13, 8) + (vpf(ins, 3, 1, 1) ? a0 : 0); if (c >= 0 && c < 192) x = g_vp_const[c]; }
    for (int i = 0; i < 4; i++) { o[i] = x[sw >> (6 - 2 * i) & 3]; if (neg) o[i] = -o[i]; }
}
static void vp_mask(float *d, const float *v, uint32_t m) { for (int i = 0; i < 4; i++) if (m >> (3 - i) & 1) d[i] = v[i]; }
/* the output position (x, y in guest pixels, w); 0: the program uses something not known here */
static int vp_place(uint32_t start, const float in[16][4], double out[3]) {
    float r[13][4] = {{0}}, o0[4] = {0, 0, 0, 1};
    int a0 = 0;
    for (uint32_t pc = start; pc < 136; pc++) {
        const uint32_t *ins = g_vp_prog[pc];
        uint32_t ilu = vpf(ins, 1, 25, 3), mac = vpf(ins, 1, 21, 4);
        float a[4], b[4], c[4], m[4] = {0}, l[4] = {0};
        vp_src(ins, r, o0, in, a0, vpf(ins, 2, 26, 2), vpf(ins, 2, 28, 4), vpf(ins, 1, 0, 8), vpf(ins, 1, 8, 1), a);
        vp_src(ins, r, o0, in, a0, vpf(ins, 2, 11, 2), vpf(ins, 2, 13, 4), vpf(ins, 2, 17, 8), vpf(ins, 2, 25, 1), b);
        vp_src(ins, r, o0, in, a0, vpf(ins, 3, 28, 2), vpf(ins, 2, 0, 2) << 2 | vpf(ins, 3, 30, 2), vpf(ins, 2, 2, 8), vpf(ins, 2, 10, 1), c);
        float d3 = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        for (int i = 0; i < 4; i++) switch (mac) {
            case 1: m[i] = a[i]; break;
            case 2: m[i] = a[i] * b[i]; break;
            case 3: m[i] = a[i] + c[i]; break;
            case 4: m[i] = a[i] * b[i] + c[i]; break;
            case 5: m[i] = d3; break;
            case 6: m[i] = d3 + b[3]; break;
            case 7: m[i] = d3 + a[3] * b[3]; break;
            case 8: m[i] = i == 0 ? 1 : i == 1 ? a[1] * b[1] : i == 2 ? a[2] : b[3]; break;
            case 9: m[i] = a[i] < b[i] ? a[i] : b[i]; break;
            case 10: m[i] = a[i] > b[i] ? a[i] : b[i]; break;
            case 11: m[i] = a[i] < b[i]; break;
            case 12: m[i] = a[i] >= b[i]; break;
            default: break;
        }
        if (mac == 13) a0 = (int)floorf(a[0] + 0.001f);
        float s = c[0];
        switch (ilu) {
        case 1: memcpy(l, c, 16); break;
        case 2: case 3: l[0] = l[1] = l[2] = l[3] = s == 0 ? 3.4e38f : 1 / s; break;
        case 4: l[0] = l[1] = l[2] = l[3] = 1 / sqrtf(fabsf(s) > 1e-38f ? fabsf(s) : 1e-38f); break;
        case 5: case 6: { float x = ilu == 5 ? exp2f(s) : log2f(fabsf(s) > 1e-38f ? fabsf(s) : 1e-38f); l[2] = x; l[3] = 1; l[0] = floorf(x); l[1] = x - l[0]; break; }   /* not for positions */
        case 7: l[0] = l[3] = 1; l[1] = c[0] > 0 ? c[0] : 0; break;
        default: break;
        }
        uint32_t outr = vpf(ins, 3, 20, 4);
        if (mac && mac != 13) { uint32_t k = vpf(ins, 3, 24, 4); if (outr == 12) vp_mask(o0, m, k); else if (outr < 12) vp_mask(r[outr], m, k); }
        if (ilu) { uint32_t k = vpf(ins, 3, 16, 4), lr = mac ? 1 : outr; if (lr == 12) vp_mask(o0, l, k); else if (lr < 12) vp_mask(r[lr], l, k); }
        uint32_t om = vpf(ins, 3, 12, 4);
        if (om && vpf(ins, 3, 11, 1) && !(vpf(ins, 3, 3, 8) & 15)) vp_mask(o0, vpf(ins, 3, 2, 1) ? l : m, om);
        if (ins[3] & 1) break;
    }
    double w = o0[3];
    if (!(fabs(w) > 1e-6 && fabs(w) < 1e12)) return 0;
    out[0] = (double)o0[0] * w; out[1] = (double)o0[1] * w; out[2] = w;
    return fabs(out[0]) < 1e15 && fabs(out[1]) < 1e15;
}
static int vp_rows(const float (*v)[4], uint32_t start, double m[3][4]) {
    float in[16][4];
    for (int a = 0; a < 16; a++) memcpy(in[a], VA(v, 0, a), 16);
    const float p0[3] = {in[0][0], in[0][1], in[0][2]};
    static const float at[5][3] = {{0, 0, 0}, {128, 0, 0}, {0, 128, 0}, {0, 0, 128}, {96, -64, 80}};
    double o[5][3];
    for (int i = 0; i < 5; i++) {
        for (int j = 0; j < 3; j++) in[0][j] = p0[j] + at[i][j];
        if (!vp_place(start, in, o[i])) return 0;
    }
    for (int k = 0; k < 3; k++) {
        double want = o[0][k];
        m[k][3] = o[0][k];
        for (int j = 0; j < 3; j++) { m[k][j] = (o[j + 1][k] - o[0][k]) / 128; m[k][3] -= m[k][j] * p0[j]; want += m[k][j] * at[4][j]; }
        if (fabs(want - o[4][k]) > 0.002 * (fabs(want) + fabs(o[0][k])) + 0.05) return 0;
    }
    return m[2][0] * m[2][0] + m[2][1] * m[2][1] + m[2][2] * m[2][2] > 1e-12;
}

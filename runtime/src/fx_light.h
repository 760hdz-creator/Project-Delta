/* Enhanced lighting (RC_FX=1) and fog (RC_FOG=1 light, 2 strong): what the frame's draws say about its lights and camera.
 * Included by gpu_vulkan.c.
 *
 * The level's own lights are baked into it, so only what moves can add light: the glowing sprites (blaster bolts, sparks,
 * explosions, fire), which the game draws as quads blended additively, without depth write. Each quad is an emitter; near
 * ones are merged, and the result is kept steady in time. Positions are in view space as the depth buffer gives them back
 * (x right, y down, z into the screen). */
#define FXL_MAX 24
#define FXL_RAW 96
#define FXL_BIG 600   /* energy of a light that fills a room: a white quad 25 units wide */
typedef struct { float p[3], e, c[3], size; } FxLight;   /* e: energy; c: colour, its largest channel 1 */
static FxLight fxl[FXL_RAW], fxl_prev[FXL_MAX];
static int fxl_n, fxl_np;
typedef struct { float d[3]; double n; } FxUp;
static FxUp fxl_up[12];
static int fxl_nup;

/* mean colour of the texture in stage 0, black counted in, and in m[3] how bright its brightest parts are; a look every 64 frames is enough (animated ones are all alike) */
static void tex_mean(float m[4]) {
    static struct { uint32_t addr, fmt, frame; float m[4]; } c[256];
    uint32_t fmtw = KREG(K_TEX_FORMAT(0)), addr = (nv2a_dma_base(KREG((fmtw & 3) == 2 ? K_DMA_B : K_DMA_A)) + KREG(K_TEX_OFFSET(0))) & 0x03FFFFFF;
    int slot = (int)(((addr >> 7) * 0x9E3779B1u ^ fmtw * 0x85EBCA77u) >> 24);
    m[0] = m[1] = m[2] = 0.3f; m[3] = 1;
    if (!(KREG(K_TEX_CONTROL0(0)) >> 30 & 1)) { m[0] = m[1] = m[2] = 1; return; }
    if (c[slot].addr == addr && c[slot].fmt == fmtw && frame_no - c[slot].frame < 64) { memcpy(m, c[slot].m, 16); return; }
    TexFmt f = tex_format((fmtw >> 8) & 0xFF);
    uint32_t w = 1u << ((fmtw >> 20) & 15), h = 1u << ((fmtw >> 24) & 15), n = 0, hist[32] = {0};
    double s[3] = {0};
    if (is_dxt(f.kind)) {
        uint32_t bs = f.kind == TF_DXT1 ? 8 : 16, blocks = (w + 3) / 4 * ((h + 3) / 4), step = blocks / 256 + 1;
        for (uint32_t i = 0; i < blocks && addr + (i + 1) * bs <= RAM_SIZE; i += step) {
            uint32_t px[16];
            dxt_block(f.kind, g_mem + addr + i * bs, px);
            for (int k = 0; k < 16; k++, n++) {
                float a = f.kind == TF_DXT1 ? 1 : (float)(px[k] >> 24) / 255;
                float t = 0;
                for (int j = 0; j < 3; j++) { float q = (float)(px[k] >> (8 * j) & 255) / 255 * a; s[j] += q; if (q > t) t = q; }
                hist[(int)(t * 31)]++;
            }
        }
    } else if ((f.kind == TF_8888 || f.kind == TF_X888) && f.swizzled) {   /* A8R8G8B8 */
        uint32_t all = w * h, step = all / 1024 + 1;
        for (uint32_t i = 0; i < all && addr + i * 4 + 4 <= RAM_SIZE; i += step, n++) {
            const uint8_t *q = g_mem + addr + i * 4;
            float a = f.kind == TF_8888 ? q[3] / 255.f : 1;
            s[0] += q[2] / 255.f * a; s[1] += q[1] / 255.f * a; s[2] += q[0] / 255.f * a;
            uint8_t t = q[0] > q[1] ? q[0] : q[1];
            hist[(int)((t > q[2] ? t : q[2]) / 255.f * a * 31)]++;
        }
    }
    if (n) {
        uint32_t k = 31, sum = hist[31];
        while (k && sum * 50 < n) sum += hist[--k];   /* the brightest 2 % */
        for (int j = 0; j < 3; j++) m[j] = (float)(s[j] / n);
        m[3] = (float)k / 31;
    }
    c[slot].addr = addr; c[slot].fmt = fmtw; c[slot].frame = frame_no;
    memcpy(c[slot].m, m, 16);
}

/* One perspective draw of the world. r: composite rows; cx, cy: the centre without the viewport offset; fx, fy: focal
 * lengths; len: length of row w. */
static void fxl_draw(const float (*v)[4], uint32_t nv, uint32_t ni, double r[4][4], double cx, double cy, double fx, double fy) {
    if (KREG(K_DEPTH_MASK) & 1) {
        /* which way is up: the z axis of most objects, all of the level's. Counted by vertices. */
        double a[3] = {(r[0][2] - cx * r[3][2]) / fx, (r[1][2] - cy * r[3][2]) / fy, r[3][2]}, l = sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        if (l < 1e-9) return;
        for (int i = 0; i < 3; i++) a[i] /= l;
        int k = 0;
        while (k < fxl_nup && fxl_up[k].d[0] * a[0] + fxl_up[k].d[1] * a[1] + fxl_up[k].d[2] * a[2] < 0.9995) k++;
        if (k == 12) return;
        if (k == fxl_nup) { fxl_nup++; fxl_up[k].n = 0; for (int i = 0; i < 3; i++) fxl_up[k].d[i] = (float)a[i]; }
        fxl_up[k].n += nv;
        return;
    }
    uint32_t sf = KREG(K_BLEND_SFACTOR) & 0xFFFF, df = KREG(K_BLEND_DFACTOR) & 0xFFFF;
    if (!(KREG(K_BLEND_EN) & 1) || (df != 1 && df != 0x301) || sf == 0 || nv % 4 || ni != nv / 4 * 6 || nv > 4096) return;
    float tm[4];
    tex_mean(tm);
    /* blend one / one is a glow; one / one minus colour is also what dust and smoke use: only if the texture has hot parts */
    int hot = df == 1 || tm[3] > 0.65f;
    for (uint32_t q = 0; q < nv; q += 4) {
        double P[4][3], mid[3] = {0};
        float col[4] = {0};
        for (int k = 0; k < 4; k++) {
            const float *a = VA(v, q + k, 0), *c = VA(v, q + k, 3);
            double w = r[3][0] * a[0] + r[3][1] * a[1] + r[3][2] * a[2] + r[3][3];
            P[k][0] = (r[0][0] * a[0] + r[0][1] * a[1] + r[0][2] * a[2] + r[0][3] - cx * w) / fx;
            P[k][1] = (r[1][0] * a[0] + r[1][1] * a[1] + r[1][2] * a[2] + r[1][3] - cy * w) / fy;
            P[k][2] = w;
            for (int j = 0; j < 3; j++) mid[j] += P[k][j] / 4;
            for (int j = 0; j < 4; j++) col[j] += c[j] / 4;
        }
        if (mid[2] < 1 || mid[2] > 6000) continue;
        double s1 = 0, s2 = 0;   /* edges from corner 0 to 1 and from 1 to 2 */
        for (int j = 0; j < 3; j++) { s1 += (P[1][j] - P[0][j]) * (P[1][j] - P[0][j]); s2 += (P[2][j] - P[1][j]) * (P[2][j] - P[1][j]); }
        float area = (float)sqrt(s1 * s2), top = 0, c[3];
        if (area < 1 || s1 > 400 * 400 || s2 > 1500 * 1500) continue;   /* a speck; a sheet of dust or a screen-wide glow */
        for (int j = 0; j < 3; j++) { c[j] = col[j] * tm[j] * (sf == 0x302 ? col[3] : 1); if (c[j] > top) top = c[j]; }
        float e = area * top;
        if (fx_debug() == 7 && frame_no % 30 == 0 && q < 8)
            LOG("[fxl] f%u tex %08X %02X quad %u/%u at %.0f %.0f %.0f edge %.0f %.0f colour %.2f %.2f %.2f %.2f tex %.2f %.2f %.2f peak %.2f blend %X/%X\n", frame_no,
                KREG(K_TEX_OFFSET(0)), KREG(K_TEX_FORMAT(0)) >> 8 & 0xFF, q / 4, nv / 4, mid[0], mid[1], mid[2], sqrt(s1), sqrt(s2), col[0], col[1], col[2], col[3], tm[0], tm[1],
                tm[2], tm[3], sf, df);
        if (e < 4 || !hot) continue;
        int k = 0, dim = -1;
        for (; k < fxl_n; k++) {   /* join one close by */
            float dx = fxl[k].p[0] - (float)mid[0], dy = fxl[k].p[1] - (float)mid[1], dz = fxl[k].p[2] - (float)mid[2], rr = 60 + 0.03f * (float)mid[2];
            if (dx * dx + dy * dy + dz * dz < rr * rr) break;
            if (dim < 0 || fxl[k].e < fxl[dim].e) dim = k;
        }
        if (k == fxl_n) {
            if (fxl_n == FXL_RAW) { if (fxl[dim].e >= e) continue; k = dim; } else fxl_n++;
            memset(&fxl[k], 0, sizeof fxl[k]);
        }
        FxLight *L = &fxl[k];
        float t = e / (L->e + e);
        for (int j = 0; j < 3; j++) { L->p[j] += ((float)mid[j] - L->p[j]) * t; L->c[j] += (c[j] / top - L->c[j]) * t; }
        L->e += e;
    }
}

static int fxl_cmp(const void *a, const void *b) { float x = ((const FxLight *)a)->e, y = ((const FxLight *)b)->e; return x < y ? 1 : x > y ? -1 : 0; }

/* The frame's lights, strongest first, steadied: each takes part of the step from its light of the last frame, a new one
 * comes up in a few frames, a gone one fades (a flame's or a dust cloud's sprites regroup all the time). Bolts and sparks
 * (little energy) are quick, big clouds and holograms slow: those light the whole picture, which pulsed. cut: the camera
 * jumped, nothing is smoothed; -1: not known, then it did when most have no partner. Returns how many of lp / lc are filled. */
static int fxl_finish(float lp[][4], float lc[][4], int cut) {
    int used[FXL_MAX] = {0}, hits = 0, n0 = fxl_n, match[FXL_RAW];
    for (int i = 0; i < n0; i++) {
        float best = 90 * 90;
        match[i] = -1;
        for (int j = 0; j < fxl_np; j++) {
            float dx = fxl_prev[j].p[0] - fxl[i].p[0], dy = fxl_prev[j].p[1] - fxl[i].p[1], dz = fxl_prev[j].p[2] - fxl[i].p[2], d = dx * dx + dy * dy + dz * dz;
            if (!used[j] && d < best) { best = d; match[i] = j; }
        }
        if (match[i] >= 0) { used[match[i]] = 1; hits++; }
    }
    int small = n0 < fxl_np ? n0 : fxl_np;
    if (cut < 0) cut = n0 + fxl_np >= 6 && hits * 2 < small;
    if (!cut) {
        for (int i = 0; i < n0; i++) {
            if (match[i] < 0) { fxl[i].e *= fxl[i].e > FXL_BIG ? 0.1f : 0.5f; continue; }
            const FxLight *o = &fxl_prev[match[i]];
            fxl[i].e = o->e + (fxl[i].e - o->e) * (fxl[i].e > FXL_BIG ? 0.12f : 0.4f);
            for (int j = 0; j < 3; j++) fxl[i].c[j] = o->c[j] + (fxl[i].c[j] - o->c[j]) * 0.4f;
        }
        for (int j = 0; j < fxl_np && fxl_n < FXL_RAW; j++)
            if (!used[j] && fxl_prev[j].e > 20) { fxl[fxl_n] = fxl_prev[j]; fxl[fxl_n++].e *= fxl_prev[j].e > FXL_BIG ? 0.9f : 0.7f; }
    }
    qsort(fxl, (size_t)fxl_n, sizeof *fxl, fxl_cmp);
    int n = fxl_n < FXL_MAX ? fxl_n : FXL_MAX;
    for (int i = 0; i < n; i++) {
        float s = sqrtf(fxl[i].e), rad = 150 + 20 * s, k = 0.07f * s;   /* s: edge of a white quad as bright */
        if (rad > 1800) rad = 1800;
        if (k > 1.6f) k = 1.6f;
        for (int j = 0; j < 3; j++) { lp[i][j] = fxl[i].p[j]; lc[i][j] = fxl[i].c[j] * k; }
        lp[i][3] = rad;
    }
    memcpy(fxl_prev, fxl, (size_t)n * sizeof *fxl);
    fxl_np = n;
    return n;
}

/* up: the direction most of the frame's vertices agree on (kept from the last frame when there is none) */
static void fxl_upward(float up[3]) {
    static float last[3] = {0, -1, 0};
    int b = -1;
    for (int i = 0; i < fxl_nup; i++) if (b < 0 || fxl_up[i].n > fxl_up[b].n) b = i;
    if (b >= 0) memcpy(last, fxl_up[b].d, 12);
    memcpy(up, last, 12);
}
static void fxl_reset(void) { fxl_n = fxl_nup = 0; }

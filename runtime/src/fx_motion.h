/* Motion vectors of the 3D scene: where what a pixel shows was in the last frame. For motion blur, FSR 3, DLSS and frame
 * generation. Included by gpu_vulkan.c.
 *
 * The game gives every draw its matrix, so a draw that is there again in the next frame (same texture, size and indices)
 * tells how it moved. Most draws of a level stand still: the move most of them agree on is the camera's, and it gives every
 * pixel its vector from its depth. Draws that moved otherwise (characters, whose vertices the game moves itself, doors, the
 * weapon in your hands) are drawn once more with the vertices of both frames: the ring buffers of the last frame are still
 * there, with FRAMES = 2. */
#define MO_MAX 4096
#define MO_SAMPLES 8
typedef struct {
    uint64_t key;
    double m[4][4];               /* object to screen: x, y in guest pixels, depth 0 to 1, w */
    float v[MO_SAMPLES][3];
    VkDeviceSize voff, ioff;
    uint32_t nv, ni; int stride, slot, next, used, count;
    int hand;                     /* drawn after the depth was cleared inside the scene: the weapon */
} MoDraw;
typedef struct { MoDraw d[MO_MAX]; int n, head[1024]; uint32_t frame; int fi; } MoFrame;
static MoFrame mo_f[2];
static int mo_cur, mo_ready, mo_failed, mo_ok, mo_reset;   /* ok: mo_img holds this frame's vectors; reset: a cut, they mean nothing */
static double mo_c2p[4][4];       /* this frame's screen (x, y, depth, 1) * w to the last one's */
static Img mo_img, mo_hist; static int mo_wh[2], mo_hwh[2];
static VkPipelineLayout mo_pl; static VkDescriptorSetLayout mo_dsl; static VkPipeline mo_cam, mo_obj, mo_blur;
typedef struct { float now[4][4], prev[4][4], size[4], jit[4]; int32_t vtx[4]; } MoUBO;

static void mo_begin(void) {      /* first draw of a frame's scene */
    MoFrame *c = &mo_f[mo_cur];
    if (c->frame == frame_no && c->n >= 0 && mo_ready) return;
    mo_ready = 1;
    mo_cur ^= 1;
    c = &mo_f[mo_cur];
    c->n = 0; c->frame = frame_no; c->fi = fi;
    memset(c->head, 0xFF, sizeof c->head);
}

/* a draw of the scene that writes depth, just before it is recorded */
static void mo_note(const float (*v)[4], uint32_t nv, const uint32_t *idx, uint32_t ni, VkDeviceSize voff, VkDeviceSize ioff) {
    int slot = g_vl.slot[0];
    if (slot == 255) return;
    mo_begin();
    MoFrame *c = &mo_f[mo_cur];
    if (c->n == MO_MAX) return;
    MoDraw *d = &c->d[c->n];
    const double zmax = ((KREG(K_SURF_FORMAT) >> 4) & 0xF) == 1 ? 65535.0 : 16777215.0;
    for (int i = 0; i < 16; i++) d->m[i / 4][i % 4] = kf(K_COMPOSITE + i * 4);
    if (d->m[3][0] * d->m[3][0] + d->m[3][1] * d->m[3][1] + d->m[3][2] * d->m[3][2] < 1e-12) return;   /* flat */
    for (int j = 0; j < 4; j++) {
        d->m[0][j] += kf(K_VIEWPORT_OFFSET) * d->m[3][j];
        d->m[1][j] += kf(K_VIEWPORT_OFFSET + 4) * d->m[3][j];
        d->m[2][j] /= zmax;
    }
    uint32_t h[4] = {nv, ni, KREG(K_TEX_OFFSET(0)), (uint32_t)g_vl.stride << 8 | (uint32_t)slot};
    d->key = XXH3_64bits_withSeed(idx, (ni < 256 ? ni : 256) * 4, XXH3_64bits(h, sizeof h));
    for (int i = 0; i < MO_SAMPLES; i++) memcpy(d->v[i], VA(v, (uint32_t)((uint64_t)i * nv / MO_SAMPLES), 0), 12);
    d->voff = voff; d->ioff = ioff; d->nv = nv; d->ni = ni; d->stride = g_vl.stride; d->slot = slot;
    d->used = 0; d->count = 1; d->hand = fx_kz_on;
    int b = (int)(d->key & 1023);
    for (int i = c->head[b]; i >= 0; i = c->d[i].next) if (c->d[i].key == d->key) { d->count = ++c->d[i].count; break; }
    d->next = c->head[b]; c->head[b] = c->n++;
}

static void mo_mul(const double a[4][4], const double b[4][4], double o[4][4]) {
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) o[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + a[i][3] * b[3][j];
}
static int mo_inv(const double m[4][4], double o[4][4]) {
    double a[4][8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { a[i][j] = m[i][j]; a[i][j + 4] = i == j; }
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-300) return 0;
        if (p != c) for (int j = 0; j < 8; j++) { double t = a[p][j]; a[p][j] = a[c][j]; a[c][j] = t; }
        double k = 1 / a[c][c];
        for (int j = 0; j < 8; j++) a[c][j] *= k;
        for (int r = 0; r < 4; r++) if (r != c) { double t = a[r][c]; if (t != 0) for (int j = 0; j < 8; j++) a[r][j] -= t * a[c][j]; }
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) o[i][j] = a[i][j + 4];
    return 1;
}
static void mo_at(const double m[4][4], const double v[4], double o[4]) { for (int i = 0; i < 4; i++) o[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2] + m[i][3] * v[3]; }
static void mo_place(const MoDraw *d, int i, double o[4]) { double v[4] = {d->v[i][0], d->v[i][1], d->v[i][2], 1}; mo_at(d->m, v, o); }

/* how far apart two such matrices put some points of the screen, in guest pixels */
static double mo_apart(const double a[4][4], const double b[4][4], double wg, double hg) {
    static const double t[5][3] = {{0.5, 0.5, 400}, {0.1, 0.2, 150}, {0.9, 0.8, 150}, {0.15, 0.85, 3000}, {0.85, 0.1, 3000}};
    double worst = 0;
    for (int i = 0; i < 5; i++) {
        double w = t[i][2], q[4] = {t[i][0] * wg * w, t[i][1] * hg * w, 1.00015259 * w - 10.0015, w}, x[4], y[4];
        mo_at(a, q, x); mo_at(b, q, y);
        if (x[3] < 1 || y[3] < 1) return 1e9;
        double e = fabs(x[0] / x[3] - y[0] / y[3]) + fabs(x[1] / x[3] - y[1] / y[3]);
        if (e > worst) worst = e;
    }
    return worst;
}

/* finds each draw's twin and the camera's move. moved: the draws that need drawing again, returns their number */
typedef struct { const MoDraw *now, *prev; } MoPair;
static int mo_match(double wg, double hg, MoPair *moved, int max) {
    MoFrame *c = &mo_f[mo_cur], *p = &mo_f[mo_cur ^ 1];
    mo_reset = 1;
    static int mlog = -1;
    if (mlog < 0) mlog = getenv("RC_MOLOG") != NULL;   /* why a frame starts again (debug) */
    if (mlog && (frame_no % 50 == 0)) LOG("[motion] f%u ready %d frames %u %u slot %d %d draws %d %d\n", frame_no, mo_ready, c->frame, p->frame, c->fi, p->fi, c->n, p->n);
    if (!mo_ready || c->frame != frame_no || p->frame != frame_no - 1 || p->fi == c->fi || !c->n || !p->n) return 0;
    static int twin[MO_MAX];
    typedef struct { double m[4][4]; double verts; } Vote;
    static Vote votes[64];
    int nvotes = 0; double all = 0;
    for (int i = 0; i < p->n; i++) p->d[i].used = 0;
    for (int i = 0; i < c->n; i++) {
        MoDraw *d = &c->d[i];
        twin[i] = -1;
        int k = -1, n = 0;
        for (int j = p->head[d->key & 1023]; j >= 0; j = p->d[j].next) if (p->d[j].key == d->key) { k = j; n++; }
        int mine = 0;
        for (int j = c->head[d->key & 1023]; j >= 0; j = c->d[j].next) mine += c->d[j].key == d->key;
        if (!d->hand) all += d->nv;
        if (n == 1 && mine == 1) { twin[i] = k; p->d[k].used = 1; }
        else if (n != mine) continue;
        else {   /* several alike (an object drawn in passes, copies of one): for the vote, in the order they were drawn */
            int rank = 0;
            for (int j = c->head[d->key & 1023]; j != i; j = c->d[j].next) rank += c->d[j].key == d->key;
            for (int j = p->head[d->key & 1023]; j >= 0; j = p->d[j].next) if (p->d[j].key == d->key && rank-- == 0) { k = j; break; }
        }
        if (d->hand) continue;   /* it moves with the camera: it would say that nothing moved */
        double inv[4][4], m[4][4];
        if (memcmp(d->v, p->d[k].v, sizeof d->v) || !mo_inv(d->m, inv)) continue;   /* its vertices moved: no witness */
        mo_mul(p->d[k].m, inv, m);
        int b = 0;
        while (b < nvotes && mo_apart(votes[b].m, m, wg, hg) > 0.5) b++;
        if (b == 64) continue;
        if (b == nvotes) { memcpy(votes[b].m, m, sizeof m); votes[b].verts = 0; nvotes++; }
        votes[b].verts += d->nv;
    }
    int best = -1;
    for (int b = 0; b < nvotes; b++) if (best < 0 || votes[b].verts > votes[best].verts) best = b;
    if (best < 0 || votes[best].verts < all * 0.08) {
        if (mlog) { int tw = 0; for (int i = 0; i < c->n; i++) tw += twin[i] >= 0; LOG("[motion] f%u no camera: %d draws (%d before), %d twins, %d votes, best %.0f of %.0f vertices\n", frame_no, c->n, p->n, tw, nvotes, best < 0 ? 0 : votes[best].verts, all); }
        return 0;
    }
    memcpy(mo_c2p, votes[best].m, sizeof mo_c2p);
    {   /* a cut: the middle of the picture was somewhere else entirely */
        double w = 600, q[4] = {wg / 2 * w, hg / 2 * w, 1.00015259 * w - 10.0015, w}, o[4];
        mo_at(mo_c2p, q, o);
        if (o[3] < 1 || fabs(o[0] / o[3] - wg / 2) > wg * 0.45 || fabs(o[1] / o[3] - hg / 2) > hg * 0.45) {
            if (mlog) LOG("[motion] f%u cut: the middle came from %.0f %.0f (w %.0f)\n", frame_no, o[0] / o[3], o[1] / o[3], o[3]);
            return 0;
        }
    }
    mo_reset = 0;
    int nm = 0;
    for (int i = 0; i < c->n; i++) {
        MoDraw *d = &c->d[i];
        double a[4], g[4], e[4];
        if (twin[i] < 0) {   /* several alike: the one nearest to where the camera's move puts this one */
            double gap = 120;
            mo_place(d, 0, a); mo_at(mo_c2p, a, g);
            if (g[3] < 1) continue;
            for (int j = p->head[d->key & 1023]; j >= 0; j = p->d[j].next) {
                if (p->d[j].key != d->key || p->d[j].used) continue;
                mo_place(&p->d[j], 0, e);
                if (e[3] < 1) continue;
                double s = fabs(e[0] / e[3] - g[0] / g[3]) + fabs(e[1] / e[3] - g[1] / g[3]);
                if (s < gap) { gap = s; twin[i] = j; }
            }
            if (twin[i] < 0) continue;
            p->d[twin[i]].used = 1;
        }
        const MoDraw *o = &p->d[twin[i]];
        double worst = 0;
        for (int s = 0; s < MO_SAMPLES; s++) {
            mo_place(d, s, a); mo_at(mo_c2p, a, g); mo_place(o, s, e);
            if (a[3] < 5 || g[3] < 5 || e[3] < 5) continue;
            double x = fabs(e[0] / e[3] - g[0] / g[3]) + fabs(e[1] / e[3] - g[1] / g[3]);
            if (x > worst) worst = x;
        }
        mo_place(d, 0, a); mo_place(o, 0, e);
        int sane = worst < 400 || (a[3] >= 5 && e[3] >= 5 && fabs(a[0] / a[3] - e[0] / e[3]) + fabs(a[1] / a[3] - e[1] / e[3]) < 250);
        if (worst > 0.05 && sane && nm < max) { moved[nm].now = d; moved[nm++].prev = o; }
    }
    return nm;
}

static VkPipeline mo_pipeline(int mode) {
    VkShaderModule vs = 0, fs = 0;
    VkPipeline p = 0;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    if (mode) { smi.codeSize = sizeof spv_motion_vert; smi.pCode = spv_motion_vert; } else { smi.codeSize = sizeof spv_motioncam_vert; smi.pCode = spv_motioncam_vert; }
    vkCreateShaderModule(dev, &smi, 0, &vs);
    smi.codeSize = sizeof spv_motion_frag; smi.pCode = spv_motion_frag;
    vkCreateShaderModule(dev, &smi, 0, &fs);
    VkSpecializationMapEntry me = {0, 0, 4};
    VkSpecializationInfo si = {1, &me, 4, &mode};
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", &si}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, 0, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, 0, 0, 1, 0, 1, 0};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f; rs.cullMode = VK_CULL_MODE_NONE;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {0};
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, 0, 0, 2, dyn};
    VkFormat fmt = VK_FORMAT_R16G16_SFLOAT;
    VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pr.colorAttachmentCount = 1; pr.pColorAttachmentFormats = &fmt;
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr};
    ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds; ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy; ci.layout = mo_pl;
    if (!vs || !fs || vkCreateGraphicsPipelines(dev, 0, 1, &ci, 0, &p) != VK_SUCCESS) p = 0;
    if (vs) vkDestroyShaderModule(dev, vs, 0);
    if (fs) vkDestroyShaderModule(dev, fs, 0);
    return p;
}
static int mo_init(void) {
    VkDescriptorSetLayoutBinding b[4] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, 0},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, 0},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0}};
    VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, 0, 0, 4, b};
    VKC(vkCreateDescriptorSetLayout(dev, &dli, 0, &mo_dsl));
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &mo_dsl};
    VKC(vkCreatePipelineLayout(dev, &pli, 0, &mo_pl));
    mo_cam = mo_pipeline(0); mo_obj = mo_pipeline(1);
    mo_blur = fx_pipeline(VK_FORMAT_R8G8B8A8_UNORM, spv_blur_frag, sizeof spv_blur_frag);
    return mo_cam && mo_obj && mo_blur;
}

/* This frame's vectors into mo_img (w x h host pixels, px: host pixels per guest pixel). depth: of the finished scene.
 * zA, zB: depth = zA + zB / view distance. Outside a rendering. */
static int mo_run(VkCommandBuffer cb, VkDescriptorImageInfo depth, int w, int h, float px, float zA, float zB) {
    static MoPair moved[MO_MAX];
    static uint32_t st_n, st_moved, st_reset, st_draws;
    Frame *f = &frames[fi];
    mo_ok = 0;
    if (mo_failed) return 0;
    if (!mo_pl && !mo_init()) { mo_failed = 1; LOG("[motion] pipelines failed: off\n"); return 0; }
    int nm = mo_match(w / px, h / px, moved, MO_MAX);
    st_n++; st_moved += (uint32_t)nm; st_reset += (uint32_t)mo_reset; st_draws += (uint32_t)(mo_ready ? mo_f[mo_cur].n : 0);
    if (fx_debug() && st_n == 300) {
        LOG("[motion] f%u: 300 scenes, %u draws, %u moved, %u without a last frame\n", frame_no, st_draws / 300, st_moved / 300, st_reset);
        st_n = st_moved = st_reset = st_draws = 0;
    }
    if (!mo_img.img || mo_wh[0] != w || mo_wh[1] != h) {
        img_destroy_later(&mo_img);
        mo_wh[0] = mo_wh[1] = 0;
        if (!img_create(&mo_img, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
        mo_wh[0] = w; mo_wh[1] = h;
    }
    const VkDeviceSize al = pprops.limits.minUniformBufferOffsetAlignment;
    VkDeviceSize o;
    MoUBO u, *q = ring_alloc(&f->ubo, sizeof u, al, &o);
    if (!q) return 0;
    memset(&u, 0, sizeof u);
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) u.now[i][j] = mo_reset ? i == j : (float)mo_c2p[i][j];
    u.size[0] = (float)w / px; u.size[1] = (float)h / px; u.size[2] = px;
    u.jit[0] = mo_jx; u.jit[1] = mo_jy; u.jit[2] = zA; u.jit[3] = zB;
    memcpy(q, &u, sizeof u);
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, f->dpool, 1, &mo_dsl};
    if (vkAllocateDescriptorSets(dev, &dai, &set) != VK_SUCCESS) return 0;
    const Frame *pf = &frames[mo_f[mo_cur ^ 1].fi];
    VkDescriptorBufferInfo bi[3] = {{f->ubo.buf, 0, sizeof u}, {f->vtx.buf, 0, 0}, {pf->vtx.buf, 0, 0}};
    /* one set for all: the range covers the largest draw (the rings have VTX_PAD bytes of slack) */
    VkDeviceSize range = VTX_PAD;
    bi[1].range = bi[2].range = range;
    VkWriteDescriptorSet wr[4];
    memset(wr, 0, sizeof wr);
    for (int i = 0; i < 4; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = set; wr[i].dstBinding = (uint32_t)i; wr[i].descriptorCount = 1;
        wr[i].descriptorType = !i ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : i < 3 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        if (i < 3) wr[i].pBufferInfo = &bi[i]; else wr[i].pImageInfo = &depth;
    }
    vkUpdateDescriptorSets(dev, 4, wr, 0, 0);
    barrier(cb, &mo_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = mo_img.view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = (VkRect2D){{0, 0}, {(uint32_t)w, (uint32_t)h}};
    ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
    uint32_t dof[3] = {(uint32_t)o, 0, 0};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, mo_cam);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, mo_pl, 0, 1, &set, 3, dof);
    vkCmdDraw(cb, 3, 1, 0, 0);
    if (nm) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, mo_obj);
        vkCmdBindIndexBuffer(cb, f->idx.buf, 0, VK_INDEX_TYPE_UINT32);
        for (int i = 0; i < nm; i++) {
            const MoDraw *a = moved[i].now, *b = moved[i].prev;
            if ((16 + (VkDeviceSize)a->nv * a->stride) * 16 > range) continue;
            if (!(q = ring_alloc(&f->ubo, sizeof u, al, &o))) break;
            for (int r = 0; r < 4; r++) for (int j = 0; j < 4; j++) { u.now[r][j] = (float)a->m[r][j]; u.prev[r][j] = (float)b->m[r][j]; }
            u.vtx[0] = a->stride; u.vtx[1] = a->slot;
            memcpy(q, &u, sizeof u);
            uint32_t df[3] = {(uint32_t)o, (uint32_t)a->voff, (uint32_t)b->voff};
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, mo_pl, 0, 1, &set, 3, df);
            vkCmdDrawIndexed(cb, a->ni, 1, (uint32_t)(a->ioff / 4), 0, 0);
        }
    }
    vkCmdEndRendering(cb);
    barrier(cb, &mo_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    mo_ok = 1;
    return 1;
}

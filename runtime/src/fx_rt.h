/* Ray traced lighting (RC_FX=2) and path traced lighting (RC_FX=3), with Vulkan ray queries. Included by gpu_vulkan.c.
 *
 * The vertices of a frame are in its ring buffer already and every draw has its matrix, so the scene for the rays is built
 * straight from them: one geometry per solid draw, with the matrix that takes it to the view space of fx_light.h. No copy
 * on the CPU. Then rt.comp casts the rays and rtdn.comp smooths the result, in time with the motion vectors of fx_motion.h
 * and in space. post.frag takes it in place of fxlight.frag's light and of the ambient occlusion.
 * Not in the scene: what is off screen (the game does not draw it), the sky (a small room of its own), the weapon in your
 * hands (it has its own lens).
 * RC_RTLOG=1: numbers every 300 frames, with how well the rays agree with the depth buffer; RC_FXDEBUG=11 shows that. */
#include "fx_vp.h"
#define RT_MAX 4096
#define RT_TEX 512
typedef struct {
    double m[3][4];                                /* x, y (guest pixels) times w, and w */
    VkDeviceSize voff, ioff; uint32_t nv, ni; int stride, slot;
    uint32_t slots, tex, flags, aref;
} RtDraw;
static RtDraw rt_d[RT_MAX];
static int rt_n, rt_dropped, rt_first, fx_quads, fx_quads_last;
static VkDescriptorImageInfo rt_tex[RT_TEX]; static int rt_ntex;
typedef struct { uint32_t vbase, ibase, stride, slots, tex, flags, aref, pad; } RtRec;
typedef struct { float proj[4], zp[4], size[4], ao[4], gi[4], misc[4], lp[FXL_MAX][4], lc[FXL_MAX][4]; } RtUBO;
typedef struct { VkBuffer b; VkDeviceMemory m; VkDeviceAddress a; VkDeviceSize size; void *p; } RtBuf;
typedef struct {
    VkDescriptorPool pool; VkQueryPool q; int asked;
    RtBuf rec, xf, inst, stats, blas_b, tlas_b, scratch;
    VkAccelerationStructureKHR blas, tlas;
    uint32_t tris, draws;
} RtSlot;
static RtSlot rt_s[FRAMES];
static VkDescriptorSetLayout rt_dsl, rt_dsl2; static VkPipelineLayout rt_pl, rt_pl2; static VkPipeline rt_pipe, rt_time, rt_blur;
static int rt_failed, rt_ready;
static Img rt_im[6]; static int rt_iw, rt_ih;      /* the rays' light, the surfaces, the history's light (two, in turn), the blurs' (two) */
static Img rt_hs[2]; static int rt_at; static uint32_t rt_last;
static double rt_ms[2]; static int rt_nms;

static int rt_fail(const char *what, int code) {
    LOG("[rt] %s failed (%d): ray tracing off, Enhanced lighting stays\n", what, code);
    rt_failed = 1;
    return 0;
}
static void rt_buf_free(RtBuf *b) {
    if (b->b) vkDestroyBuffer(dev, b->b, 0);
    if (b->m) vkFreeMemory(dev, b->m, 0);
    memset(b, 0, sizeof *b);
}
/* only for buffers of the current frame's slot: the GPU is done with them */
static int rt_buf(RtBuf *b, VkDeviceSize size, VkBufferUsageFlags usage, int host) {
    if (b->b && b->size >= size) return 1;
    rt_buf_free(b);
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(dev, &bi, 0, &b->b) != VK_SUCCESS) { b->b = 0; return rt_fail("buffer", 0); }
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b->b, &mr);
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, 0, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, mr.size,
        mem_type(mr.memoryTypeBits, host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkResult r = ai.memoryTypeIndex == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkAllocateMemory(dev, &ai, 0, &b->m);
    if (r != VK_SUCCESS) { b->m = 0; return rt_fail("buffer memory", r); }
    vkBindBufferMemory(dev, b->b, b->m, 0);
    if (host && vkMapMemory(dev, b->m, 0, VK_WHOLE_SIZE, 0, &b->p) != VK_SUCCESS) return rt_fail("buffer map", 0);
    VkBufferDeviceAddressInfo di = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, 0, b->b};
    b->a = vkGetBufferDeviceAddress(dev, &di);
    b->size = size;
    return 1;
}
static VkPipeline rt_compute(VkPipelineLayout pl, const uint32_t *code, size_t size, int mode) {
    VkShaderModuleCreateInfo si = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, size, code};
    VkShaderModule m;
    VkPipeline p = 0;
    if (vkCreateShaderModule(dev, &si, 0, &m) != VK_SUCCESS) return 0;
    VkSpecializationMapEntry me = {0, 0, 4};
    int32_t v = mode;
    VkSpecializationInfo sp = {1, &me, 4, &v};
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", mode >= 0 ? &sp : 0};
    ci.layout = pl;
    if (vkCreateComputePipelines(dev, 0, 1, &ci, 0, &p) != VK_SUCCESS) p = 0;
    vkDestroyShaderModule(dev, m, 0);
    return p;
}
static int rt_init(void) {
    static const VkDescriptorType t1[13] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    VkDescriptorSetLayoutBinding b[13];
    VkDescriptorBindingFlags fl[13] = {0};
    for (int i = 0; i < 13; i++) b[i] = (VkDescriptorSetLayoutBinding){(uint32_t)i, t1[i], i == 12 ? RT_TEX : 1, VK_SHADER_STAGE_COMPUTE_BIT, 0};
    fl[12] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo bf = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, 0, 13, fl};
    VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &bf, 0, 13, b};
    if (vkCreateDescriptorSetLayout(dev, &dl, 0, &rt_dsl) != VK_SUCCESS) return rt_fail("layout", 1);
    for (int i = 0; i < 7; i++) b[i] = (VkDescriptorSetLayoutBinding){(uint32_t)i, i < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0};
    dl.pNext = 0; dl.bindingCount = 7;
    if (vkCreateDescriptorSetLayout(dev, &dl, 0, &rt_dsl2) != VK_SUCCESS) return rt_fail("layout", 2);
    VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &rt_dsl};
    if (vkCreatePipelineLayout(dev, &pi, 0, &rt_pl) != VK_SUCCESS) return rt_fail("layout", 3);
    VkPushConstantRange pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    pi.pSetLayouts = &rt_dsl2; pi.pushConstantRangeCount = 1; pi.pPushConstantRanges = &pc;
    if (vkCreatePipelineLayout(dev, &pi, 0, &rt_pl2) != VK_SUCCESS) return rt_fail("layout", 4);
    rt_pipe = rt_compute(rt_pl, spv_rt_comp, sizeof spv_rt_comp, -1);
    rt_time = rt_compute(rt_pl2, spv_rtdn_comp, sizeof spv_rtdn_comp, 0);
    rt_blur = rt_compute(rt_pl2, spv_rtdn_comp, sizeof spv_rtdn_comp, 1);
    if (!rt_pipe || !rt_time || !rt_blur) return rt_fail("pipelines", 0);
    for (int i = 0; i < FRAMES; i++) {
        VkDescriptorPoolSize ps[5] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, RT_TEX + 3 + 8 * 5},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 + 8 * 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5}};
        VkDescriptorPoolCreateInfo dp = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0, 0, 9, 5, ps};
        VkQueryPoolCreateInfo qc = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, 0, 0, VK_QUERY_TYPE_TIMESTAMP, 3};
        if (vkCreateDescriptorPool(dev, &dp, 0, &rt_s[i].pool) != VK_SUCCESS || vkCreateQueryPool(dev, &qc, 0, &rt_s[i].q) != VK_SUCCESS) return rt_fail("pools", i);
        if (!rt_buf(&rt_s[i].inst, sizeof(VkAccelerationStructureInstanceKHR), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, 1) ||
            !rt_buf(&rt_s[i].stats, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1) ||
            !rt_buf(&rt_s[i].rec, RT_MAX * sizeof(RtRec), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1) ||
            !rt_buf(&rt_s[i].xf, RT_MAX * 48, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, 1)) return 0;
    }
    LOG("[rt] ray tracing ready\n");
    return 1;
}
static void rt_reset(void) { rt_n = rt_ntex = fx_scene_sky = rt_dropped = 0; fx_quads_last = fx_quads; fx_quads = 0; }

/* A full-screen quad that only writes "far" into the depth buffer, where the level has a hole: the sky is drawn between such
 * quads, once or several times over, from a place of its own. All between the first and the last of a frame is sky. */
static void rt_flat(void) {
    if (!(KREG(K_DEPTH_MASK) & 1) || KREG(K_DEPTH_FUNC) != 0x207) return;
    if (!fx_quads++) rt_first = rt_n;
    rt_n = rt_first;
    fx_scene_sky = fx_quads < fx_quads_last;   /* a guess from the last frame, for the materials */
}
static uint32_t rt_texture(const VkDescriptorImageInfo *ii, int tmode) {   /* its place in the list, RT_TEX = none */
    if (tmode != 1) return RT_TEX;
    for (int i = rt_ntex - 1; i >= 0; i--) if (rt_tex[i].imageView == ii->imageView && rt_tex[i].sampler == ii->sampler) return (uint32_t)i;
    if (rt_ntex == RT_TEX) return RT_TEX;
    for (int s = 0; s < 2; s++) for (int i = 0; i < n_rts_[s]; i++) if (rts_[s][i].color.view == ii->imageView) return RT_TEX;   /* drawn to: it changes */
    rt_tex[rt_ntex] = *ii;
    return (uint32_t)rt_ntex++;
}
/* a draw of the scene that writes colour and depth, as it is recorded (with mo_note) */
static void rt_add(const float (*v)[4], int vprog, uint32_t nv, uint32_t ni, VkDeviceSize voff, VkDeviceSize ioff, const VkDescriptorImageInfo *ii, const uint32_t *tmode, int lit) {
    if (fx_kz_on || g_vl.slot[0] == 255 || ni < 3) return;
    int cut = (KREG(K_ALPHA_TEST_EN) & 1) != 0, blend = KREG(K_BLEND_EN) & 1;
    if (blend && !cut) return;
    if (rt_n == RT_MAX) { rt_dropped++; return; }
    RtDraw *d = &rt_d[rt_n];
    if (vprog) { if (!vp_rows(v, g_vp_start < 136 ? g_vp_start : 0, d->m)) { rt_dropped++; return; } }
    else {
        double r[4][4];
        for (int i = 0; i < 16; i++) r[i / 4][i % 4] = kf(K_COMPOSITE + i * 4);
        if (r[3][0] * r[3][0] + r[3][1] * r[3][1] + r[3][2] * r[3][2] < 1e-12) return;
        for (int j = 0; j < 4; j++) {
            d->m[0][j] = r[0][j] + kf(K_VIEWPORT_OFFSET) * r[3][j];
            d->m[1][j] = r[1][j] + kf(K_VIEWPORT_OFFSET + 4) * r[3][j];
            d->m[2][j] = r[3][j];
        }
    }
    d->voff = voff; d->ioff = ioff; d->nv = nv; d->ni = ni; d->stride = g_vl.stride; d->slot = g_vl.slot[0];
    d->slots = (uint32_t)g_vl.slot[9] | (uint32_t)g_vl.slot[3] << 8 | (uint32_t)g_vl.slot[2] << 16 | (uint32_t)g_vl.slot[10] << 24;
    /* a vertex program's texture coordinates are its own affair */
    uint32_t t0 = vprog ? RT_TEX : rt_texture(&ii[0], (int)tmode[0]), t1 = !vprog && g_vl.slot[10] != 255 ? rt_texture(&ii[1], (int)tmode[1]) : RT_TEX;
    d->tex = (t0 & 0xFFFF) | t1 << 16;
    /* 1 texture 0, 2 texture 1 (light map or detail), 4 colour per vertex, 8 lit by the game's lights with no baked light: a character or a thing */
    d->flags = (uint32_t)(t0 < RT_TEX) | (uint32_t)(t1 < RT_TEX) << 1 | (uint32_t)(!vprog && g_vl.slot[3] != 255) << 2 | (uint32_t)(lit && !(g_kreg[0x298 >> 2] & 3)) << 3;
    uint32_t af = KREG(K_ALPHA_FUNC) & 7;             /* 4 greater, 6 greater or equal; others: solid */
    d->aref = cut && t0 < RT_TEX && (af == 4 || af == 6) ? (KREG(K_ALPHA_REF) & 0xFF) + (af == 4) : 0;
    rt_n++;
}

static void rt_mem(VkCommandBuffer cb, VkPipelineStageFlags a, VkAccessFlags aa, VkPipelineStageFlags b, VkAccessFlags ba) {
    VkMemoryBarrier m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, aa, ba};
    vkCmdPipelineBarrier(cb, a, b, 0, 1, &m, 0, 0, 0, 0);
}
static int rt_as(RtBuf *b, VkAccelerationStructureKHR *as, VkAccelerationStructureTypeKHR type, VkDeviceSize need) {
    if (*as && b->size >= need) return 1;
    if (*as) { vkDestroyAccelerationStructureKHR(dev, *as, 0); *as = 0; }
    if (!rt_buf(b, need + need / 2, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, 0)) return 0;
    VkAccelerationStructureCreateInfoKHR ci = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    ci.buffer = b->b; ci.size = b->size; ci.type = type;
    VkResult r = vkCreateAccelerationStructureKHR(dev, &ci, 0, as);
    return r == VK_SUCCESS ? 1 : rt_fail("acceleration structure", r);
}
/* the frame's scene for the rays. pj: focal x, y, centre x, y in guest pixels */
static int rt_build(VkCommandBuffer cb, Frame *f, RtSlot *s, const float *pj) {
    static VkAccelerationStructureGeometryKHR g[RT_MAX];
    static VkAccelerationStructureBuildRangeInfoKHR br[RT_MAX];
    static uint32_t counts[RT_MAX];
    VkBufferDeviceAddressInfo da = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, 0, f->vtx.buf};
    VkDeviceAddress va = vkGetBufferDeviceAddress(dev, &da);
    da.buffer = f->idx.buf;
    VkDeviceAddress ia = vkGetBufferDeviceAddress(dev, &da);
    s->tris = 0; s->draws = (uint32_t)rt_n;
    RtRec *rec = s->rec.p; float *xf = s->xf.p;
    for (int i = 0; i < rt_n; i++) {
        const RtDraw *d = &rt_d[i];
        float *x = xf + i * 12;
        for (int j = 0; j < 4; j++) {
            x[j] = (float)((d->m[0][j] - pj[2] * d->m[2][j]) / pj[0]);
            x[4 + j] = (float)((d->m[1][j] - pj[3] * d->m[2][j]) / pj[1]);
            x[8 + j] = (float)d->m[2][j];
        }
        rec[i] = (RtRec){(uint32_t)(d->voff / 16) + 16, (uint32_t)(d->ioff / 4), (uint32_t)d->stride, d->slots, d->tex, d->flags, d->aref, (uint32_t)d->slot};
        memset(&g[i], 0, sizeof g[i]);
        g[i].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        g[i].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        g[i].flags = d->aref ? VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR : VK_GEOMETRY_OPAQUE_BIT_KHR;
        VkAccelerationStructureGeometryTrianglesDataKHR *t = &g[i].geometry.triangles;
        t->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        t->vertexFormat = VK_FORMAT_R32G32B32_SFLOAT; t->vertexStride = (VkDeviceSize)d->stride * 16; t->maxVertex = d->nv - 1;
        t->vertexData.deviceAddress = va + d->voff + 256 + (VkDeviceSize)d->slot * 16;
        t->indexType = VK_INDEX_TYPE_UINT32; t->indexData.deviceAddress = ia + d->ioff;
        t->transformData.deviceAddress = s->xf.a;
        br[i] = (VkAccelerationStructureBuildRangeInfoKHR){d->ni / 3, 0, 0, (uint32_t)i * 48};
        counts[i] = d->ni / 3; s->tris += d->ni / 3;
    }
    VkAccelerationStructureGeometryKHR gi = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    gi.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    gi.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    gi.geometry.instances.data.deviceAddress = s->inst.a;
    VkAccelerationStructureBuildGeometryInfoKHR bi[2];
    VkAccelerationStructureBuildSizesInfoKHR bs[2];
    static const uint32_t one = 1;
    memset(bi, 0, sizeof bi); memset(bs, 0, sizeof bs);
    for (int i = 0; i < 2; i++) {
        bi[i].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        bi[i].type = i ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        bi[i].flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
        bi[i].geometryCount = i ? 1 : (uint32_t)rt_n; bi[i].pGeometries = i ? &gi : g;
        bs[i].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetAccelerationStructureBuildSizesKHR(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi[i], i ? &one : counts, &bs[i]);
    }
    if (!rt_as(&s->blas_b, &s->blas, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, bs[0].accelerationStructureSize) ||
        !rt_as(&s->tlas_b, &s->tlas, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, bs[1].accelerationStructureSize)) return 0;
    VkDeviceSize sc = (bs[0].buildScratchSize > bs[1].buildScratchSize ? bs[0].buildScratchSize : bs[1].buildScratchSize) + rt_align;
    if (s->scratch.size < sc && !rt_buf(&s->scratch, sc + sc / 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0)) return 0;
    VkAccelerationStructureDeviceAddressInfoKHR ad = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, 0, s->blas};
    VkAccelerationStructureInstanceKHR in;
    memset(&in, 0, sizeof in);
    in.transform.matrix[0][0] = in.transform.matrix[1][1] = in.transform.matrix[2][2] = 1;
    in.mask = 0xFF; in.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    in.accelerationStructureReference = vkGetAccelerationStructureDeviceAddressKHR(dev, &ad);
    memcpy(s->inst.p, &in, sizeof in);
    static const VkAccelerationStructureBuildRangeInfoKHR r1 = {1, 0, 0, 0};
    const VkAccessFlags rw = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    for (int i = 0; i < 2; i++) {
        const VkAccelerationStructureBuildRangeInfoKHR *rp = i ? &r1 : br;
        bi[i].dstAccelerationStructure = i ? s->tlas : s->blas;
        bi[i].scratchData.deviceAddress = (s->scratch.a + rt_align - 1) & ~(VkDeviceAddress)(rt_align - 1);
        vkCmdBuildAccelerationStructuresKHR(cb, 1, &bi[i], &rp);
        rt_mem(cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, rw,
               i ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, i ? VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR : rw);
    }
    return 1;
}

static int rt_images(VkCommandBuffer cb, int w, int h) {
    if (rt_iw == w && rt_ih == h) return 1;
    rt_iw = rt_ih = 0; rt_last = 0;
    for (int i = 0; i < 8; i++) {
        Img *m = i < 6 ? &rt_im[i] : &rt_hs[i - 6];
        img_destroy_later(m);
        if (!img_create(m, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return rt_fail("images", i);
        barrier(cb, m, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    }
    rt_iw = w; rt_ih = h;
    return 1;
}
static int rt_filter(VkCommandBuffer cb, RtSlot *s, VkPipeline p, Img *in, Img *hist, Img *hs, Img *out, Img *ohs, float hw, float hh, float a, float b) {
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, s->pool, 1, &rt_dsl2};
    if (vkAllocateDescriptorSets(dev, &ai, &set) != VK_SUCCESS) return 0;
    VkDescriptorImageInfo im[7] = {{blit_sampler, in->view, VK_IMAGE_LAYOUT_GENERAL}, {blit_sampler, rt_im[1].view, VK_IMAGE_LAYOUT_GENERAL}, {blit_sampler, hist->view, VK_IMAGE_LAYOUT_GENERAL},
        {blit_sampler, hs->view, VK_IMAGE_LAYOUT_GENERAL}, {blit_sampler, mo_img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {0, out->view, VK_IMAGE_LAYOUT_GENERAL}, {0, ohs->view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[7];
    memset(w, 0, sizeof w);
    for (int i = 0; i < 7; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet = set; w[i].dstBinding = (uint32_t)i; w[i].descriptorCount = 1;
        w[i].descriptorType = i < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w[i].pImageInfo = &im[i];
    }
    vkUpdateDescriptorSets(dev, 7, w, 0, 0);
    float pc[4] = {hw, hh, a, b};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, rt_pl2, 0, 1, &set, 0, 0);
    vkCmdPushConstants(cb, rt_pl2, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
    vkCmdDispatch(cb, (uint32_t)(rt_iw + 7) / 8, (uint32_t)(rt_ih + 7) / 8, 1);
    rt_mem(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    return 1;
}

static float rt_env(const char *n, float def) { const char *e = getenv(n); return e ? (float)atof(e) : def; }
/* c: the constants of fx_light (projection, lights: n of them). w, h: the picture. Returns the light's picture (rgb light, a openness), or NULL */
static Img *rt_run(VkCommandBuffer cb, Frame *f, const FxUBO *c, int n, int w, int h, const float *pj, VkDescriptorImageInfo depth, VkImageView weapon, VkImageView color) {
    if (rt_failed || !has_rt || !rt_n) return NULL;
    if (!rt_ready && !(rt_ready = rt_init())) return NULL;
    RtSlot *s = &rt_s[fi];
    static int lg = -1, raw;
    if (lg < 0) { lg = getenv("RC_RTLOG") != NULL; raw = getenv("RC_RTRAW") != NULL; }
    if (s->asked) {
        uint64_t t[3];
        if (vkGetQueryPoolResults(dev, s->q, 0, 3, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            rt_ms[0] += (double)(t[1] - t[0]) * pprops.limits.timestampPeriod / 1e6; rt_ms[1] += (double)(t[2] - t[1]) * pprops.limits.timestampPeriod / 1e6; rt_nms++;
        }
        if (s->asked == 2) {
            const uint32_t *st = s->stats.p; double k = st[0] ? 100.0 / st[0] : 0;
            LOG("[rt] f%u: %u draws (%d left out), %u triangles, %d textures, build %.2f ms, rays %.2f ms; camera rays: %.1f%% hit, %.1f%% within 1%% of the depth, %.1f%% within 5%%, %.1f%% nearer, %.1f%% farther\n",
                frame_no, s->draws, rt_dropped, s->tris, rt_ntex, rt_nms ? rt_ms[0] / rt_nms : 0, rt_nms ? rt_ms[1] / rt_nms : 0, st[1] * k, st[2] * k, st[3] * k, st[4] * k, st[5] * k);
            rt_ms[0] = rt_ms[1] = 0; rt_nms = 0;
        }
        s->asked = 0;
    }
    vkResetDescriptorPool(dev, s->pool, 0);
    int d = (h + 1079) / 1080, lw = w / d, lh = h / d, path = g_fx_rt == 3;
    if (!rt_images(cb, lw, lh)) return NULL;
    static float k_ao = -1, k_aor, k_aon, k_gi, k_gir, k_gin, k_gib;   /* tuning (debug) */
    if (k_ao < 0) {
        k_aor = rt_env("RC_RTAOREACH", 90); k_aon = rt_env("RC_RTAORAYS", 2); k_gi = rt_env("RC_RTGI", 100) / 100; k_gir = rt_env("RC_RTGIREACH", 900);
        k_gin = rt_env("RC_RTGIRAYS", 0); k_gib = rt_env("RC_RTGIBOUNCES", 0); k_ao = rt_env("RC_RTAO", 100) / 100;
    }
    int view = fx_debug() == 11, check = view ? 2 : lg && frame_no % 300 >= 298;
    RtUBO p;
    memset(&p, 0, sizeof p);
    memcpy(p.proj, c->proj, 16);
    p.zp[0] = c->zp[0]; p.zp[1] = c->zp[1]; p.zp[2] = (float)d; p.zp[3] = weapon != 0;
    p.size[0] = (float)w; p.size[1] = (float)h; p.size[2] = (float)lw; p.size[3] = (float)lh;
    p.ao[0] = k_aor; p.ao[1] = k_aon; p.ao[2] = k_ao;
    p.gi[0] = path ? k_gir * 2 : k_gir; p.gi[1] = k_gin > 0 ? k_gin : path ? 2 : 1; p.gi[2] = k_gi; p.gi[3] = k_gib > 0 ? k_gib : path ? 3 : 1;
    if (k_gi <= 0) p.gi[1] = 0;
    p.misc[0] = (float)n; p.misc[1] = (float)(frame_no & 0xFFFF); p.misc[2] = (float)check;
    for (int i = 0; i < n; i++) {
        memcpy(p.lp[i], c->lp[i], 16); memcpy(p.lc[i], c->lc[i], 16);
        float e = sqrtf(fxl_prev[i].e) * 0.35f;            /* fxl_finish kept them in the same order */
        p.lc[i][3] = e < 2 ? 2 : e > 16 ? 16 : e;
    }
    VkDeviceSize o;
    RtUBO *u = ring_alloc(&f->ubo, sizeof *u, pprops.limits.minUniformBufferOffsetAlignment, &o);
    if (!u) return NULL;
    memcpy(u, &p, sizeof p);
    memset(s->stats.p, 0, 64);
    vkCmdResetQueryPool(cb, s->q, 0, 3);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, s->q, 0);
    if (!rt_build(cb, f, s, pj)) return NULL;
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, s->q, 1);

    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, s->pool, 1, &rt_dsl};
    if (vkAllocateDescriptorSets(dev, &ai, &set) != VK_SUCCESS) { rt_fail("descriptor set", 0); return NULL; }
    VkWriteDescriptorSetAccelerationStructureKHR wa = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, 0, 1, &s->tlas};
    VkDescriptorImageInfo im[5] = {depth, {depth_sampler, weapon ? weapon : white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {blit_sampler, color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {0, rt_im[0].view, VK_IMAGE_LAYOUT_GENERAL}, {0, rt_im[1].view, VK_IMAGE_LAYOUT_GENERAL}};
    VkDescriptorBufferInfo bf[6] = {{f->ubo.buf, o, sizeof p}, {s->rec.b, 0, VK_WHOLE_SIZE}, {f->vtx.buf, 0, VK_WHOLE_SIZE}, {f->idx.buf, 0, VK_WHOLE_SIZE}, {s->stats.b, 0, VK_WHOLE_SIZE}, {s->xf.b, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet wr[13];
    memset(wr, 0, sizeof wr);
    for (int i = 0; i < 13; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = set; wr[i].dstBinding = (uint32_t)i; wr[i].descriptorCount = 1;
        wr[i].descriptorType = !i ? VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR : i == 1 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : i < 5 || i == 12 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                             : i < 7 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (!i) wr[i].pNext = &wa; else if (i == 1) wr[i].pBufferInfo = &bf[0]; else if (i < 7) wr[i].pImageInfo = &im[i - 2]; else if (i < 12) wr[i].pBufferInfo = &bf[i - 6];
    }
    wr[12].descriptorCount = (uint32_t)rt_ntex; wr[12].pImageInfo = rt_tex;
    vkUpdateDescriptorSets(dev, rt_ntex ? 13 : 12, wr, 0, 0);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, rt_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, rt_pl, 0, 1, &set, 0, 0);
    vkCmdDispatch(cb, (uint32_t)(lw + 7) / 8, (uint32_t)(lh + 7) / 8, 1);
    rt_mem(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);
    Img *out = &rt_im[0];
    if (!view && !raw && mo_img.img) {
        /* in time, then three blurs with growing steps */
        int from = rt_at, to = !rt_at, keep = mo_ok && !mo_reset && rt_last && rt_last == frame_no - 1;
        if (rt_filter(cb, s, rt_time, &rt_im[0], &rt_im[2 + from], &rt_hs[from], &rt_im[2 + to], &rt_hs[to], (float)w, (float)h, (float)keep, 24)) {
            rt_at = to; rt_last = frame_no; out = &rt_im[2 + to];
            for (int i = 0; i < 3; i++) {
                Img *next = &rt_im[4 + (i & 1)];
                if (!rt_filter(cb, s, rt_blur, out, &rt_im[2 + to], &rt_hs[to], next, &rt_hs[from], (float)w, (float)h, (float)(1 << i), 1)) break;
                out = next;
            }
        }
    }
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, s->q, 2);
    s->asked = check && lg && frame_no % 300 == 299 ? 2 : 1;
    return out;
}

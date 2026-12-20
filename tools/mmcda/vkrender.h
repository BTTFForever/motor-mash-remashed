/* vkrender.h - draws the D3DRM scene with Vulkan (new renderer, stage 2).
 *
 * Like D3DRM itself, the scene work is done on the CPU: Viewport::Render walks the frame tree,
 * transforms and lights each mesh vertex (ambient + directional/point lights, D3DRM's model)
 * and turns decals (texture visuals: the menus, sprites, smoke) into screen-facing quads.
 * The results go into one vertex array; at present time everything is drawn in a single
 * render pass: viewport clears, the 3D batches (depth-tested, perspective-correct textures,
 * colour keys as alpha), then the game's 2D layer on top (vdd.h back buffer, transparent where
 * nothing was drawn).
 */
#include "shaders_spv.h"

#define VKR_FUNCS(X) \
    X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkDestroyRenderPass) X(vkDestroyPipeline) X(vkCreateImageView) \
    X(vkDestroyImageView) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkCreateGraphicsPipelines) \
    X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) \
    X(vkFreeDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateSampler) X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdBindVertexBuffers) X(vkCmdBindDescriptorSets) \
    X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdBindIndexBuffer) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdPushConstants) X(vkCmdClearAttachments) \
    X(vkCmdCopyBuffer)
#define X(f) static PFN_##f f;
VKR_FUNCS(X)
#undef X

typedef struct rvert { float p[4], uv[2]; DWORD col; float fog; } rvert;   /* 32 bytes */

typedef struct vkt {                    /* GPU copy of a texture */
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkDescriptorSet set;
    int w, h;
    DWORD gen, palgen;
    void *pal;
    int keyed;
    int levels;                         /* mipmaps */
    int repeat;                         /* drawn with coordinates outside 0..1 */
    int filter;                         /* which sampler the descriptor set uses (SMP_*) */
} vkt;

typedef struct rbatch {
    int clear;                          /* 1: clear rect to color (+ depth) */
    vtex *tex;                          /* AddRef'd; NULL = untextured */
    int first, count;
    LONG vx, vy, vw, vh;                /* viewport in game pixels */
    DWORD color;                        /* clear colour / fog colour */
    int fog;
    int nodepth;                        /* debug: drawn without the depth test */
    int cull;                           /* 1: back faces culled (meshes, as D3DRM) */
} rbatch;
typedef struct rmerged { rbatch *b; int first, count; } rmerged;   /* one draw of merged batches */

enum { SMP_LINEAR = 1, SMP_FAR = 2, SMP_REPEAT = 4, SMP_COUNT = 8 };   /* samplers, combined */

static struct {
    int ok;
    VkRenderPass pass;
    int samples, samples_for;            /* anti-aliasing in use, and the option it was set up for */
    VkImage depth, msaa;
    VkDeviceMemory depth_mem, msaa_mem;
    VkImageView depth_view, msaa_view, views[8];
    VkFramebuffer fb[8];
    uint32_t fb_w, fb_h;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkPipelineLayout layout;
    VkPipeline pipe3d, pipe2d, pipe3d_cull, pipe_hud;
    VkSampler smp[SMP_COUNT];
    VkBuffer vb, up;
    VkDeviceMemory vb_mem, up_mem;
    BYTE *vb_ptr, *up_ptr, *ib_ptr;
    VkBuffer ib; VkDeviceMemory ib_mem;   /* merged draws: vertex numbers, grouped by state */
    size_t up_used;
    vkt white, overlay, underlay;
    BYTE *under;                 /* the 2D layer at the frame's first Render */
    int under_w, under_h, under_pitch, under_bpp, have_under;
    rvert *v; int nv, cv;
    rbatch *b; int nb, cb;
    int *ord, cord; rmerged *md; int nmd;   /* merged draws (vr_record) */
} g_vkr;

static int g_vkr_dec_seen, g_vkr_dec_behind, g_vkr_frames_seen;

/* VR (vrxr.h): the race view again in world space, for the headset's eyes. While the race
   view is drawn for the monitor, each mesh vertex is also kept with its world position (the
   one the lighting already works out) and its lit colour; world-sized decals (dust, smoke)
   are kept as a point and a size and turned into quads facing your head when drawn. */
typedef struct xwb { vtex *tex; int first, count, cull; } xwb;
typedef struct xwd { vtex *tex; float pos[3], w, h, ox, oy; } xwd;
static struct {
    int capture;                        /* this Render is the race view: keep a world copy */
    int captured;                       /* one race view per frame */
    rvert *v; int nv, cv;
    xwb *b; int nb, cb;
    xwd *d; int nd, cd;
    int ok;
    VkRenderPass pass;
    VkPipelineLayout layout;
    VkPipeline pipe, pipe_cull;
    VkBuffer vb, ib; VkDeviceMemory vb_mem, ib_mem; BYTE *vb_ptr, *ib_ptr;
    int ndraw; struct { vtex *tex; int cull, first, count; } draw[1024];
} g_xw;
#define XW_VB_SIZE (24u << 20)
static volatile int g_xr_capture;       /* vrxr.h: the tabletop is on (the session is running) */

static rvert *xw_alloc(int n, vtex *tex, int cull)
{
    xwb *b = g_xw.nb ? &g_xw.b[g_xw.nb - 1] : NULL;
    if (g_xw.nv + n > (int)(XW_VB_SIZE / sizeof(rvert)) - 4096) return NULL;
    if (g_xw.nv + n > g_xw.cv) {
        g_xw.cv = max(g_xw.cv * 2, g_xw.nv + n + 4096);
        g_xw.v = (rvert *)realloc(g_xw.v, g_xw.cv * sizeof *g_xw.v);
    }
    if (!b || b->tex != tex || b->cull != cull || b->first + b->count != g_xw.nv) {
        if (g_xw.nb == g_xw.cb) { g_xw.cb = g_xw.cb ? g_xw.cb * 2 : 256; g_xw.b = (xwb *)realloc(g_xw.b, g_xw.cb * sizeof *g_xw.b); }
        b = &g_xw.b[g_xw.nb++];
        b->tex = tex; VRM_ADDREF(tex); b->first = g_xw.nv; b->count = 0; b->cull = cull;
    }
    b->count += n;
    g_xw.nv += n;
    return g_xw.v + g_xw.nv - n;
}

static void xw_decal(vtex *t, const float pos[3], float w, float h, float ox, float oy)
{
    xwd *d;
    if (g_xw.nd == g_xw.cd) { g_xw.cd = g_xw.cd ? g_xw.cd * 2 : 128; g_xw.d = (xwd *)realloc(g_xw.d, g_xw.cd * sizeof *g_xw.d); }
    d = &g_xw.d[g_xw.nd++];
    d->tex = t; VRM_ADDREF(t);
    d->pos[0] = pos[0]; d->pos[1] = pos[1]; d->pos[2] = pos[2];
    d->w = w; d->h = h; d->ox = ox; d->oy = oy;
}
#define VR_VB_SIZE (16u << 20)
#define VR_UP_SIZE (16u << 20)

static int vr_buffer(VkDeviceSize size, VkBufferUsageFlags use, VkBuffer *buf, VkDeviceMemory *mem, BYTE **ptr)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    bci.size = size; bci.usage = use;
    if (vkCreateBuffer(g_vk.dev, &bci, NULL, buf) != VK_SUCCESS) return 0;
    vkGetBufferMemoryRequirements(g_vk.dev, *buf, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = vkp_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (vkAllocateMemory(g_vk.dev, &mai, NULL, mem) != VK_SUCCESS) return 0;
    vkBindBufferMemory(g_vk.dev, *buf, *mem, 0);
    vkMapMemory(g_vk.dev, *mem, 0, size, 0, (void **)ptr);
    return 1;
}

static int vr_image_ex(int w, int h, int levels, int samples, VkFormat fmt, VkImageUsageFlags use, VkImageAspectFlags aspect,
                       VkImage *img, VkDeviceMemory *mem, VkImageView *view)
{
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = fmt;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = levels; ii.arrayLayers = 1; ii.samples = (VkSampleCountFlagBits)samples;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.usage = use;
    if (vkCreateImage(g_vk.dev, &ii, NULL, img) != VK_SUCCESS) { *img = 0; return 0; }
    vkGetImageMemoryRequirements(g_vk.dev, *img, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = vkp_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g_vk.dev, &mai, NULL, mem) != VK_SUCCESS) { vkDestroyImage(g_vk.dev, *img, NULL); *img = 0; return 0; }
    vkBindImageMemory(g_vk.dev, *img, *mem, 0);
    vi.image = *img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect; vi.subresourceRange.levelCount = levels; vi.subresourceRange.layerCount = 1;
    return vkCreateImageView(g_vk.dev, &vi, NULL, view) == VK_SUCCESS;
}
static int vr_image(int w, int h, VkFormat fmt, VkImageUsageFlags use, VkImageAspectFlags aspect,
                    VkImage *img, VkDeviceMemory *mem, VkImageView *view)
{
    return vr_image_ex(w, h, 1, 1, fmt, use, aspect, img, mem, view);
}

static void vr_destroy_targets(void)
{
    uint32_t i;
    for (i = 0; i < 8; i++) {
        if (g_vkr.fb[i]) { vkDestroyFramebuffer(g_vk.dev, g_vkr.fb[i], NULL); g_vkr.fb[i] = 0; }
        if (g_vkr.views[i]) { vkDestroyImageView(g_vk.dev, g_vkr.views[i], NULL); g_vkr.views[i] = 0; }
    }
    if (g_vkr.depth_view) { vkDestroyImageView(g_vk.dev, g_vkr.depth_view, NULL); g_vkr.depth_view = 0; }
    if (g_vkr.depth) { vkDestroyImage(g_vk.dev, g_vkr.depth, NULL); vkFreeMemory(g_vk.dev, g_vkr.depth_mem, NULL); g_vkr.depth = 0; }
    if (g_vkr.msaa_view) { vkDestroyImageView(g_vk.dev, g_vkr.msaa_view, NULL); g_vkr.msaa_view = 0; }
    if (g_vkr.msaa) { vkDestroyImage(g_vk.dev, g_vkr.msaa, NULL); vkFreeMemory(g_vk.dev, g_vkr.msaa_mem, NULL); g_vkr.msaa = 0; }
}

static int vr_targets_at(void)
{
    uint32_t i;
    vr_destroy_targets();
    if (g_vkr.samples > 1 && !vr_image_ex(g_vk.extent.width, g_vk.extent.height, 1, g_vkr.samples, g_vk.swap_fmt,
                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &g_vkr.msaa, &g_vkr.msaa_mem, &g_vkr.msaa_view)) return 0;
    if (!vr_image_ex(g_vk.extent.width, g_vk.extent.height, 1, g_vkr.samples, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                  VK_IMAGE_ASPECT_DEPTH_BIT, &g_vkr.depth, &g_vkr.depth_mem, &g_vkr.depth_view)) return 0;
    for (i = 0; i < g_vk.nimg; i++) {
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        VkImageView att[3];
        vi.image = g_vk.img[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = g_vk.swap_fmt;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(g_vk.dev, &vi, NULL, &g_vkr.views[i]) != VK_SUCCESS) return 0;
        att[0] = g_vkr.samples > 1 ? g_vkr.msaa_view : g_vkr.views[i]; att[1] = g_vkr.depth_view; att[2] = g_vkr.views[i];
        fi.renderPass = g_vkr.pass; fi.attachmentCount = g_vkr.samples > 1 ? 3 : 2; fi.pAttachments = att;
        fi.width = g_vk.extent.width; fi.height = g_vk.extent.height; fi.layers = 1;
        if (vkCreateFramebuffer(g_vk.dev, &fi, NULL, &g_vkr.fb[i]) != VK_SUCCESS) return 0;
    }
    g_vkr.fb_w = g_vk.extent.width; g_vkr.fb_h = g_vk.extent.height;
    return 1;
}

/* hud: the 2D layer with even pixels (blended) */
static VkPipeline vr_pipeline(int depth, int cull, int hud)
{
    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule vs, ps;
    VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
                                              { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
    VkVertexInputBindingDescription vb = { 0, sizeof(rvert), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[4] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 }, { 1, 0, VK_FORMAT_R32G32_SFLOAT, 16 },
        { 2, 0, VK_FORMAT_B8G8R8A8_UNORM, 24 }, { 3, 0, VK_FORMAT_R32_SFLOAT, 28 } };
    VkPipelineVertexInputStateCreateInfo vis = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ias = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState cba = { 0 };
    VkPipelineColorBlendStateCreateInfo cbs = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dys = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkGraphicsPipelineCreateInfo pci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipeline p = 0;
    smi.codeSize = sizeof k_vs_spv; smi.pCode = k_vs_spv;
    vkCreateShaderModule(g_vk.dev, &smi, NULL, &vs);
    smi.codeSize = hud ? sizeof k_ps_hud_spv : sizeof k_ps_spv; smi.pCode = hud ? k_ps_hud_spv : k_ps_spv;
    vkCreateShaderModule(g_vk.dev, &smi, NULL, &ps);
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = ps; st[1].pName = "main";
    vis.vertexBindingDescriptionCount = 1; vis.pVertexBindingDescriptions = &vb;
    vis.vertexAttributeDescriptionCount = 4; vis.pVertexAttributeDescriptions = va;
    ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vps.viewportCount = 1; vps.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = cull ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE; rs.lineWidth = 1;
    ms.rasterizationSamples = (VkSampleCountFlagBits)g_vkr.samples;
    if (hud) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    }
    ds.depthTestEnable = depth; ds.depthWriteEnable = depth; ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    cba.colorWriteMask = 0xF;
    cbs.attachmentCount = 1; cbs.pAttachments = &cba;
    dys.dynamicStateCount = 2; dys.pDynamicStates = dyn;
    pci.stageCount = 2; pci.pStages = st;
    pci.pVertexInputState = &vis; pci.pInputAssemblyState = &ias; pci.pViewportState = &vps;
    pci.pRasterizationState = &rs; pci.pMultisampleState = &ms; pci.pDepthStencilState = &ds;
    pci.pColorBlendState = &cbs; pci.pDynamicState = &dys;
    pci.layout = g_vkr.layout; pci.renderPass = g_vkr.pass;
    if (vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pci, NULL, &p) != VK_SUCCESS) log_msg("vulkan: pipeline failed");
    vkDestroyShaderModule(g_vk.dev, vs, NULL); vkDestroyShaderModule(g_vk.dev, ps, NULL);
    return p;
}

/* the render pass and pipelines for the chosen anti-aliasing: with it, the picture is drawn into
   an image with several samples per pixel and averaged ("resolved") into the window's at the end */
static int vr_make_pass(void)
{
    VkAttachmentDescription at[3] = { 0 };
    VkAttachmentReference cr = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, dr = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL },
                          rr = { 2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp = { 0 };
    VkSubpassDependency dep = { 0 };
    VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    int ms = g_vkr.samples > 1;
    if (g_vkr.pass) vkDestroyRenderPass(g_vk.dev, g_vkr.pass, NULL);
    if (g_vkr.pipe3d) vkDestroyPipeline(g_vk.dev, g_vkr.pipe3d, NULL);
    if (g_vkr.pipe3d_cull) vkDestroyPipeline(g_vk.dev, g_vkr.pipe3d_cull, NULL);
    if (g_vkr.pipe2d) vkDestroyPipeline(g_vk.dev, g_vkr.pipe2d, NULL);
    if (g_vkr.pipe_hud) vkDestroyPipeline(g_vk.dev, g_vkr.pipe_hud, NULL);
    g_vkr.pass = 0; g_vkr.pipe3d = g_vkr.pipe3d_cull = g_vkr.pipe2d = g_vkr.pipe_hud = 0;
    at[0].format = g_vk.swap_fmt; at[0].samples = (VkSampleCountFlagBits)g_vkr.samples;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at[0].storeOp = ms ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    at[0].finalLayout = ms ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    at[1] = at[0];
    at[1].format = VK_FORMAT_D32_SFLOAT; at[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    at[2] = at[0];
    at[2].samples = VK_SAMPLE_COUNT_1_BIT; at[2].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[2].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = &dr;
    if (ms) sp.pResolveAttachments = &rr;
    dep.srcSubpass = VK_SUBPASS_EXTERNAL; dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dep.dstStageMask = dep.srcStageMask;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    rpi.attachmentCount = ms ? 3 : 2; rpi.pAttachments = at; rpi.subpassCount = 1; rpi.pSubpasses = &sp;
    rpi.dependencyCount = 1; rpi.pDependencies = &dep;
    if (vkCreateRenderPass(g_vk.dev, &rpi, NULL, &g_vkr.pass) != VK_SUCCESS) return 0;
    g_vkr.pipe3d = vr_pipeline(1, 0, 0);
    g_vkr.pipe3d_cull = vr_pipeline(1, 1, 0);
    g_vkr.pipe2d = vr_pipeline(0, 0, 0);
    g_vkr.pipe_hud = vr_pipeline(0, 0, 1);
    return g_vkr.pipe3d && g_vkr.pipe3d_cull && g_vkr.pipe2d && g_vkr.pipe_hud;
}

/* the window's images, its size or the anti-aliasing changed (the GPU is idle) */
static int vr_make_targets(void)
{
    if (!g_vkr.pass) return 1;           /* vr_init makes them */
    if (vr_targets_at()) return 1;
    if (g_vkr.samples == 1) return 0;
    log_msg("vulkan: no memory for %dx anti-aliasing at this size, off", g_vkr.samples);
    vr_destroy_targets();
    g_vkr.samples = 1;
    return vr_make_pass() && vr_targets_at();
}

/* between frames: the anti-aliasing option changed */
static void vr_apply_options(void)
{
    if (g_vkr.samples_for == g_pic_aa) return;
    g_vkr.samples_for = g_pic_aa;
    vkDeviceWaitIdle(g_vk.dev);
    vr_destroy_targets();
    g_vkr.samples = min(g_vkr.samples_for, g_vk.max_samples);
    if (!vr_make_pass() && g_vkr.samples > 1) { g_vkr.samples = 1; vr_make_pass(); }
    vr_make_targets();
    log_msg("vulkan: anti-aliasing %dx", g_vkr.samples);
}

static void vr_set_texture_desc(vkt *t, VkSampler s)
{
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorImageInfo ii;
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    ai.descriptorPool = g_vkr.pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &g_vkr.dsl;
    if (vkAllocateDescriptorSets(g_vk.dev, &ai, &t->set) != VK_SUCCESS) { t->set = 0; return; }
    ii.sampler = s; ii.imageView = t->view; ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    w.dstSet = t->set; w.dstBinding = 0; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
}

static void vr_free_texture(vkt *t)
{
    if (!t) return;
    vkDeviceWaitIdle(g_vk.dev);
    if (t->set) vkFreeDescriptorSets(g_vk.dev, g_vkr.pool, 1, &t->set);
    if (t->view) vkDestroyImageView(g_vk.dev, t->view, NULL);
    if (t->img) vkDestroyImage(g_vk.dev, t->img, NULL);
    if (t->mem) vkFreeMemory(g_vk.dev, t->mem, NULL);
    memset(t, 0, sizeof *t);
}

static int vr_init(void)
{
    int i;
    VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize psz = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192 };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    if (g_vkr.ok) return 1;
#define X(f) f = (PFN_##f)vkGetDeviceProcAddr(g_vk.dev, #f);
    VKR_FUNCS(X)
#undef X
    g_vkr.samples = 1;
    dli.bindingCount = 1; dli.pBindings = &b;
    vkCreateDescriptorSetLayout(g_vk.dev, &dli, NULL, &g_vkr.dsl);
    dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpi.maxSets = 8192; dpi.poolSizeCount = 1; dpi.pPoolSizes = &psz;
    vkCreateDescriptorPool(g_vk.dev, &dpi, NULL, &g_vkr.pool);
    pli.setLayoutCount = 1; pli.pSetLayouts = &g_vkr.dsl;
    pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &g_vkr.layout);
    for (i = 0; i < SMP_COUNT; i++) {
        /* near: hard texels (the original look) or smoothed. Far: the original picks single texels, which
           shimmer; or averaged copies of the texture, at up to 16 places along the slope. Textures that are
           never drawn past their edge stop there, so that the opposite edge does not show as a hairline. */
        si.magFilter = i & SMP_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.minFilter = i & (SMP_LINEAR | SMP_FAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.mipmapMode = i & SMP_FAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.maxLod = i & SMP_FAR ? 16.0f : 0.0f;
        si.anisotropyEnable = i & SMP_FAR && g_vk.aniso > 1; si.maxAnisotropy = si.anisotropyEnable ? g_vk.aniso : 1;
        si.addressModeU = si.addressModeV = si.addressModeW =
            i & SMP_REPEAT ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(g_vk.dev, &si, NULL, &g_vkr.smp[i]);
    }
    g_vkr.samples_for = g_pic_aa;
    g_vkr.samples = min(g_vkr.samples_for, g_vk.max_samples);
    if (!vr_make_pass()) return 0;
    if (!vr_buffer(VR_VB_SIZE, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &g_vkr.vb, &g_vkr.vb_mem, &g_vkr.vb_ptr)) return 0;
    if (!vr_buffer(VR_VB_SIZE / sizeof(rvert) * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &g_vkr.ib, &g_vkr.ib_mem, &g_vkr.ib_ptr)) return 0;
    if (!vr_buffer(VR_UP_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &g_vkr.up, &g_vkr.up_mem, &g_vkr.up_ptr)) return 0;
    if (!vr_make_targets()) return 0;
    g_vkr.ok = 1;
    log_msg("vulkan: 3D renderer ready (anti-aliasing %dx, anisotropic filtering up to %.0fx)", g_vkr.samples, g_vk.aniso);
    return 1;
}

/* ---- textures ---- */
static int vr_overlay(int w, int h)   /* the image the 2D layer is uploaded to (g_vk.src) */
{
    if (g_vkr.overlay.img && g_vkr.overlay.w == w && g_vkr.overlay.h == h) return 1;
    if (g_vkr.overlay.img) vr_free_texture(&g_vkr.overlay);
    if (!vr_image(w, h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                  VK_IMAGE_ASPECT_COLOR_BIT, &g_vkr.overlay.img, &g_vkr.overlay.mem, &g_vkr.overlay.view)) return 0;
    g_vkr.overlay.w = w; g_vkr.overlay.h = h;
    vr_set_texture_desc(&g_vkr.overlay, g_vkr.smp[0]);
    g_vk.src = g_vkr.overlay.img;
    return 1;
}

static int vr_underlay(int w, int h)
{
    if (g_vkr.underlay.img && g_vkr.underlay.w == w && g_vkr.underlay.h == h) return 1;
    if (g_vkr.underlay.img) vr_free_texture(&g_vkr.underlay);
    if (!vr_image(w, h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                  VK_IMAGE_ASPECT_COLOR_BIT, &g_vkr.underlay.img, &g_vkr.underlay.mem, &g_vkr.underlay.view)) return 0;
    g_vkr.underlay.w = w; g_vkr.underlay.h = h;
    vr_set_texture_desc(&g_vkr.underlay, g_vkr.smp[0]);
    g_vk.src_under = g_vkr.underlay.img;
    return 1;
}

static const BYTE *vr_under_get(int w, int h, int pitch, int bpp)
{
    if (!g_vkr.have_under || g_vkr.under_w != w || g_vkr.under_h != h || g_vkr.under_pitch != pitch ||
        g_vkr.under_bpp != bpp) return NULL;
    return g_vkr.under;
}

/* first Render of a frame: remember the 2D drawn so far (it goes under the 3D) */
static void vr_snapshot_under(vrmvp *vp)
{
    vsurf *t;
    size_t size;
    if (g_vkr.have_under || !vp->dev || !vp->dev->d3ddev || !(t = vp->dev->d3ddev->target) || !t->bits) return;
    size = (size_t)t->pitch * t->h;
    if ((size_t)g_vkr.under_pitch * g_vkr.under_h != size) { free(g_vkr.under); g_vkr.under = (BYTE *)malloc(size); }
    if (!g_vkr.under) return;
    memcpy(g_vkr.under, t->bits, size);
    g_vkr.under_w = t->w; g_vkr.under_h = t->h; g_vkr.under_pitch = t->pitch; g_vkr.under_bpp = t->bpp;
    g_vkr.have_under = 1;
}

static void vr_tex_free(vtex *t)
{
    if (t->gpu && g_vkr.ok) { vr_free_texture((vkt *)t->gpu); free(t->gpu); }
    t->gpu = NULL;
}
static DWORD vr_tex_palgen(vsurf *s) { return s->pal ? s->pal->gen : 0; }

/* convert a texture's surface to BGRA in the upload buffer; returns offset or -1 */
static int vr_levels(int w, int h) { int n = 1; while (w > 1 || h > 1) { w = max(1, w / 2); h = max(1, h / 2); n++; } return n; }

/* the next smaller copy of a texture: 2x2 texels averaged, transparent ones left out of the colour */
static void vr_half(const DWORD *a, int w, int h, DWORD *d, int dw, int dh)
{
    int x, y, k;
    for (y = 0; y < dh; y++)
        for (x = 0; x < dw; x++) {
            int x0 = min(x * 2, w - 1), x1 = min(x * 2 + 1, w - 1), y0 = min(y * 2, h - 1), y1 = min(y * 2 + 1, h - 1);
            DWORD c[4], al = 0, r = 0, g = 0, b = 0, n = 0;
            c[0] = a[y0 * w + x0]; c[1] = a[y0 * w + x1]; c[2] = a[y1 * w + x0]; c[3] = a[y1 * w + x1];
            for (k = 0; k < 4; k++) al += c[k] >> 24;
            for (k = 0; k < 4; k++) {
                DWORD q = al ? c[k] >> 24 : 1;
                r += ((c[k] >> 16) & 255) * q; g += ((c[k] >> 8) & 255) * q; b += (c[k] & 255) * q; n += q;
            }
            *d++ = ((al + 2) / 4) << 24 | ((r + n / 2) / n) << 16 | ((g + n / 2) / n) << 8 | ((b + n / 2) / n);
        }
}

static long vr_stage_texture(vtex *t, int levels, int *keyed)
{
    static DWORD *work; static size_t work_size;     /* (the upload buffer is slow to read back) */
    vsurf *s = t->surf;
    int x, y, w = s->w, h = s->h;
    size_t need = (size_t)w * h * 4;
    DWORD *d;
    DWORD key = s->has_ck ? s->ck_src.dwColorSpaceLowValue : 0;
    int use_key = s->has_ck;
    if (levels > 1) {
        int i, lw = w, lh = h;
        for (i = 1; i < levels; i++) { lw = max(1, lw / 2); lh = max(1, lh / 2); need += (size_t)lw * lh * 4; }
    }
    if (g_vkr.up_used + need > VR_UP_SIZE) return -1;
    if (work_size < need) { free(work); work = (DWORD *)malloc(need); work_size = work ? need : 0; if (!work) return -1; }
    d = work;
    *keyed = 0;
    if (s->bpp == 32) {   /* already BGRA (the VR controller models) */
        for (y = 0; y < h; y++) memcpy(d + (size_t)y * w, s->bits + (size_t)y * s->pitch, (size_t)w * 4);
        h = 0;
    }
    for (y = 0; y < h; y++) {
        const BYTE *row = s->bits + (size_t)y * s->pitch;
        for (x = 0; x < w; x++) {
            DWORD v, c;
            if (s->bpp == 8) {
                v = row[x];
                c = s->pal ? s->pal->bgra[v] : (0xFF000000u | v * 0x010101u);
            } else {
                v = ((const WORD *)row)[x];
                c = 0xFF000000u | ((((v >> 11) & 31) * 255 / 31) << 16) | ((((v >> 5) & 63) * 255 / 63) << 8) | ((v & 31) * 255 / 31);
            }
            if ((use_key && v == key) || (t->decal_transparent && (c & 0xFFFFFF) == (t->decal_tcolor & 0xFFFFFF))) {
                c &= 0x00FFFFFF;
                *keyed = 1;
            }
            *d++ = c;
        }
    }
    if (*keyed) {
        /* transparent texels take the colour of an opaque neighbour, so smooth filtering does
           not blend the (often black or magenta) key colour into the edges */
        DWORD *p = work;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                static const int nx[4] = { -1, 1, 0, 0 }, ny[4] = { 0, 0, -1, 1 };
                int k2;
                if (p[y * w + x] >> 24) continue;
                for (k2 = 0; k2 < 4; k2++) {
                    int xx = x + nx[k2], yy = y + ny[k2];
                    if (xx >= 0 && yy >= 0 && xx < w && yy < h && (p[yy * w + xx] >> 24)) {
                        p[y * w + x] = p[yy * w + xx] & 0x00FFFFFF;
                        break;
                    }
                }
            }
    }
    {
        long off = (long)g_vkr.up_used;
        const DWORD *a = work;
        int i, lw = w, lh = s->h;
        for (i = 1; i < levels; i++) {
            DWORD *b = (DWORD *)a + (size_t)lw * lh;
            int nw = max(1, lw / 2), nh = max(1, lh / 2);
            vr_half(a, lw, lh, b, nw, nh);
            a = b; lw = nw; lh = nh;
        }
        memcpy(g_vkr.up_ptr + off, work, need);
        g_vkr.up_used = (g_vkr.up_used + need + 15) & ~(size_t)15;
        return off;
    }
}

static void vr_upload(VkCommandBuffer cmd, vkt *k, long off)
{
    VkBufferImageCopy cp[16] = { 0 };
    int i, n = min(max(1, k->levels), 16), w = k->w, h = k->h;
    vkp_barrier(k->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    for (i = 0; i < n; i++) {
        cp[i].bufferOffset = off;
        cp[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; cp[i].imageSubresource.layerCount = 1;
        cp[i].imageSubresource.mipLevel = i;
        cp[i].imageExtent.width = w; cp[i].imageExtent.height = h; cp[i].imageExtent.depth = 1;
        off += (long)w * h * 4;
        w = max(1, w / 2); h = max(1, h / 2);
    }
    vkCmdCopyBufferToImage(cmd, g_vkr.up, k->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, cp);
    vkp_barrier(k->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

/* the sampler a descriptor set uses (called while no frame is in flight: the last one's fence was waited for) */
static void vr_use_sampler(vkt *k, int filter)
{
    VkDescriptorImageInfo ii;
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    if (k->filter == filter || !k->set) return;
    k->filter = filter;
    ii.sampler = g_vkr.smp[filter]; ii.imageView = k->view; ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    w.dstSet = k->set; w.dstBinding = 0; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
}

/* make sure t has an up-to-date GPU image (records the upload into cmd) */
static vkt *vr_texture(VkCommandBuffer cmd, vtex *t, const rvert *v, int n)   /* v, n: what it is about to be drawn on */
{
    vkt *k;
    vsurf *s;
    int filter = ((t && t->smooth) || g_vr_filter ? SMP_LINEAR : 0) | (g_pic_far ? SMP_FAR : 0), rep = 0;
    if (!t || !(s = t->surf) || !s->bits) return &g_vkr.white;
    k = (vkt *)t->gpu;
    if (k && (k->w != s->w || k->h != s->h || (k->levels > 1) != (g_pic_far && (s->w > 1 || s->h > 1)))) {
        rep = k->repeat; vr_free_texture(k); free(k); k = NULL; t->gpu = NULL;
    }
    if (!k) {
        k = (vkt *)calloc(1, sizeof *k);
        k->w = s->w; k->h = s->h; k->repeat = rep;
        k->levels = g_pic_far ? vr_levels(k->w, k->h) : 1;
        if (!vr_image_ex(k->w, k->h, k->levels, 1, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, &k->img, &k->mem, &k->view)) { free(k); return &g_vkr.white; }
        k->filter = filter | (rep ? SMP_REPEAT : 0);
        vr_set_texture_desc(k, g_vkr.smp[k->filter]);
        k->gen = s->gen - 1;
        t->gpu = k;
    }
    if (!k->repeat && v) {   /* drawn past its edges? */
        int i;
        for (i = 0; i < n; i++) if (v[i].uv[0] < -0.02f || v[i].uv[0] > 1.02f || v[i].uv[1] < -0.02f || v[i].uv[1] > 1.02f) { k->repeat = 1; break; }
    }
    vr_use_sampler(k, filter | (k->repeat ? SMP_REPEAT : 0));
    if (k->gen != s->gen || k->pal != (void *)s->pal || k->palgen != vr_tex_palgen(s) || t->gpu_gen == 0) {
        long off = vr_stage_texture(t, k->levels, &k->keyed);
        if (off >= 0) {
            vr_upload(cmd, k, off);
            k->gen = s->gen; k->pal = s->pal; k->palgen = vr_tex_palgen(s); t->gpu_gen = 1;
        }
    }
    return k->set ? k : &g_vkr.white;
}

/* ---- recording (game thread, during Viewport::Render / Clear) ---- */
static rvert *vr_alloc(int n)
{
    if (g_vkr.nv + n > (int)(VR_VB_SIZE / sizeof(rvert)) - 16) return NULL;
    if (g_vkr.nv + n > g_vkr.cv) {
        g_vkr.cv = max(g_vkr.cv * 2, g_vkr.nv + n + 4096);
        g_vkr.v = (rvert *)realloc(g_vkr.v, g_vkr.cv * sizeof *g_vkr.v);
    }
    g_vkr.nv += n;
    return g_vkr.v + g_vkr.nv - n;
}

static rbatch *vr_batch(void)
{
    if (g_vkr.nb == g_vkr.cb) { g_vkr.cb = g_vkr.cb ? g_vkr.cb * 2 : 256; g_vkr.b = (rbatch *)realloc(g_vkr.b, g_vkr.cb * sizeof *g_vkr.b); }
    memset(&g_vkr.b[g_vkr.nb], 0, sizeof g_vkr.b[0]);
    return &g_vkr.b[g_vkr.nb++];
}

/* the batch that the next triangles for (tex, viewport, fog) go into */
static rbatch *vr_target(vrmvp *vp, vtex *tex, int fog, DWORD fogcol, int cull)
{
    rbatch *b = g_vkr.nb ? &g_vkr.b[g_vkr.nb - 1] : NULL;
    if (b && !b->clear && b->tex == tex && b->vx == vp->x && b->vy == vp->y && b->vw == (LONG)vp->w &&
        b->vh == (LONG)vp->h && b->fog == fog && b->color == fogcol && b->cull == cull && b->first + b->count == g_vkr.nv) return b;
    b = vr_batch();
    b->tex = tex; VRM_ADDREF(tex);
    b->first = g_vkr.nv;
    b->vx = vp->x; b->vy = vp->y; b->vw = vp->w; b->vh = vp->h;
    b->fog = fog; b->color = fogcol; b->cull = cull;
    return b;
}

static vframe *vr_scene_of(vframe *f) { while (f && f->parent) f = f->parent; return f; }

static void vr_on_clear(vrmvp *vp)
{
    rbatch *b = vr_batch();
    vframe *scene = vr_scene_of(vp->camera);
    b->clear = 1;
    b->vx = vp->x; b->vy = vp->y; b->vw = vp->w; b->vh = vp->h;
    b->color = scene ? scene->bg : 0xFF000000u;
    /* The 2D layer is left alone: D3DRM only clears the areas it rendered into on the
       previous frame (its dirty rectangles), so 2D the game drew before Clear stays visible
       (the title screen is all 2D, drawn before the viewport is cleared). */
}

/* ---- scene traversal ---- */
typedef struct {
    vrmvp *vp;
    MAT view;                      /* world -> camera */
    float l, r, b, t, n, f;
    float amb[3];
    struct { float dir[3], col[3]; } dl[8]; int ndl;
    struct { float pos[3], col[3], range, a0, a1, a2; } pl[8]; int npl;
    int fog; float fog_s, fog_e; DWORD fog_col;
} rctx;

static void vr_clip(rctx *c, const float p[3], float out[4])
{
    float z = p[2];
    out[0] = (2 * p[0] - (c->l + c->r) * z) / (c->r - c->l);
    out[1] = ((c->t + c->b) * z - 2 * p[1]) / (c->t - c->b);
    out[2] = (z - c->n) * c->f / (c->f - c->n);
    out[3] = z;
}

static float vr_fog(rctx *c, float z)
{
    float f;
    if (!c->fog || c->fog_e <= c->fog_s) return 1;
    f = (c->fog_e - z) / (c->fog_e - c->fog_s);
    return f < 0 ? 0 : f > 1 ? 1 : f;
}
/* fog for a camera-space point: by depth, or in the top-down view (looking straight down,
   where everything is equally deep) by distance from the middle of the screen, so the
   ground around the car is clear and it fogs towards the edges */
static float vr_fogp(rctx *c, const float p[3])
{
    if (g_fog_topdown > 0) return vr_fog(c, sqrtf(p[0] * p[0] + p[1] * p[1]));
    return vr_fog(c, p[2]);
}

static void vr_collect_lights(rctx *c, vframe *f, MAT parent)
{
    MAT w;
    int i;
    m_mul(w, f->m, parent);
    for (i = 0; i < f->lights.n; i++) {
        vlight *l = (vlight *)f->lights.p[i];
        switch (l->type) {
        case 0: c->amb[0] += l->r; c->amb[1] += l->g; c->amb[2] += l->b; break;   /* ambient */
        case 3:                                                                     /* directional */
            if (c->ndl < 8) {
                float d[3] = { w[2][0], w[2][1], w[2][2] };
                v3_norm(d);
                memcpy(c->dl[c->ndl].dir, d, sizeof d);
                c->dl[c->ndl].col[0] = l->r; c->dl[c->ndl].col[1] = l->g; c->dl[c->ndl].col[2] = l->b;
                c->ndl++;
            }
            break;
        default:                                                                    /* point / spot / parallel point */
            if (c->npl < 8) {
                c->pl[c->npl].pos[0] = w[3][0]; c->pl[c->npl].pos[1] = w[3][1]; c->pl[c->npl].pos[2] = w[3][2];
                c->pl[c->npl].col[0] = l->r; c->pl[c->npl].col[1] = l->g; c->pl[c->npl].col[2] = l->b;
                c->pl[c->npl].range = l->range; c->pl[c->npl].a0 = l->att0; c->pl[c->npl].a1 = l->att1; c->pl[c->npl].a2 = l->att2;
                c->npl++;
            }
            break;
        }
    }
    for (i = 0; i < f->kids.n; i++) vr_collect_lights(c, (vframe *)f->kids.p[i], w);
}

static DWORD vr_pack(const float c[3], float a)
{
    int r = (int)(c[0] * 255 + 0.5f), g = (int)(c[1] * 255 + 0.5f), b = (int)(c[2] * 255 + 0.5f), al = (int)(a * 255 + 0.5f);
    r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b; al = al < 0 ? 0 : al > 255 ? 255 : al;
    return ((DWORD)al << 24) | (r << 16) | (g << 8) | b;
}

static void vr_draw_mesh(rctx *c, vmb *mb, MAT world)
{
    xgeo *geo = (xgeo *)mb->geo;
    MAT wv;
    int gi, i, lit = (mb->quality & 0x38) != 0;
    if (!geo) return;
    m_mul(wv, world, c->view);
    for (gi = 0; gi < geo->ng; gi++) {
        xgroup *g = &geo->g[gi];
        vtex *tex = (vtex *)(g->tex ? g->tex : mb->texture);
        rbatch *b;
        rvert *v, *xv;
        float base[3];
        if (!g->nv) continue;
        if (!(v = vr_alloc(g->nv))) return;
        g_vkr.nv -= g->nv;                       /* re-reserve after picking the batch */
        b = vr_target(c->vp, tex, c->fog, c->fog_col, !g_vr_backfaces);
        v = vr_alloc(g->nv);
        xv = g_xw.capture ? xw_alloc(g->nv, tex, !g_vr_backfaces) : NULL;
        base[0] = g->col[0]; base[1] = g->col[1]; base[2] = g->col[2];
        if (mb->color != 0xFFFFFFFF && !g->tex) {
            base[0] = ((mb->color >> 16) & 255) / 255.f; base[1] = ((mb->color >> 8) & 255) / 255.f; base[2] = (mb->color & 255) / 255.f;
        }
        for (i = 0; i < g->nv; i++) {
            const xvert *s = &g->v[i];
            float pw[3], pc[3], col[3];
            m_xform(pw, s->p, world);
            m_xform(pc, s->p, wv);
            vr_clip(c, pc, v[i].p);
            v[i].uv[0] = s->uv[0]; v[i].uv[1] = s->uv[1];
            if (lit) {
                float n[3] = { s->n[0] * world[0][0] + s->n[1] * world[1][0] + s->n[2] * world[2][0],
                               s->n[0] * world[0][1] + s->n[1] * world[1][1] + s->n[2] * world[2][1],
                               s->n[0] * world[0][2] + s->n[1] * world[1][2] + s->n[2] * world[2][2] };
                float acc[3];
                int k;
                v3_norm(n);
                acc[0] = c->amb[0]; acc[1] = c->amb[1]; acc[2] = c->amb[2];
                for (k = 0; k < c->ndl; k++) {   /* light travels along dir: lit side faces -dir */
                    float d = -(n[0] * c->dl[k].dir[0] + n[1] * c->dl[k].dir[1] + n[2] * c->dl[k].dir[2]);
                    if (d > 0) { acc[0] += d * c->dl[k].col[0]; acc[1] += d * c->dl[k].col[1]; acc[2] += d * c->dl[k].col[2]; }
                }
                for (k = 0; k < c->npl; k++) {
                    float lv[3] = { c->pl[k].pos[0] - pw[0], c->pl[k].pos[1] - pw[1], c->pl[k].pos[2] - pw[2] };
                    float dist = sqrtf(lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2]), d, att;
                    if (dist > c->pl[k].range || dist < 1e-6f) continue;
                    lv[0] /= dist; lv[1] /= dist; lv[2] /= dist;
                    d = n[0] * lv[0] + n[1] * lv[1] + n[2] * lv[2];
                    att = c->pl[k].a0 + c->pl[k].a1 * dist + c->pl[k].a2 * dist * dist;
                    if (d > 0 && att > 1e-6f) { d /= att; acc[0] += d * c->pl[k].col[0]; acc[1] += d * c->pl[k].col[1]; acc[2] += d * c->pl[k].col[2]; }
                }
                col[0] = g->emis[0] + base[0] * acc[0];
                col[1] = g->emis[1] + base[1] * acc[1];
                col[2] = g->emis[2] + base[2] * acc[2];
            } else memcpy(col, base, sizeof col);
            v[i].col = vr_pack(col, 1);
            v[i].fog = vr_fogp(c, pc);
            if (xv) {                            /* VR: the same vertex at its world position */
                xv[i] = v[i];
                xv[i].p[0] = pw[0]; xv[i].p[1] = pw[1]; xv[i].p[2] = pw[2]; xv[i].p[3] = 1; xv[i].fog = 1;
            }
        }
        b->count += g->nv;
    }
}

static void vr_draw_decal(rctx *c, vtex *t, MAT world)
{
    float o[3] = { 0, 0, 0 }, p[3], q[4][3];
    int tw, th, i;
    rbatch *b;
    rvert *v;
    static const int order[6] = { 0, 1, 2, 0, 2, 3 };
    static const float uv[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
    g_vkr_dec_seen++;
    if (!t->surf) return;
    tw = t->surf->w; th = t->surf->h;
    if (g_xw.capture && t->decal_scale && world[3][0] == world[3][0] && world[3][1] == world[3][1] && world[3][2] == world[3][2])
        xw_decal(t, world[3], t->decal_w, t->decal_h, (float)t->decal_x / tw * t->decal_w, (float)t->decal_y / th * t->decal_h);
    /* the decal sits at the frame origin: take it straight from the translation row, as
       D3DRM does. The game lets dust frames' scale compound every tick (AddScale AFTER,
       x40), which overflows to infinity, and 0 * inf in a full transform would be NaN. */
    (void)o;
    p[0] = world[3][0]; p[1] = world[3][1]; p[2] = world[3][2];
    m_xform(p, p, c->view);
    if (!(p[0] == p[0] && p[1] == p[1] && p[2] == p[2])) return;
    if (GetEnvironmentVariableA("MMCDA_VKDEBUG", NULL, 0)) {
        static int seen[8][8], n;
        int sx = tw >= 128 ? 7 : tw / 16, sy = th >= 128 ? 7 : th / 16;
        if (tw == 32 && seen[1][1] < 3) {
            int x2, y2, opaque = 0;
            for (y2 = 0; y2 < th; y2++) for (x2 = 0; x2 < tw; x2++) if (t->surf->bits[y2 * t->surf->pitch + x2] != (BYTE)t->surf->ck_src.dwColorSpaceLowValue) opaque++;
            log_msg("vkr: dust tex %p: %d of %d pixels opaque, pal %p, first entries %08lX %08lX, gpu %p", t, opaque, tw * th,
                    t->surf->pal, t->surf->pal ? t->surf->pal->bgra[0] : 0, t->surf->pal ? t->surf->pal->bgra[1] : 0, t->gpu);
        }
        if (seen[sx & 7][sy & 7]++ < 3 && n++ < 60)
            log_msg("vkr: decal %p tex %dx%d bpp %d ck %d/%lX size %.2f x %.2f scale %lu origin %ld,%ld transp %lu col %08lX cam %.1f %.1f %.1f",
                    t, tw, th, t->surf->bpp, t->surf->has_ck, t->surf->ck_src.dwColorSpaceLowValue, t->decal_w, t->decal_h,
                    t->decal_scale, t->decal_x, t->decal_y, t->decal_transparent, t->decal_tcolor, p[0], p[1], p[2]);
    }
    if (g_xw.capture && !t->decal_scale && p[2] > c->n) {
        /* VR: a pixel-sized decal (its size on the monitor stays the same at any distance) gets
           the world size it has on the monitor now */
        float k = (c->r - c->l) / c->vp->w * p[2], kh = (c->t - c->b) / c->vp->h * p[2];
        xw_decal(t, world[3], tw * k, th * kh, t->decal_x * k, t->decal_y * kh);
    }
    if (p[2] <= c->n) { g_vkr_dec_behind++; return; }
    if (t->decal_scale) {           /* world-sized: decal_w x decal_h units */
        float W = t->decal_w, H = t->decal_h;
        float x0 = p[0] - (float)t->decal_x / tw * W, y0 = p[1] + (float)t->decal_y / th * H;
        q[0][0] = x0;     q[0][1] = y0;     q[1][0] = x0 + W; q[1][1] = y0;
        q[2][0] = x0 + W; q[2][1] = y0 - H; q[3][0] = x0;     q[3][1] = y0 - H;
    } else {                        /* pixel-sized: the texture's own size on the device */
        float k = (c->r - c->l) / c->vp->w * p[2], kh = (c->t - c->b) / c->vp->h * p[2];
        float x0 = p[0] - t->decal_x * k, y0 = p[1] + t->decal_y * kh;
        q[0][0] = x0;          q[0][1] = y0;           q[1][0] = x0 + tw * k; q[1][1] = y0;
        q[2][0] = x0 + tw * k; q[2][1] = y0 - th * kh; q[3][0] = x0;          q[3][1] = y0 - th * kh;
    }
    {   /* a camera-facing square standing on the ground is half inside it: pull it towards
           the camera by half its size for the depth test (the dust puffs sit at the wheels) */
        float half = (q[1][0] - q[0][0]) * 0.5f, zq = p[2] - (half > 0 ? half : -half), k;
        if (zq < c->n * 1.01f) zq = c->n * 1.01f;
        k = zq / p[2];   /* scale the corners so the size on screen stays the same */
        for (i = 0; i < 4; i++) { q[i][0] *= k; q[i][1] *= k; q[i][2] = zq; }
    }
    b = vr_target(c->vp, t, c->fog, c->fog_col, 0);
    if (!(v = vr_alloc(6))) return;
    for (i = 0; i < 6; i++) {
        vr_clip(c, q[order[i]], v[i].p);
        v[i].uv[0] = uv[order[i]][0]; v[i].uv[1] = uv[order[i]][1];
        v[i].col = 0xFFFFFFFF;
        v[i].fog = vr_fogp(c, p);
    }
    b->count += 6;
}

static void vr_draw_frame(rctx *c, vframe *f, MAT parent, int depth)
{
    MAT w;
    int i;
    if (depth > 64) return;
    g_vkr_frames_seen++;
    m_mul(w, f->m, parent);
    for (i = 0; i < f->visuals.n; i++) {
        vrmobj *v = f->visuals.p[i];
        switch (v->kind) {
        case RK_MESHBUILDER: vr_draw_mesh(c, (vmb *)v, w); break;
        case RK_TEXTURE: vr_draw_decal(c, (vtex *)v, w); break;
        case RK_FRAME: vr_draw_frame(c, (vframe *)v, w, depth + 1); break;   /* frame used as a visual */
        default: break;
        }
    }
    for (i = 0; i < f->kids.n; i++) vr_draw_frame(c, (vframe *)f->kids.p[i], w, depth + 1);
}

static void vr_dump_tree(vframe *f, MAT parent, int d)
{
    MAT w;
    int i;
    m_mul(w, f->m, parent);
    if (d < 6)
        log_msg("vkr: %*sframe %p '%s' vis %d kids %d local t(%.1f %.1f %.1f) diag(%.2f %.2f %.2f) world t(%.1f %.1f %.1f)",
                d * 2, "", f, f->o.name, f->visuals.n, f->kids.n, f->m[3][0], f->m[3][1], f->m[3][2],
                f->m[0][0], f->m[1][1], f->m[2][2], w[3][0], w[3][1], w[3][2]);
    for (i = 0; i < f->kids.n && i < 12; i++) vr_dump_tree((vframe *)f->kids.p[i], w, d + 1);
}
static int g_vkr_renders;
static int vr_race_intro(void);   /* mmcda.c: RACE_INTRO */
/* debug (MMCDA_PERF): ms per frame in each stage, averaged */
static double g_perf_render, g_perf_record, g_perf_tex, g_perf_vcopy, g_perf_upbytes, g_perf_verts, g_perf_batches;
static void vr_on_render_body(vrmvp *vp, vframe *scene);
static void vr_on_render(vrmvp *vp, vframe *scene)
{
    double t0 = now_ms_qpc();
    vr_on_render_body(vp, scene);
    g_perf_render += now_ms_qpc() - t0;
}
static void vr_on_render_body(vrmvp *vp, vframe *scene)
{
    vrmvp intro;
    g_vkr_renders++;
    if (GetEnvironmentVariableA("MMCDA_VKDEBUG", NULL, 0) && vp->w == 320) {
        static int logged;
        if (logged++ % 300 == 0) {
            float l, r, b, t;
            vrmvp_plane(vp, &l, &r, &b, &t);
            log_msg("vkr: menu vp %lux%lu plane %d raw %.3f %.3f %.3f %.3f field %.3f front %.2f -> %.3f %.3f %.3f %.3f",
                    vp->w, vp->h, vp->has_plane, vp->pl, vp->pr, vp->pb, vp->pt, vp->field, vp->front, l, r, b, t);
        }
    }
    if (vr_race_intro() && vp->w * 3 > vp->h * 4 + 4) {
        /* the race intro's backdrop is laid out for 4:3: draw it in the middle 4:3 */
        {
            static int logged;
            if (logged++ < 3) {
                float l, r, b, t;
                MAT cw;
                vrmvp_plane(vp, &l, &r, &b, &t);
                vframe_world(vp->camera, cw);
                log_msg("vkr: intro vp %ld,%ld %lux%lu plane %d raw %.3f %.3f %.3f %.3f field %.3f front %.2f -> %.3f %.3f %.3f %.3f cam pos %.1f %.1f %.1f dir %.2f %.2f %.2f",
                        vp->x, vp->y, vp->w, vp->h, vp->has_plane, vp->pl, vp->pr, vp->pb, vp->pt, vp->field, vp->front,
                        l, r, b, t, cw[3][0], cw[3][1], cw[3][2], cw[2][0], cw[2][1], cw[2][2]);
            }
        }
        /* the game lays the backdrop out to fill the real (16:9) view: keep that framing
           (planes from the full viewport, no uniform scaling) and fit it into the 4:3 area,
           as the menu does at 320x240 */
        /* framed as on the original race display, 320x200 shown at 4:3 (the CRT stretched
           it): the intro's 3D items are placed for that view */
        float l = -vp->field, r = vp->field, b = -vp->field * 200.0f / 320.0f, t = vp->field * 200.0f / 320.0f;
        if (vp->has_plane) { l = vp->pl / vp->front; r = vp->pr / vp->front; t = (r - l) * 0.5f * 200.0f / 320.0f; b = -t; }
        intro = *vp;
        intro.w = vp->h * 4 / 3;
        intro.x = vp->x + (LONG)(vp->w - intro.w) / 2;
        intro.has_plane = 1; intro.uniform = 0;
        intro.pl = l * intro.front; intro.pr = r * intro.front; intro.pb = b * intro.front; intro.pt = t * intro.front;
        vp = &intro;
    }
    vr_snapshot_under(vp);
    rctx c;
    MAT cw, id;
    vframe *root;
    if (!scene || !vp->camera || !vp->w || !vp->h) return;
    memset(&c, 0, sizeof c);
    c.vp = vp;
    vframe_world(vp->camera, cw);
    m_inv(c.view, cw);
    {
        static int once;
        if (GetEnvironmentVariableA("MMCDA_VKDEBUG", NULL, 0) && once++ % 300 == 0) {
            vframe *p;
            int d = 0;
            log_msg("vkr: camera world [%.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f %.2f] field %.3f front %.2f back %.2f",
                    cw[0][0], cw[0][1], cw[0][2], cw[1][0], cw[1][1], cw[1][2], cw[2][0], cw[2][1], cw[2][2], cw[3][0], cw[3][1], cw[3][2],
                    vp->field, vp->front, vp->back);
            { MAT id; m_ident(id); vr_dump_tree(vr_scene_of(scene), id, 0); }
            for (p = vp->camera; p; p = p->parent, d++)
                log_msg("vkr:   cam chain %d: %p local pos %.2f %.2f %.2f z-row %.2f %.2f %.2f", d, p, p->m[3][0], p->m[3][1], p->m[3][2], p->m[2][0], p->m[2][1], p->m[2][2]);
        }
    }
    vrmvp_plane(vp, &c.l, &c.r, &c.b, &c.t);
    if (g_fill_aspect > 0.0f) {   /* winmode.h: the race picture is stretched to the window, so the view
                                     takes the window's shape. The reference is a 4:3 window: as wide
                                     as the game's view and 3/4 of that high (more above and below the
                                     car than the game's own 16:9 crop). Wider windows keep that height
                                     and see more to the sides; narrower ones keep the width and see
                                     more above and below. */
        float a = g_fill_aspect, w = (c.r - c.l) * 0.5f, mh = (c.l + c.r) * 0.5f, mv = (c.b + c.t) * 0.5f, hh = w * 0.75f;
        if (a >= 4.0f / 3.0f) w = hh * a; else hh = w / a;
        c.l = mh - w; c.r = mh + w; c.b = mv - hh; c.t = mv + hh;
    }
    c.n = vp->front > 0 ? vp->front : 0.01f;
    c.f = vp->back > c.n ? vp->back : c.n + 1;
    root = vr_scene_of(scene);
    if (root && root->fog_on) { c.fog = 1; c.fog_s = root->fog_start; c.fog_e = root->fog_end; c.fog_col = root->fog_color; }
    m_ident(id);
    vr_collect_lights(&c, root ? root : scene, id);
    {   /* scene is drawn with its parents' transform */
        MAT pw;
        vframe_world(scene->parent, pw);
        g_xw.capture = g_xr_capture && g_race_active && !vr_race_intro() && !g_xw.captured && vp->w >= 200;
        if (g_xw.capture) { memcpy(g_xr_cam, cw, sizeof g_xr_cam); g_xr_cam_ok = 1; }   /* VR camera views */
        vr_draw_frame(&c, scene, pw, 0);
        if (g_xw.capture) g_xw.captured = 1;
        g_xw.capture = 0;
    }
}

/* ---- present: 3D batches + the 2D layer ---- */
static void vr_end_frame(void)
{
    int i;
    for (i = 0; i < g_vkr.nb; i++) VRM_RELEASE(g_vkr.b[i].tex);
    g_vkr.nb = 0; g_vkr.nv = 0;
    for (i = 0; i < g_xw.nb; i++) VRM_RELEASE(g_xw.b[i].tex);
    for (i = 0; i < g_xw.nd; i++) VRM_RELEASE(g_xw.d[i].tex);
    g_xw.nb = g_xw.nv = g_xw.nd = 0; g_xw.captured = 0;
    g_vkr.have_under = 0;
}

/* called by vkp_present between acquire and submit; the overlay image already holds the 2D frame */
/* same state (pipeline, viewport, fog colour, texture): the batches can share one draw */
static int vr_batch_key_cmp(const rbatch *a, const rbatch *b)
{
    if (a->nodepth != b->nodepth) return a->nodepth - b->nodepth;
    if (a->cull != b->cull) return a->cull - b->cull;
    if (a->vx != b->vx) return a->vx < b->vx ? -1 : 1;
    if (a->vy != b->vy) return a->vy < b->vy ? -1 : 1;
    if (a->vw != b->vw) return a->vw < b->vw ? -1 : 1;
    if (a->vh != b->vh) return a->vh < b->vh ? -1 : 1;
    if (a->color != b->color) return a->color < b->color ? -1 : 1;
    if (a->tex != b->tex) return (UINT_PTR)a->tex < (UINT_PTR)b->tex ? -1 : 1;
    return 0;
}
static void vr_batch_scissor(const rbatch *b, VkRect2D *sc, int dx, int dy, double kx, double ky)
{
    sc->offset.x = dx + (int)(b->vx * kx); sc->offset.y = dy + (int)(b->vy * ky);
    sc->extent.width = (uint32_t)(b->vw * kx + 0.5); sc->extent.height = (uint32_t)(b->vh * ky + 0.5);
    if (sc->offset.x < 0) sc->offset.x = 0;
    if (sc->offset.y < 0) sc->offset.y = 0;
    if (sc->offset.x + sc->extent.width > g_vk.extent.width) sc->extent.width = g_vk.extent.width - sc->offset.x;
    if (sc->offset.y + sc->extent.height > g_vk.extent.height) sc->extent.height = g_vk.extent.height - sc->offset.y;
}

static void vr_record_body(VkCommandBuffer cmd, uint32_t idx, int dx, int dy, int dw, int dh, int mode_w, int mode_h);
static void vr_record(VkCommandBuffer cmd, uint32_t idx, int dx, int dy, int dw, int dh, int mode_w, int mode_h)
{
    double t0 = now_ms_qpc();
    vr_record_body(cmd, idx, dx, dy, dw, dh, mode_w, mode_h);
    g_perf_record += now_ms_qpc() - t0;
}
static void vr_record_body(VkCommandBuffer cmd, uint32_t idx, int dx, int dy, int dw, int dh, int mode_w, int mode_h)
{
    VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    VkClearValue cv[2];
    VkDeviceSize zero = 0;
    double kx = (double)dw / mode_w, ky = (double)dh / mode_h;
    int i, n2d, hud_even = g_pic_hud;     /* (the option can change at any moment) */
    rvert *ov;
    /* texture uploads first (outside the render pass) */
    g_vkr.up_used = 0;
    if (!g_vkr.white.set &&
        vr_image(1, 1, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                 VK_IMAGE_ASPECT_COLOR_BIT, &g_vkr.white.img, &g_vkr.white.mem, &g_vkr.white.view)) {
        g_vkr.white.w = g_vkr.white.h = 1;
        *(DWORD *)g_vkr.up_ptr = 0xFFFFFFFF;
        g_vkr.up_used = 16;
        vr_upload(cmd, &g_vkr.white, 0);
        vr_set_texture_desc(&g_vkr.white, g_vkr.smp[0]);
    }
    {
        double t0 = now_ms_qpc();
        size_t up0 = g_vkr.up_used;
        for (i = 0; i < g_vkr.nb; i++) if (!g_vkr.b[i].clear) vr_texture(cmd, g_vkr.b[i].tex, g_vkr.v + g_vkr.b[i].first, g_vkr.b[i].count);
        g_perf_tex += now_ms_qpc() - t0; g_perf_upbytes += g_vkr.up_used - up0;
    }
    vr_use_sampler(&g_vkr.overlay, hud_even ? SMP_LINEAR : 0);
    vr_use_sampler(&g_vkr.underlay, hud_even ? SMP_LINEAR : 0);
    /* the 2D layer: a quad over the whole game picture */
    n2d = g_vkr.nv;
    if ((ov = vr_alloc(6))) {
        static const float q[6][4] = { { -1, -1, 0, 0 }, { 1, -1, 1, 0 }, { 1, 1, 1, 1 }, { -1, -1, 0, 0 }, { 1, 1, 1, 1 }, { -1, 1, 0, 1 } };
        for (i = 0; i < 6; i++) {
            ov[i].p[0] = q[i][0]; ov[i].p[1] = q[i][1]; ov[i].p[2] = 0; ov[i].p[3] = 1;
            ov[i].uv[0] = q[i][2]; ov[i].uv[1] = q[i][3];
            ov[i].col = 0xFFFFFFFF; ov[i].fog = 1;
        }
    }
    {   /* Merge: nothing in the game blends (transparency is alpha-tested) and everything is
           depth-tested, so draw order does not matter. Batches with the same texture and state
           become one indexed draw (vertex numbers listed group by group). ~4500 batches -> a few
           hundred draws. */
        double t0 = now_ms_qpc();
        DWORD *ib = (DWORD *)g_vkr.ib_ptr;
        int nd = 0, j, out = 0;
        memcpy(g_vkr.vb_ptr, g_vkr.v, g_vkr.nv * sizeof(rvert));   /* vertices stay in place */
        if (g_vkr.cord < g_vkr.nb) {
            g_vkr.cord = g_vkr.nb + 256;
            g_vkr.ord = (int *)realloc(g_vkr.ord, g_vkr.cord * sizeof(int));
            g_vkr.md = (rmerged *)realloc(g_vkr.md, g_vkr.cord * sizeof(rmerged));
        }
        /* group with a hash table (one pass) */
        {
            enum { HB = 2048 };
            static int head[HB], tail[HB], gfirst[HB], ngr;
            static int slot_of[HB];
            int *next = g_vkr.ord;               /* per batch: next batch in the same group */
            int gi, h;
            for (h = 0; h < ngr; h++) head[slot_of[h]] = -1;
            if (!ngr) for (h = 0; h < HB; h++) head[h] = -1;
            ngr = 0;
            for (i = 0; i < g_vkr.nb; i++) {
                rbatch *bb = &g_vkr.b[i];
                DWORD k;
                if (bb->clear || !bb->count) continue;
                k = (DWORD)(UINT_PTR)bb->tex * 2654435761u ^ (DWORD)bb->vx * 31 ^ (DWORD)bb->vy * 131 ^ (DWORD)bb->vw * 7 ^
                    (DWORD)bb->vh * 17 ^ bb->color * 3 ^ (DWORD)bb->cull * 0x9E37 ^ (DWORD)bb->nodepth * 0x7F4A;
                for (h = (k ^ (k >> 15)) & (HB - 1); head[h] >= 0 && vr_batch_key_cmp(&g_vkr.b[head[h]], bb); h = (h + 1) & (HB - 1)) ;
                if (head[h] < 0) {
                    if (ngr >= HB / 2) continue;     /* (never: far fewer distinct states) */
                    head[h] = tail[h] = i; slot_of[ngr] = h; gfirst[ngr++] = i;
                } else { next[tail[h]] = i; tail[h] = i; }
                next[i] = -1;
                nd++;
            }
            /* groups stay in the order the game first drew them: surfaces that overlap at the same
               depth (road edges, kerbs) resolve as in the original, where the later one wins */
            g_vkr.nmd = 0;
            for (gi = 0; gi < ngr; gi++) {
                int bi = gfirst[gi];
                g_vkr.md[g_vkr.nmd].b = &g_vkr.b[bi]; g_vkr.md[g_vkr.nmd].first = out; g_vkr.md[g_vkr.nmd].count = 0;
                for (; bi >= 0; bi = next[bi]) {
                    rbatch *bb = &g_vkr.b[bi];
                    int v0 = bb->first, c, n = bb->count;
                    DWORD *dst = ib + out;
                    for (c = 0; c < n; c++) dst[c] = v0 + c;
                    out += n; g_vkr.md[g_vkr.nmd].count += n;
                }
                g_vkr.nmd++;
            }
            (void)j;
        }
        g_perf_vcopy += now_ms_qpc() - t0; g_perf_verts += g_vkr.nv; g_perf_batches += g_vkr.nmd;
    }
    cv[0].color.float32[0] = cv[0].color.float32[1] = cv[0].color.float32[2] = 0; cv[0].color.float32[3] = 1;
    {
        static int dbg = -1, frames;
        if (dbg < 0) dbg = GetEnvironmentVariableA("MMCDA_VKDEBUG", NULL, 0) != 0;
        if (dbg) { cv[0].color.float32[0] = 1; cv[0].color.float32[2] = 1; }   /* magenta: shows what is not drawn */
        if (dbg && ++frames % 60 == 1) {
            int nc = 0, nd = 0, tris = 0;
            for (i = 0; i < g_vkr.nb; i++) { if (g_vkr.b[i].clear) nc++; else { nd++; tris += g_vkr.b[i].count / 3; } }
            log_msg("vkr: frame %d: %d clears, %d batches, %d triangles, renders %d, 2D %dx%d, frames %d decals %d (%d behind)",
                    frames, nc, nd, tris, g_vkr_renders, mode_w, mode_h, g_vkr_frames_seen, g_vkr_dec_seen, g_vkr_dec_behind);
            g_vkr_renders = 0;
            g_vkr_frames_seen = g_vkr_dec_seen = g_vkr_dec_behind = 0;
            for (i = 0; i < g_vkr.nb && i < 40; i += 8) {
                rbatch *b = &g_vkr.b[i];
                if (b->clear || !b->count) continue;
                {
                    rvert *v = &g_vkr.v[b->first];
                    log_msg("vkr:  batch %d tex %p %dx%d vp %ld,%ld %ldx%ld v0 (%.2f %.2f %.2f %.2f) uv %.2f,%.2f col %08lX",
                            i, b->tex, b->tex && b->tex->surf ? b->tex->surf->w : 0, b->tex && b->tex->surf ? b->tex->surf->h : 0,
                            b->vx, b->vy, b->vw, b->vh, v->p[0], v->p[1], v->p[2], v->p[3], v->uv[0], v->uv[1], v->col);
                }
            }
        }
    }
    cv[1].depthStencil.depth = 1; cv[1].depthStencil.stencil = 0;
    rb.renderPass = g_vkr.pass; rb.framebuffer = g_vkr.fb[idx];
    rb.renderArea.extent = g_vk.extent;
    rb.clearValueCount = 2; rb.pClearValues = cv;
    vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindVertexBuffers(cmd, 0, 1, &g_vkr.vb, &zero);
    vkCmdBindIndexBuffer(cmd, g_vkr.ib, 0, VK_INDEX_TYPE_UINT32);
    /* clears first (every viewport), then the 2D underlay, then the merged 3D draws */
    for (i = 0; i < g_vkr.nb; i++) {
        rbatch *b = &g_vkr.b[i];
        VkRect2D sc;
        VkClearAttachment ca[2];
        VkClearRect cr;
        if (!b->clear) continue;
        vr_batch_scissor(b, &sc, dx, dy, kx, ky);
        ca[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ca[0].colorAttachment = 0;
        ca[0].clearValue.color.float32[0] = ((b->color >> 16) & 255) / 255.f;
        ca[0].clearValue.color.float32[1] = ((b->color >> 8) & 255) / 255.f;
        ca[0].clearValue.color.float32[2] = (b->color & 255) / 255.f;
        ca[0].clearValue.color.float32[3] = 1;
        ca[1].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; ca[1].clearValue.depthStencil.depth = 1;
        cr.rect = sc; cr.baseArrayLayer = 0; cr.layerCount = 1;
        if (sc.extent.width && sc.extent.height) vkCmdClearAttachments(cmd, 2, ca, 1, &cr);
    }
    if (g_vk.use_under && g_vkr.underlay.set && ov) {
        /* the 2D that was there before the 3D (e.g. the menu background), after the clears */
        VkViewport uv = { (float)dx, (float)dy, (float)dw, (float)dh, 0, 1 };
        VkRect2D us = { { dx, dy }, { (uint32_t)dw, (uint32_t)dh } };
        float fogc[4] = { hud_even ? (float)mode_w : 0, hud_even ? (float)mode_h : 0, 0, 1 };
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, hud_even ? g_vkr.pipe_hud : g_vkr.pipe2d);
        vkCmdSetViewport(cmd, 0, 1, &uv);
        vkCmdSetScissor(cmd, 0, 1, &us);
        vkCmdPushConstants(cmd, g_vkr.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, fogc);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vkr.layout, 0, 1, &g_vkr.underlay.set, 0, NULL);
        vkCmdDraw(cmd, 6, 1, n2d, 0);
    }
    {   /* the merged draws, re-binding only what changes */
        VkPipeline cur_pipe = VK_NULL_HANDLE;
        VkDescriptorSet cur_set = VK_NULL_HANDLE;
        rbatch *cur_vp = NULL;
        DWORD cur_col = 0;
        int have_col = 0;
        for (i = 0; i < g_vkr.nmd; i++) {
            rbatch *b = g_vkr.md[i].b;
            VkRect2D sc;
            VkPipeline pp = b->nodepth ? g_vkr.pipe2d : b->cull ? g_vkr.pipe3d_cull : g_vkr.pipe3d;
            vkt *k = (b->tex && b->tex->gpu && ((vkt *)b->tex->gpu)->set) ? (vkt *)b->tex->gpu : &g_vkr.white;
            vr_batch_scissor(b, &sc, dx, dy, kx, ky);
            if (!sc.extent.width || !sc.extent.height) continue;
            if (pp != cur_pipe) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pp);
                cur_pipe = pp; cur_vp = NULL; have_col = 0; cur_set = VK_NULL_HANDLE;
            }
            if (!cur_vp || cur_vp->vx != b->vx || cur_vp->vy != b->vy || cur_vp->vw != b->vw || cur_vp->vh != b->vh) {
                VkViewport vpt;
                vpt.x = (float)(dx + b->vx * kx); vpt.y = (float)(dy + b->vy * ky);
                vpt.width = (float)(b->vw * kx); vpt.height = (float)(b->vh * ky);
                vpt.minDepth = 0; vpt.maxDepth = 1;
                vkCmdSetViewport(cmd, 0, 1, &vpt);
                vkCmdSetScissor(cmd, 0, 1, &sc);
                cur_vp = b;
            }
            if (!have_col || cur_col != b->color) {
                float fogc[4] = { ((b->color >> 16) & 255) / 255.f, ((b->color >> 8) & 255) / 255.f, (b->color & 255) / 255.f, 1 };
                vkCmdPushConstants(cmd, g_vkr.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, fogc);
                cur_col = b->color; have_col = 1;
            }
            if (k->set != cur_set) {
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vkr.layout, 0, 1, &k->set, 0, NULL);
                cur_set = k->set;
            }
            vkCmdDrawIndexed(cmd, g_vkr.md[i].count, 1, g_vkr.md[i].first, 0, 0);
        }
    }
    if (ov && g_vkr.overlay.set) {
        VkViewport vpt = { (float)dx, (float)dy, (float)dw, (float)dh, 0, 1 };
        VkRect2D sc = { { dx, dy }, { (uint32_t)dw, (uint32_t)dh } };
        float fogc[4] = { hud_even ? (float)mode_w : 0, hud_even ? (float)mode_h : 0, 0, 1 };
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, hud_even ? g_vkr.pipe_hud : g_vkr.pipe2d);
        vkCmdSetViewport(cmd, 0, 1, &vpt);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdPushConstants(cmd, g_vkr.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, fogc);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vkr.layout, 0, 1, &g_vkr.overlay.set, 0, NULL);
        vkCmdDraw(cmd, 6, 1, n2d, 0);
    }
    vkCmdEndRenderPass(cmd);
}

/* untextured triangles in world space (the controllers), added to the world copy */
/* a texture of our own (BGRA pixels, kept): the VR controller models */
static vtex *vr_xr_make_tex(BYTE *bgra, int w, int h)
{
    vsurf *s = (vsurf *)calloc(1, sizeof *s);
    vtex *t = (vtex *)calloc(1, sizeof *t);
    int i;
    if (!s || !t) { free(s); free(t); return NULL; }
    for (i = 0; i < w * h; i++) bgra[i * 4 + 3] = 255;   /* opaque */
    s->w = w; s->h = h; s->bpp = 32; s->pitch = w * 4; s->bits = bgra; s->gen = 1;
    t->o.ref = 1 << 30;            /* never freed */
    t->surf = s; t->smooth = 1;
    return t;
}

/* textured triangles (the controller models): world positions, texture coordinates, colours */
static void vr_xr_add_tex(const float (*xyz)[3], const float (*uv)[2], const DWORD *col, int n, vtex *tex)
{
    rvert *v = xw_alloc(n, tex, 0);
    int i;
    if (!v) return;
    for (i = 0; i < n; i++) {
        v[i].p[0] = xyz[i][0]; v[i].p[1] = xyz[i][1]; v[i].p[2] = xyz[i][2]; v[i].p[3] = 1;
        v[i].uv[0] = uv[i][0]; v[i].uv[1] = uv[i][1]; v[i].col = col[i]; v[i].fog = 1;
    }
}

static void vr_xr_add(const float (*xyz)[3], const DWORD *col, int n)
{
    rvert *v = xw_alloc(n, NULL, 0);
    int i;
    if (!v) return;
    for (i = 0; i < n; i++) {
        v[i].p[0] = xyz[i][0]; v[i].p[1] = xyz[i][1]; v[i].p[2] = xyz[i][2]; v[i].p[3] = 1;
        v[i].uv[0] = v[i].uv[1] = 0; v[i].col = col[i]; v[i].fog = 1;
    }
}

/* ---- VR (vrxr.h): drawing the world copy for one eye ---- */
static VkPipeline xw_pipeline(int cull)
{
    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule vs, ps;
    VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
                                              { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
    VkVertexInputBindingDescription vb = { 0, sizeof(rvert), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[4] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 }, { 1, 0, VK_FORMAT_R32G32_SFLOAT, 16 },
        { 2, 0, VK_FORMAT_B8G8R8A8_UNORM, 24 }, { 3, 0, VK_FORMAT_R32_SFLOAT, 28 } };
    VkPipelineVertexInputStateCreateInfo vis = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ias = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState cba = { 0 };
    VkPipelineColorBlendStateCreateInfo cbs = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dys = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkGraphicsPipelineCreateInfo pci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipeline p = 0;
    char v[8] = "";
    smi.codeSize = sizeof k_vs_vr_spv; smi.pCode = k_vs_vr_spv;
    vkCreateShaderModule(g_vk.dev, &smi, NULL, &vs);
    smi.codeSize = sizeof k_ps_spv; smi.pCode = k_ps_spv;
    vkCreateShaderModule(g_vk.dev, &smi, NULL, &ps);
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = ps; st[1].pName = "main";
    vis.vertexBindingDescriptionCount = 1; vis.pVertexBindingDescriptions = &vb;
    vis.vertexAttributeDescriptionCount = 4; vis.pVertexAttributeDescriptions = va;
    ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vps.viewportCount = 1; vps.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = cull ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    /* the world is mirrored once (the game is left-handed, OpenXR right-handed) and the
       projection flips y: the same winding as the monitor's pass. MMCDA_VRCCW=1 flips it. */
    rs.frontFace = GetEnvironmentVariableA("MMCDA_VRCCW", v, sizeof v) && atoi(v) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ds.depthTestEnable = 1; ds.depthWriteEnable = 1; ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    cba.colorWriteMask = 0xF;
    cbs.attachmentCount = 1; cbs.pAttachments = &cba;
    dys.dynamicStateCount = 2; dys.pDynamicStates = dyn;
    pci.stageCount = 2; pci.pStages = st;
    pci.pVertexInputState = &vis; pci.pInputAssemblyState = &ias; pci.pViewportState = &vps;
    pci.pRasterizationState = &rs; pci.pMultisampleState = &ms; pci.pDepthStencilState = &ds;
    pci.pColorBlendState = &cbs; pci.pDynamicState = &dys;
    pci.layout = g_xw.layout; pci.renderPass = g_xw.pass;
    if (vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pci, NULL, &p) != VK_SUCCESS) log_msg("vr: pipeline failed");
    return p;
}

/* the eyes' render pass (colour: the UNORM view of the eye image; depth), layout, pipelines */
static VkRenderPass vr_xr_init(VkFormat color)
{
    VkAttachmentDescription at[2] = { 0 };
    VkAttachmentReference cr = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, dr = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp = { 0 };
    VkSubpassDependency dep = { 0 };
    VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    VkPushConstantRange pcr[2] = { { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 }, { VK_SHADER_STAGE_VERTEX_BIT, 16, 64 } };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    if (g_xw.ok) return g_xw.pass;
    if (!g_vkr.ok) return VK_NULL_HANDLE;
    at[0].format = color; at[0].samples = VK_SAMPLE_COUNT_1_BIT;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    at[1] = at[0];
    at[1].format = VK_FORMAT_D32_SFLOAT; at[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = &dr;
    dep.srcSubpass = VK_SUBPASS_EXTERNAL; dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dep.dstStageMask = dep.srcStageMask;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    rpi.attachmentCount = 2; rpi.pAttachments = at; rpi.subpassCount = 1; rpi.pSubpasses = &sp;
    rpi.dependencyCount = 1; rpi.pDependencies = &dep;
    if (vkCreateRenderPass(g_vk.dev, &rpi, NULL, &g_xw.pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    pli.setLayoutCount = 1; pli.pSetLayouts = &g_vkr.dsl;
    pli.pushConstantRangeCount = 2; pli.pPushConstantRanges = pcr;
    if (vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &g_xw.layout) != VK_SUCCESS) return VK_NULL_HANDLE;
    g_xw.pipe = xw_pipeline(0);
    g_xw.pipe_cull = xw_pipeline(1);
    if (!vr_buffer(XW_VB_SIZE, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &g_xw.vb, &g_xw.vb_mem, &g_xw.vb_ptr)) return VK_NULL_HANDLE;
    if (!vr_buffer(XW_VB_SIZE / sizeof(rvert) * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &g_xw.ib, &g_xw.ib_mem, &g_xw.ib_ptr)) return VK_NULL_HANDLE;
    g_xw.ok = 1;
    log_msg("vr: world renderer ready");
    return g_xw.pass;
}

/* Once a frame, before the eyes (outside a render pass): textures up to date, decals turned
   to face the head (head: world position; up: world up), vertices and grouped indices into
   the GPU buffers. Returns the number of draws (0 = nothing captured). */
static int vr_xr_prepare(VkCommandBuffer cmd, const float head[3])
{
    int i, j, n0;
    DWORD *ib;
    int out = 0;
    if (!g_xw.ok || !g_xw.nv) return 0;
    for (i = 0; i < g_xw.nb; i++) vr_texture(cmd, g_xw.b[i].tex, g_xw.v + g_xw.b[i].first, g_xw.b[i].count);
    n0 = g_xw.nv;
    for (i = 0; i < g_xw.nd; i++) {            /* decals: upright quads facing the head */
        xwd *d = &g_xw.d[i];
        float dir[3] = { d->pos[0] - head[0], 0, d->pos[2] - head[2] }, rt[3], l, c[4][3];
        float full[3] = { d->pos[0] - head[0], d->pos[1] - head[1], d->pos[2] - head[2] }, fl, n[3], dn[3], dl;
        static const int order[6] = { 0, 1, 2, 0, 2, 3 };
        static const float uv[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
        rvert *v;
        int k;
        vr_texture(cmd, d->tex, NULL, 0);
        l = sqrtf(dir[0] * dir[0] + dir[2] * dir[2]);
        fl = sqrtf(full[0] * full[0] + full[1] * full[1] + full[2] * full[2]);
        if (fl < 1e-3f) continue;
        if (l < 1e-3f) { rt[0] = 1; rt[1] = 0; rt[2] = 0; }      /* straight below: any across */
        else { rt[0] = dir[2] / l; rt[1] = 0; rt[2] = -dir[0] / l; }   /* horizontal, across the line of sight */
        n[0] = full[0] / fl; n[1] = full[1] / fl; n[2] = full[2] / fl;
        /* the sprite's down axis: world down (+y) tipped back to face the head, as the flat game's
           sprites face the screen (upright ones looked edge-on from above) */
        dn[0] = -n[0] * n[1]; dn[1] = 1 - n[1] * n[1]; dn[2] = -n[2] * n[1];
        dl = sqrtf(dn[0] * dn[0] + dn[1] * dn[1] + dn[2] * dn[2]);
        if (dl < 1e-3f) { dn[0] = -rt[2]; dn[1] = 0; dn[2] = rt[0]; }   /* looking straight down */
        else { dn[0] /= dl; dn[1] /= dl; dn[2] /= dl; }
        for (k = 0; k < 4; k++) {
            float x = (k == 1 || k == 2) ? d->w - d->ox : -d->ox, y = (k >= 2) ? d->oy - d->h : d->oy;
            /* pulled towards the head by half its width (it stands half inside the ground) */
            c[k][0] = d->pos[0] + rt[0] * x + dn[0] * y - n[0] * d->w * 0.5f;
            c[k][1] = d->pos[1] + dn[1] * y - n[1] * d->w * 0.5f;
            c[k][2] = d->pos[2] + rt[2] * x + dn[2] * y - n[2] * d->w * 0.5f;
        }
        if (!(v = xw_alloc(6, d->tex, 0))) break;
        for (k = 0; k < 6; k++) {
            v[k].p[0] = c[order[k]][0]; v[k].p[1] = c[order[k]][1]; v[k].p[2] = c[order[k]][2]; v[k].p[3] = 1;
            v[k].uv[0] = uv[order[k]][0]; v[k].uv[1] = uv[order[k]][1];
            v[k].col = 0xFFFFFFFF; v[k].fog = 1;
        }
    }
    (void)n0;
    memcpy(g_xw.vb_ptr, g_xw.v, g_xw.nv * sizeof(rvert));
    /* group the batches by texture and culling into indexed draws */
    ib = (DWORD *)g_xw.ib_ptr;
    g_xw.ndraw = 0;
    for (i = 0; i < g_xw.nb; i++) {
        xwb *b = &g_xw.b[i];
        int g = -1;
        if (!b->count) continue;
        for (j = 0; j < g_xw.ndraw; j++) if (g_xw.draw[j].tex == b->tex && g_xw.draw[j].cull == b->cull) { g = j; break; }
        if (g < 0) {
            if (g_xw.ndraw >= 1024) continue;
            g = g_xw.ndraw++;
            g_xw.draw[g].tex = b->tex; g_xw.draw[g].cull = b->cull; g_xw.draw[g].first = 0; g_xw.draw[g].count = 0;
        }
        b->first = b->first;      /* (kept) */
        g_xw.draw[g].count += b->count;
    }
    /* lay the groups out one after another */
    for (j = 0; j < g_xw.ndraw; j++) { g_xw.draw[j].first = out; out += g_xw.draw[j].count; g_xw.draw[j].count = 0; }
    for (i = 0; i < g_xw.nb; i++) {
        xwb *b = &g_xw.b[i];
        int c;
        if (!b->count) continue;
        for (j = 0; j < g_xw.ndraw; j++) if (g_xw.draw[j].tex == b->tex && g_xw.draw[j].cull == b->cull) break;
        if (j == g_xw.ndraw) continue;
        for (c = 0; c < b->count; c++) ib[g_xw.draw[j].first + g_xw.draw[j].count + c] = b->first + c;
        g_xw.draw[j].count += b->count;
    }
    return g_xw.ndraw;
}

/* one eye: render pass into fb (w x h), matrix m (column-major, world -> clip) */
static void vr_xr_eye(VkCommandBuffer cmd, VkFramebuffer fb, uint32_t w, uint32_t h, const float m[16])
{
    VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    VkClearValue cv[2];
    VkViewport vpt = { 0, 0, (float)w, (float)h, 0, 1 };
    VkRect2D sc = { { 0, 0 }, { w, h } };
    VkDeviceSize zero = 0;
    float fogc[4] = { 0, 0, 0, 1 };
    VkPipeline cur = VK_NULL_HANDLE;
    VkDescriptorSet cur_set = VK_NULL_HANDLE;
    int i;
    memset(cv, 0, sizeof cv);                 /* transparent: the layers behind show through */
    cv[1].depthStencil.depth = 1;
    rb.renderPass = g_xw.pass; rb.framebuffer = fb;
    rb.renderArea.extent.width = w; rb.renderArea.extent.height = h;
    rb.clearValueCount = 2; rb.pClearValues = cv;
    vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdSetViewport(cmd, 0, 1, &vpt);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindVertexBuffers(cmd, 0, 1, &g_xw.vb, &zero);
    vkCmdBindIndexBuffer(cmd, g_xw.ib, 0, VK_INDEX_TYPE_UINT32);
    for (i = 0; i < g_xw.ndraw; i++) {
        VkPipeline pp = g_xw.draw[i].cull ? g_xw.pipe_cull : g_xw.pipe;
        vtex *t = g_xw.draw[i].tex;
        vkt *k = (t && t->gpu && ((vkt *)t->gpu)->set) ? (vkt *)t->gpu : &g_vkr.white;
        if (pp != cur) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pp);
            vkCmdPushConstants(cmd, g_xw.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, fogc);
            vkCmdPushConstants(cmd, g_xw.layout, VK_SHADER_STAGE_VERTEX_BIT, 16, 64, m);
            cur = pp; cur_set = VK_NULL_HANDLE;
        }
        if (k->set != cur_set) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_xw.layout, 0, 1, &k->set, 0, NULL);
            cur_set = k->set;
        }
        vkCmdDrawIndexed(cmd, g_xw.draw[i].count, 1, g_xw.draw[i].first, 0, 0);
    }
    vkCmdEndRenderPass(cmd);
}

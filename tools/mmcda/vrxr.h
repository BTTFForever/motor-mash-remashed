/* vrxr.h - in-game VR through OpenXR (phase 2), on top of the Vulkan renderer.
 *
 * Milestone 1: the game on a floating screen in the headset.
 *  - [vr] mode = 1 (or MMCDA_VRMODE=1) turns it on; the Vulkan renderer must be in use.
 *  - The 32-bit game talks to the headset directly: openxr_loader.dll (32-bit, Khronos SDK)
 *    from the game folder, and the active 32-bit runtime (tested: Virtual Desktop's VDXR with a
 *    Quest 3).
 *  - XR_KHR_vulkan_enable2: the Vulkan instance and device are created through OpenXR
 *    (xrCreateVulkanInstanceKHR / xrCreateVulkanDeviceKHR) on the GPU the runtime names, so the
 *    compositor and the renderer share one device.
 *  - Each presented frame first waits for the headset (xrWaitFrame paces the game), then the
 *    finished game picture (the desktop swapchain image) is blitted into an OpenXR swapchain
 *    shown as a quad layer in the picture's shape (16:9 / 4:3), 1.5 m tall, 2.5 m ahead in the
 *    LOCAL space. The desktop window
 *    keeps showing the game as a mirror.
 */
#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#define XR_HUD_W 320
#define XR_HUD_H 240
#define XR_HUD_S 4      /* each HUD pixel sent as 4x4: the headset filters layers smooth, this keeps them sharp */
#define XRF_LOADER(X) X(xrGetInstanceProcAddr) X(xrEnumerateInstanceExtensionProperties) X(xrCreateInstance)
#define XRF_INST(X) \
    X(xrDestroyInstance) X(xrGetInstanceProperties) X(xrGetSystem) X(xrGetSystemProperties) \
    X(xrPollEvent) X(xrCreateSession) X(xrDestroySession) X(xrBeginSession) X(xrEndSession) \
    X(xrRequestExitSession) X(xrCreateReferenceSpace) X(xrEnumerateSwapchainFormats) \
    X(xrCreateSwapchain) X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage) \
    X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) \
    X(xrEnumerateViewConfigurationViews) X(xrResultToString) \
    X(xrCreateVulkanInstanceKHR) X(xrCreateVulkanDeviceKHR) X(xrGetVulkanGraphicsDevice2KHR) \
    X(xrGetVulkanGraphicsRequirements2KHR) \
    X(xrStringToPath) X(xrCreateActionSet) X(xrCreateAction) X(xrSuggestInteractionProfileBindings) \
    X(xrAttachSessionActionSets) X(xrSyncActions) X(xrGetActionStateFloat) X(xrGetActionStateBoolean) \
    X(xrGetActionStateVector2f) X(xrApplyHapticFeedback) X(xrStopHapticFeedback) \
    X(xrLocateViews) X(xrCreateActionSpace) X(xrLocateSpace) \
    X(xrEnumerateDisplayRefreshRatesFB) X(xrRequestDisplayRefreshRateFB)
#define X(f) static PFN_##f f;
XRF_LOADER(X) XRF_INST(X)
#undef X

static struct {
    int wanted, ok, failed;
    XrInstance inst;
    XrSystemId sys;
    XrSession session;
    XrSessionState state;
    int running;                        /* xrBeginSession done */
    XrSpace local;
    XrSwapchain screen;
    uint32_t screen_w, screen_h, nimg;
    int32_t rect_w, rect_h;             /* the part of the screen image in use (the picture's shape) */
    VkImage img[8];
    VkFormat fmt;
    int srgb;                           /* the screen is sRGB: copy the picture's bytes unchanged */
    VkImage mid;                        /* the picture scaled to the screen, in the same bytes */
    VkDeviceMemory mid_mem;
    VkFormat mid_fmt;
    int shot;                           /* vrshot.req: 1 = capture this frame, 2 = written to the buffer */
    int burst, burst_n; DWORD burst_next;   /* both sticks: 5 captures, 0.2 s apart, numbered */
    /* the frame in flight (between xr_frame_begin and xr_frame_end) */
    int in_frame, have_image;
    XrFrameState fs;
    uint32_t cur;
    /* Quest controllers: an action set read once a headset frame */
    XrActionSet aset;
    XrAction trig[2], grip[2], stick[2], stickc[2], btn_a, btn_b, btn_x, btn_y, menu, haptic[2], pose[2];
    XrSpace hand_space[2];
    XrPosef hand_pose[2];
    int hand_ok[2];
    float grip_val[2];
    struct { int on; float hand[3], hand_yaw, pos[3], yaw, size, dist; } grab;   /* table grab in progress */
    XrPath hand[2];
    int input_ok;
    /* milestone 2: the race as a tabletop diorama, drawn for each eye */
    struct {
        XrSwapchain sc;
        uint32_t w, h, n, cur;
        VkImage img[4];
        VkImageView view[4];
        VkFramebuffer fb[4];
        VkImage depth; VkDeviceMemory depth_mem; VkImageView depth_view;
    } eye[2];
    int eyes_ok, eyes_failed, have_eyes;
    VkBuffer eyeshot_buf; VkDeviceMemory eyeshot_mem; BYTE *eyeshot_ptr; int eyeshot;   /* vreye.bmp */
    XrView views[2];
    int views_ok;
    struct { float pos[3], yaw, size; } table;   /* the table in LOCAL space; size = metres across the map */
    int mode;                                     /* 0 tabletop, 1 at the game's race camera (g_view) */
    /* race HUD on the controllers: the game's HUD overlay (xr_hud_capture) -> a small swapchain */
    XrSwapchain hud;
    VkImage hud_img[8];
    uint32_t hud_nimg;
    VkBuffer hud_buf; VkDeviceMemory hud_mem; void *hud_buf_ptr;
    volatile LONG hud_seq; LONG hud_shown; int hud_w, hud_h, hud_ready, hud_on, hud_held; float hud_lift;
    float car_cm[5];                              /* camera views: how long a car looks (cm), per view */
    struct { int on; float dist, cm; } vscale;    /* both grips in a camera view: resizing it */
    float tmat[16];                               /* world (game units) -> LOCAL metres, this frame */
} g_xr;
static volatile int g_race_active;               /* interp.h */
static volatile int g_xr_capture;                /* vkrender.h: keep the race view's world copy */
static float g_xr_cam[16];                       /* vkrender.h: the race camera's world matrix this frame */
static volatile int g_xr_cam_ok;
static volatile int g_view;                      /* cams.h: the race camera (0 Original .. 4 TV) */
static PFN_vkCreateImageView vkCreateImageView;   /* vkrender.h loads these */
static PFN_vkCreateFramebuffer vkCreateFramebuffer;
static VkRenderPass vr_xr_init(VkFormat color);  /* vkrender.h */
static int vr_xr_prepare(VkCommandBuffer cmd, const float head[3]);
static void vr_xr_eye(VkCommandBuffer cmd, VkFramebuffer fb, uint32_t w, uint32_t h, const float m[16]);
static void vr_xr_add(const float (*xyz)[3], const DWORD *col, int n);   /* vkrender.h: untextured triangles */
static void xrm_start(void);                                            /* xrmodel.h: controller models */
struct vtex;
static struct vtex *vr_xr_make_tex(BYTE *bgra, int w, int h);
static void vr_xr_add_tex(const float (*xyz)[3], const float (*uv)[2], const DWORD *col, int n, struct vtex *tex);

/* the Quest controllers as a gamepad (SDL's layout), read by the pad thread (pad.h):
   axes 0/1 left stick (y down), 2/3 right stick, 4/5 left/right trigger; buttons 0 A, 1 B, 2 X,
   3 Y, 6 Start (left menu button), 7/8 stick clicks, 9/10 grips as shoulder buttons */
static volatile struct {
    LONG seq;
    int on;                             /* the session is focused and the actions are read */
    float axis[6];
    unsigned char button[26];
} g_xrpad;

static int xr_check(XrResult r, const char *what)
{
    if (XR_SUCCEEDED(r)) return 1;
    {
        char s[XR_MAX_RESULT_STRING_SIZE] = "?";
        if (xrResultToString && g_xr.inst) xrResultToString(g_xr.inst, r, s);
        log_msg("vr: %s failed: %s (%d)", what, s, (int)r);
    }
    return 0;
}

/* [vr] mode / MMCDA_VRMODE */
static int xr_wanted(void)
{
    static int w = -1;
    if (w < 0) {
        char path[MAX_PATH], v[16] = "";
        snprintf(path, sizeof path, "%smmcda.ini", g_home);
        w = GetPrivateProfileIntA("vr", "mode", 0, path) != 0;
        if (GetEnvironmentVariableA("MMCDA_VRMODE", v, sizeof v)) w = atoi(v) != 0;
    }
    return w;
}

/* Before the Vulkan instance: OpenXR instance and the headset system. 0 = no VR (the
   renderer carries on as normal). */
static int xr_init_instance(void)
{
    HMODULE lib;
    char path[MAX_PATH];
    const char *ext[2] = { XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME, NULL };
    int next = 1;
    XrInstanceCreateInfo ci = { XR_TYPE_INSTANCE_CREATE_INFO };
    XrSystemGetInfo sg = { XR_TYPE_SYSTEM_GET_INFO };
    XrInstanceProperties ip = { XR_TYPE_INSTANCE_PROPERTIES };
    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
    if (g_xr.ok) return 1;
    if (g_xr.failed || !xr_wanted()) return 0;
    g_xr.failed = 1;                            /* until it all works */
    snprintf(path, sizeof path, "%sopenxr_loader.dll", g_dir);
    if (!(lib = LoadLibraryA(path)) && !(lib = LoadLibraryA("openxr_loader.dll"))) {
        log_msg("vr: openxr_loader.dll not found next to the game"); return 0;
    }
#define X(f) f = (PFN_##f)GetProcAddress(lib, #f);
    XRF_LOADER(X)
#undef X
    if (!xrGetInstanceProcAddr || !xrCreateInstance) { log_msg("vr: openxr_loader.dll is incomplete"); return 0; }
    lstrcpynA(ci.applicationInfo.applicationName, "Motor Mash ReMashed", XR_MAX_APPLICATION_NAME_SIZE);
    lstrcpynA(ci.applicationInfo.engineName, "MMCDA", XR_MAX_ENGINE_NAME_SIZE);
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    {   /* the headset's refresh rate can be chosen (XR_FB_display_refresh_rate) */
        XrExtensionProperties ep[128];
        uint32_t ne = 0, k;
        for (k = 0; k < 128; k++) { ep[k].type = XR_TYPE_EXTENSION_PROPERTIES; ep[k].next = NULL; }
        if (xrEnumerateInstanceExtensionProperties && XR_SUCCEEDED(xrEnumerateInstanceExtensionProperties(NULL, 128, &ne, ep)))
            for (k = 0; k < ne; k++) {
                log_msg("vr: runtime extension %s", ep[k].extensionName);
                if (!strcmp(ep[k].extensionName, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) ext[next++] = XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME;
            }
    }
    ci.enabledExtensionCount = (uint32_t)next; ci.enabledExtensionNames = ext;
    if (!xr_check(xrCreateInstance(&ci, &g_xr.inst), "create instance (is the headset connected?)")) return 0;
#define X(f) xrGetInstanceProcAddr(g_xr.inst, #f, (PFN_xrVoidFunction *)&f);
    XRF_INST(X)
#undef X
    xrGetInstanceProperties(g_xr.inst, &ip);
    sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!xr_check(xrGetSystem(g_xr.inst, &sg, &g_xr.sys), "find the headset")) return 0;
    xrGetSystemProperties(g_xr.inst, g_xr.sys, &sp);
    log_msg("vr: %s %u.%u.%u, headset %s", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
            XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion), sp.systemName);
    {   /* required before creating the Vulkan instance */
        XrGraphicsRequirementsVulkan2KHR req = { XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR };
        xrGetVulkanGraphicsRequirements2KHR(g_xr.inst, g_xr.sys, &req);
    }
    g_xr.failed = 0;
    return 1;
}

/* the Vulkan instance, created by the runtime from our create info */
static VkResult xr_create_vk_instance(const VkInstanceCreateInfo *ici, VkInstance *out)
{
    XrVulkanInstanceCreateInfoKHR ci = { XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR };
    VkResult vr = VK_ERROR_INITIALIZATION_FAILED;
    ci.systemId = g_xr.sys;
    ci.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    ci.vulkanCreateInfo = ici;
    if (!xr_check(xrCreateVulkanInstanceKHR(g_xr.inst, &ci, out, &vr), "create the Vulkan instance") || vr != VK_SUCCESS) {
        log_msg("vr: Vulkan instance through OpenXR failed (%d)", (int)vr);
        return vr != VK_SUCCESS ? vr : VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
}

/* the GPU the headset uses */
static VkPhysicalDevice xr_vk_physical(VkInstance vki)
{
    XrVulkanGraphicsDeviceGetInfoKHR gi = { XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR };
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    gi.systemId = g_xr.sys; gi.vulkanInstance = vki;
    xr_check(xrGetVulkanGraphicsDevice2KHR(g_xr.inst, &gi, &pd), "find the headset's GPU");
    return pd;
}

static VkResult xr_create_vk_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *dci, VkDevice *out)
{
    XrVulkanDeviceCreateInfoKHR ci = { XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR };
    VkResult vr = VK_ERROR_INITIALIZATION_FAILED;
    ci.systemId = g_xr.sys;
    ci.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    ci.vulkanPhysicalDevice = pd;
    ci.vulkanCreateInfo = dci;
    if (!xr_check(xrCreateVulkanDeviceKHR(g_xr.inst, &ci, out, &vr), "create the Vulkan device") || vr != VK_SUCCESS)
        return vr != VK_SUCCESS ? vr : VK_ERROR_INITIALIZATION_FAILED;
    return VK_SUCCESS;
}

/* After the Vulkan device: the session, the LOCAL space and the screen's swapchain */
static int xr_init_session(void)
{
    XrGraphicsBindingVulkan2KHR gb = { XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR };
    XrSessionCreateInfo sci = { XR_TYPE_SESSION_CREATE_INFO };
    XrReferenceSpaceCreateInfo rs = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    XrSwapchainCreateInfo sw = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    int64_t fmts[64];
    uint32_t n = 0, i;
    XrSwapchainImageVulkan2KHR imgs[8];
    gb.instance = g_vk.inst; gb.physicalDevice = g_vk.phys; gb.device = g_vk.dev;
    gb.queueFamilyIndex = g_vk.qfam; gb.queueIndex = 0;
    sci.next = &gb; sci.systemId = g_xr.sys;
    if (!xr_check(xrCreateSession(g_xr.inst, &sci, &g_xr.session), "create the session")) return 0;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1;
    if (!xr_check(xrCreateReferenceSpace(g_xr.session, &rs, &g_xr.local), "create the LOCAL space")) return 0;
    /* Screen format. The compositor treats 8-bit UNORM as linear light and applies a gamma curve
       on top, which shifts the game's (already gamma-encoded) colours. An sRGB screen is shown as
       it is, so the picture's bytes go into it unchanged: scaled into a UNORM image of the same
       layout first (mid), then copied raw. MMCDA_VRSRGB=0 keeps the plain UNORM screen. */
    xrEnumerateSwapchainFormats(g_xr.session, 64, &n, fmts);
    {
        char fl[512] = "";
        for (i = 0; i < n && strlen(fl) < 480; i++) snprintf(fl + strlen(fl), sizeof fl - strlen(fl), " %d", (int)fmts[i]);
        log_msg("vr: screen formats offered:%s", fl);
    }
    {
        char v[8] = "";
        if (GetEnvironmentVariableA("MMCDA_VRSRGB", v, sizeof v)) g_xr.srgb = atoi(v) != 0;
        else g_xr.srgb = 1;
    }
    g_xr.fmt = VK_FORMAT_UNDEFINED;
    for (i = 0; i < n && g_xr.srgb && !g_xr.fmt; i++)
        if (fmts[i] == VK_FORMAT_R8G8B8A8_SRGB || fmts[i] == VK_FORMAT_B8G8R8A8_SRGB) g_xr.fmt = (VkFormat)fmts[i];
    if (!g_xr.fmt) {
        g_xr.srgb = 0;
        for (i = 0; i < n && !g_xr.fmt; i++)
            if (fmts[i] == VK_FORMAT_R8G8B8A8_UNORM || fmts[i] == VK_FORMAT_B8G8R8A8_UNORM) g_xr.fmt = (VkFormat)fmts[i];
        if (!g_xr.fmt) g_xr.fmt = n ? (VkFormat)fmts[0] : VK_FORMAT_R8G8B8A8_UNORM;
    }
    g_xr.mid_fmt = g_xr.fmt == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
    g_xr.screen_w = 1920; g_xr.screen_h = 1200;   /* room for 16:10 down to 4:3; the shape in use is a sub-rect */
    g_xr.rect_w = 1600; g_xr.rect_h = 1200;
    sw.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sw.format = g_xr.fmt; sw.sampleCount = 1;
    sw.width = g_xr.screen_w; sw.height = g_xr.screen_h;
    sw.faceCount = 1; sw.arraySize = 1; sw.mipCount = 1;
    if (!xr_check(xrCreateSwapchain(g_xr.session, &sw, &g_xr.screen), "create the screen swapchain")) return 0;
    for (i = 0; i < 8; i++) { imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR; imgs[i].next = NULL; }
    xrEnumerateSwapchainImages(g_xr.screen, 8, &g_xr.nimg, (XrSwapchainImageBaseHeader *)imgs);
    for (i = 0; i < g_xr.nimg; i++) g_xr.img[i] = imgs[i].image;
    if (g_xr.srgb) {   /* the in-between image the picture is scaled into */
        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        VkMemoryRequirements mr;
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        ii.imageType = VK_IMAGE_TYPE_2D; ii.format = g_xr.mid_fmt;
        ii.extent.width = g_xr.screen_w; ii.extent.height = g_xr.screen_h; ii.extent.depth = 1;
        ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateImage(g_vk.dev, &ii, NULL, &g_xr.mid) != VK_SUCCESS) { g_xr.srgb = 0; log_msg("vr: no in-between image, plain screen"); }
        else {
            vkGetImageMemoryRequirements(g_vk.dev, g_xr.mid, &mr);
            mai.allocationSize = mr.size; mai.memoryTypeIndex = vkp_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            vkAllocateMemory(g_vk.dev, &mai, NULL, &g_xr.mid_mem);
            vkBindImageMemory(g_vk.dev, g_xr.mid, g_xr.mid_mem, 0);
        }
    }
    {   /* the HUD swapchain + its upload buffer ([vr] hand_hud = 0 turns the panels off) */
        XrSwapchainCreateInfo hs = sw;
        VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        VkMemoryRequirements mr;
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        char path[MAX_PATH];
        snprintf(path, sizeof path, "%smmcda.ini", g_home);
        g_xr.hud_on = GetPrivateProfileIntA("vr", "hand_hud", 1, path) != 0;
        /* [vr] hud_height: cm from the controller up to the panel's middle */
        g_xr.hud_lift = (float)GetPrivateProfileIntA("vr", "hud_height", 12, path) * 0.01f;
        hs.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        hs.width = XR_HUD_W * XR_HUD_S; hs.height = XR_HUD_H * XR_HUD_S;
        bi.size = XR_HUD_W * XR_HUD_H * 4 * XR_HUD_S * XR_HUD_S; bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (xr_check(xrCreateSwapchain(g_xr.session, &hs, &g_xr.hud), "create the HUD swapchain") &&
            vkCreateBuffer(g_vk.dev, &bi, NULL, &g_xr.hud_buf) == VK_SUCCESS) {
            for (i = 0; i < 8; i++) { imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR; imgs[i].next = NULL; }
            xrEnumerateSwapchainImages(g_xr.hud, 8, &g_xr.hud_nimg, (XrSwapchainImageBaseHeader *)imgs);
            for (i = 0; i < g_xr.hud_nimg; i++) g_xr.hud_img[i] = imgs[i].image;
            vkGetBufferMemoryRequirements(g_vk.dev, g_xr.hud_buf, &mr);
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = vkp_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (vkAllocateMemory(g_vk.dev, &mai, NULL, &g_xr.hud_mem) == VK_SUCCESS &&
                vkBindBufferMemory(g_vk.dev, g_xr.hud_buf, g_xr.hud_mem, 0) == VK_SUCCESS)
                vkMapMemory(g_vk.dev, g_xr.hud_mem, 0, bi.size, 0, &g_xr.hud_buf_ptr);
        }
    }
    xr_init_input();
    xrm_start();
    if (xrRequestDisplayRefreshRateFB) {   /* [vr] refresh (Hz, default 90): every frame must be on time */
        char path[MAX_PATH];
        float rates[16], want;
        uint32_t nr = 0, k;
        int pick = -1;
        snprintf(path, sizeof path, "%smmcda.ini", g_home);
        want = (float)GetPrivateProfileIntA("vr", "refresh", 90, path);
        if (XR_SUCCEEDED(xrEnumerateDisplayRefreshRatesFB(g_xr.session, 16, &nr, rates)))
            for (k = 0; k < nr; k++) if (pick < 0 || fabsf(rates[k] - want) < fabsf(rates[pick] - want)) pick = (int)k;
        if (pick >= 0 && XR_SUCCEEDED(xrRequestDisplayRefreshRateFB(g_xr.session, rates[pick])))
            log_msg("vr: headset refresh %.0f Hz (asked for %.0f; offered %u rates)", rates[pick], want, nr);
    }
    log_msg("vr: session ready, screen %ux%u format %d (%s), %u images", g_xr.screen_w, g_xr.screen_h, (int)g_xr.fmt,
            g_xr.srgb ? "sRGB, bytes copied unchanged" : "UNORM", g_xr.nimg);
    g_xr.ok = 1;
    return 1;
}

/* Quest controller actions (oculus/touch_controller), attached to the session */
static XrAction xr_action(const char *name, const char *label, XrActionType t)
{
    XrActionCreateInfo ci = { XR_TYPE_ACTION_CREATE_INFO };
    XrAction a = XR_NULL_HANDLE;
    lstrcpynA(ci.actionName, name, XR_MAX_ACTION_NAME_SIZE);
    lstrcpynA(ci.localizedActionName, label, XR_MAX_LOCALIZED_ACTION_NAME_SIZE);
    ci.actionType = t;
    xr_check(xrCreateAction(g_xr.aset, &ci, &a), name);
    return a;
}
static XrPath xr_path(const char *s) { XrPath p = XR_NULL_PATH; xrStringToPath(g_xr.inst, s, &p); return p; }

static int xr_init_input(void)
{
    XrActionSetCreateInfo ai = { XR_TYPE_ACTION_SET_CREATE_INFO };
    XrInteractionProfileSuggestedBinding sb = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
    XrSessionActionSetsAttachInfo at = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
    XrActionSuggestedBinding bind[24];
    int n = 0, h;
    static const char *side[2] = { "left", "right" };
    char p[128];
    lstrcpynA(ai.actionSetName, "driving", XR_MAX_ACTION_SET_NAME_SIZE);
    lstrcpynA(ai.localizedActionSetName, "Driving", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE);
    if (!xr_check(xrCreateActionSet(g_xr.inst, &ai, &g_xr.aset), "create the controller actions")) return 0;
    for (h = 0; h < 2; h++) {
        char nm[32];
        snprintf(nm, sizeof nm, "trigger_%s", side[h]); g_xr.trig[h] = xr_action(nm, nm, XR_ACTION_TYPE_FLOAT_INPUT);
        snprintf(nm, sizeof nm, "grip_%s", side[h]); g_xr.grip[h] = xr_action(nm, nm, XR_ACTION_TYPE_FLOAT_INPUT);
        snprintf(nm, sizeof nm, "stick_%s", side[h]); g_xr.stick[h] = xr_action(nm, nm, XR_ACTION_TYPE_VECTOR2F_INPUT);
        snprintf(nm, sizeof nm, "stickclick_%s", side[h]); g_xr.stickc[h] = xr_action(nm, nm, XR_ACTION_TYPE_BOOLEAN_INPUT);
        snprintf(nm, sizeof nm, "haptic_%s", side[h]); g_xr.haptic[h] = xr_action(nm, nm, XR_ACTION_TYPE_VIBRATION_OUTPUT);
        snprintf(nm, sizeof nm, "pose_%s", side[h]); g_xr.pose[h] = xr_action(nm, nm, XR_ACTION_TYPE_POSE_INPUT);
        snprintf(p, sizeof p, "/user/hand/%s", side[h]); g_xr.hand[h] = xr_path(p);
    }
    g_xr.btn_a = xr_action("button_a", "A", XR_ACTION_TYPE_BOOLEAN_INPUT);
    g_xr.btn_b = xr_action("button_b", "B", XR_ACTION_TYPE_BOOLEAN_INPUT);
    g_xr.btn_x = xr_action("button_x", "X", XR_ACTION_TYPE_BOOLEAN_INPUT);
    g_xr.btn_y = xr_action("button_y", "Y", XR_ACTION_TYPE_BOOLEAN_INPUT);
    g_xr.menu = xr_action("menu", "Menu", XR_ACTION_TYPE_BOOLEAN_INPUT);
#define B(a, path) bind[n].action = (a); bind[n].binding = xr_path(path); n++;
    for (h = 0; h < 2; h++) {
        snprintf(p, sizeof p, "/user/hand/%s/input/trigger/value", side[h]); B(g_xr.trig[h], p)
        snprintf(p, sizeof p, "/user/hand/%s/input/squeeze/value", side[h]); B(g_xr.grip[h], p)
        snprintf(p, sizeof p, "/user/hand/%s/input/thumbstick", side[h]); B(g_xr.stick[h], p)
        snprintf(p, sizeof p, "/user/hand/%s/input/thumbstick/click", side[h]); B(g_xr.stickc[h], p)
        snprintf(p, sizeof p, "/user/hand/%s/output/haptic", side[h]); B(g_xr.haptic[h], p)
        snprintf(p, sizeof p, "/user/hand/%s/input/grip/pose", side[h]); B(g_xr.pose[h], p)
    }
    B(g_xr.btn_a, "/user/hand/right/input/a/click")
    B(g_xr.btn_b, "/user/hand/right/input/b/click")
    B(g_xr.btn_x, "/user/hand/left/input/x/click")
    B(g_xr.btn_y, "/user/hand/left/input/y/click")
    B(g_xr.menu, "/user/hand/left/input/menu/click")
#undef B
    sb.interactionProfile = xr_path("/interaction_profiles/oculus/touch_controller");
    sb.countSuggestedBindings = (uint32_t)n; sb.suggestedBindings = bind;
    if (!xr_check(xrSuggestInteractionProfileBindings(g_xr.inst, &sb), "bind the Touch controllers")) return 0;
    at.countActionSets = 1; at.actionSets = &g_xr.aset;
    if (!xr_check(xrAttachSessionActionSets(g_xr.session, &at), "attach the controller actions")) return 0;
    for (h = 0; h < 2; h++) {   /* where each controller is held */
        XrActionSpaceCreateInfo sc = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
        sc.action = g_xr.pose[h]; sc.poseInActionSpace.orientation.w = 1;
        xr_check(xrCreateActionSpace(g_xr.session, &sc, &g_xr.hand_space[h]), "track a controller");
    }
    g_xr.input_ok = 1;
    log_msg("vr: Quest controller actions ready");
    return 1;
}

static float xr_float(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    XrActionStateFloat st = { XR_TYPE_ACTION_STATE_FLOAT };
    gi.action = a;
    return XR_SUCCEEDED(xrGetActionStateFloat(g_xr.session, &gi, &st)) && st.isActive ? st.currentState : 0.0f;
}
static int xr_bool(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    XrActionStateBoolean st = { XR_TYPE_ACTION_STATE_BOOLEAN };
    gi.action = a;
    return XR_SUCCEEDED(xrGetActionStateBoolean(g_xr.session, &gi, &st)) && st.isActive && st.currentState;
}
static XrVector2f xr_vec2(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    XrActionStateVector2f st = { XR_TYPE_ACTION_STATE_VECTOR2F };
    XrVector2f z = { 0, 0 };
    gi.action = a;
    return XR_SUCCEEDED(xrGetActionStateVector2f(g_xr.session, &gi, &st)) && st.isActive ? st.currentState : z;
}

/* once a headset frame: the controllers into g_xrpad */
static void xr_read_input(void)
{
    XrActiveActionSet as;
    XrActionsSyncInfo si = { XR_TYPE_ACTIONS_SYNC_INFO };
    XrVector2f l, r;
    if (!g_xr.input_ok || g_xr.state != XR_SESSION_STATE_FOCUSED) { g_xrpad.on = 0; return; }
    as.actionSet = g_xr.aset; as.subactionPath = XR_NULL_PATH;
    si.countActiveActionSets = 1; si.activeActionSets = &as;
    if (!XR_SUCCEEDED(xrSyncActions(g_xr.session, &si))) { g_xrpad.on = 0; return; }
    l = xr_vec2(g_xr.stick[0]); r = xr_vec2(g_xr.stick[1]);
    g_xrpad.axis[0] = l.x; g_xrpad.axis[1] = -l.y;          /* SDL: y down */
    g_xrpad.axis[2] = r.x; g_xrpad.axis[3] = -r.y;
    g_xrpad.axis[4] = xr_float(g_xr.trig[0]); g_xrpad.axis[5] = xr_float(g_xr.trig[1]);
    memset((void *)g_xrpad.button, 0, sizeof g_xrpad.button);
    g_xrpad.button[0] = (unsigned char)xr_bool(g_xr.btn_a);
    g_xrpad.button[1] = (unsigned char)xr_bool(g_xr.btn_b);
    g_xrpad.button[2] = (unsigned char)xr_bool(g_xr.btn_x);
    g_xrpad.button[3] = (unsigned char)xr_bool(g_xr.btn_y);
    {   /* Y: tabletop -> Original -> Chase -> Bumper -> Top-down -> TV -> tabletop */
        static int was;
        int y = g_xrpad.button[3];
        if (y && !was && g_race_active) {
            if (!g_xr.mode) { g_xr.mode = 1; g_view = 0; }
            else if (g_view < 4) g_view++;
            else g_xr.mode = 0;
            {
                static const char *names[5] = { "Original", "Chase", "Bumper", "Top-down", "TV" };
                char path[MAX_PATH];
                snprintf(path, sizeof path, "%smmcda.ini", g_home);
                WritePrivateProfileStringA("vr", "view", g_xr.mode ? "1" : "0", path);
                log_msg("vr: view %s (car %.0f cm)", g_xr.mode ? names[g_view % 5] : "Tabletop", g_xr.mode ? g_xr.car_cm[g_view % 5] : 0.0f);
            }
        }
        was = y;
    }
    g_xrpad.button[6] = (unsigned char)xr_bool(g_xr.menu);
    g_xrpad.button[7] = (unsigned char)xr_bool(g_xr.stickc[0]);
    g_xrpad.button[8] = (unsigned char)xr_bool(g_xr.stickc[1]);
    {   /* both thumbsticks pressed in: capture (vrshot.bmp = the screen, vreye.bmp = the left eye) */
        static int was;
        int both = g_xrpad.button[7] && g_xrpad.button[8];
        if (both && !was && !g_xr.burst) { g_xr.burst = 5; g_xr.burst_n = 0; g_xr.burst_next = 0; log_msg("vr: capture burst asked for (both sticks)"); }
        was = both;
        if (g_xr.burst && !g_xr.shot && GetTickCount() - g_xr.burst_next < 0x80000000u) {
            g_xr.shot = 1; g_xr.burst--; g_xr.burst_n++; g_xr.burst_next = GetTickCount() + 200;
        }
    }
    g_xr.grip_val[0] = xr_float(g_xr.grip[0]); g_xr.grip_val[1] = xr_float(g_xr.grip[1]);
    g_xrpad.button[9] = g_xr.grip_val[0] > 0.6f;
    g_xrpad.button[10] = g_xr.grip_val[1] > 0.6f;
    {   /* where the controllers are */
        int h;
        for (h = 0; h < 2; h++) {
            XrSpaceLocation sl = { XR_TYPE_SPACE_LOCATION };
            g_xr.hand_ok[h] = g_xr.hand_space[h] && XR_SUCCEEDED(xrLocateSpace(g_xr.hand_space[h], g_xr.local, g_xr.fs.predictedDisplayTime, &sl)) &&
                              (sl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) && (sl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
            if (g_xr.hand_ok[h]) g_xr.hand_pose[h] = sl.pose;
        }
    }
    g_xrpad.on = 1;
    InterlockedIncrement(&g_xrpad.seq);
}

/* rumble on the Quest controllers: lo on the left hand, hi on the right (any thread) */
static void xr_haptic(float lo, float hi, DWORD ms)
{
    int h;
    if (!g_xr.input_ok || !g_xrpad.on) return;
    for (h = 0; h < 2; h++) {
        float amp = h ? hi : lo;
        XrHapticActionInfo hi_ = { XR_TYPE_HAPTIC_ACTION_INFO };
        hi_.action = g_xr.haptic[h];
        if (amp <= 0.01f) { xrStopHapticFeedback(g_xr.session, &hi_); continue; }
        {
            XrHapticVibration v = { XR_TYPE_HAPTIC_VIBRATION };
            v.amplitude = amp > 1 ? 1 : amp;
            v.duration = (XrDuration)ms * 1000000;
            v.frequency = XR_FREQUENCY_UNSPECIFIED;
            xrApplyHapticFeedback(g_xr.session, &hi_, (const XrHapticBaseHeader *)&v);
        }
    }
}

/* ---- matrices (column-major, as the shader takes them) ---- */
static void m4_mul(float r[16], const float a[16], const float b[16])   /* r = a * b */
{
    float t[16];
    int i, j, k;
    for (j = 0; j < 4; j++)
        for (i = 0; i < 4; i++) {
            float s2 = 0;
            for (k = 0; k < 4; k++) s2 += a[k * 4 + i] * b[j * 4 + k];
            t[j * 4 + i] = s2;
        }
    memcpy(r, t, sizeof t);
}
static void m4_pose(float r[16], const XrPosef *p)   /* rotation + translation */
{
    float x = p->orientation.x, y = p->orientation.y, z = p->orientation.z, w = p->orientation.w;
    r[0] = 1 - 2 * (y * y + z * z); r[1] = 2 * (x * y + w * z);     r[2] = 2 * (x * z - w * y);     r[3] = 0;
    r[4] = 2 * (x * y - w * z);     r[5] = 1 - 2 * (x * x + z * z); r[6] = 2 * (y * z + w * x);     r[7] = 0;
    r[8] = 2 * (x * z + w * y);     r[9] = 2 * (y * z - w * x);     r[10] = 1 - 2 * (x * x + y * y); r[11] = 0;
    r[12] = p->position.x; r[13] = p->position.y; r[14] = p->position.z; r[15] = 1;
}
static void m4_rigid_inv(float r[16], const float m[16])
{
    int i, j;
    for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) r[j * 4 + i] = m[i * 4 + j];
    r[3] = r[7] = r[11] = 0; r[15] = 1;
    for (i = 0; i < 3; i++) r[12 + i] = -(r[i] * m[12] + r[4 + i] * m[13] + r[8 + i] * m[14]);
}
static void m4_proj(float r[16], const XrFovf *f, float n, float fa)   /* Vulkan: y down, depth 0..1 */
{
    float tl = tanf(f->angleLeft), tr = tanf(f->angleRight), tu = tanf(f->angleUp), td = tanf(f->angleDown);
    float w = tr - tl, h = td - tu;
    memset(r, 0, 16 * sizeof(float));
    r[0] = 2 / w; r[8] = (tr + tl) / w;
    r[5] = 2 / h; r[9] = (tu + td) / h;
    r[10] = -fa / (fa - n); r[14] = -(fa * n) / (fa - n);
    r[11] = -1;
}

/* the table: world (game units, left-handed, y up) -> LOCAL metres (right-handed) */
static void xr_table_matrix(float r[16], float *scale, float centre[3])
{
    /* The scene uses 127 units a tile (map: x = 127 col, z = -127 row), and the game keeps it
       re-based near the player: absolute = scene + origin (0x44D3B8, 0x44D3C0). The table is
       fixed to the map, so its centre in scene units moves with that origin. */
    unsigned short *map = *(unsigned short **)0x00465638;
    float mw = map ? map[0] * 127.0f : 3810.0f, mh = map ? map[1] * 127.0f : 3810.0f;
    float s = g_xr.table.size / (mw > mh ? mw : mh);
    float cx = mw / 2 - (float)*(volatile int *)0x0044D3B8, cz = -mh / 2 - (float)*(volatile int *)0x0044D3C0, cy = 0;
    float c = cosf(g_xr.table.yaw), sn = sinf(g_xr.table.yaw);
    /* p_local = R_y(yaw) * (s(x - cx), s(y - cy), -s(z - cz)) + pos */
    memset(r, 0, 16 * sizeof(float));
    r[0] = c * s;   r[1] = 0; r[2] = -sn * s;
    r[4] = 0;       r[5] = s; r[6] = 0;
    r[8] = -sn * s; r[9] = 0; r[10] = -c * s;   /* z mirrored: left-handed to right-handed */
    r[12] = -(r[0] * cx + r[8] * cz) + g_xr.table.pos[0];
    r[13] = -s * cy + g_xr.table.pos[1];
    r[14] = -(r[2] * cx + r[10] * cz) + g_xr.table.pos[2];
    r[15] = 1;
    *scale = s; centre[0] = cx; centre[1] = cy; centre[2] = cz;
}

/* the eyes' swapchains (headset size, sRGB with a UNORM view: the bytes as they are) */
static int xr_init_eyes(void)
{
    XrViewConfigurationView vv[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    uint32_t n = 0, e, i;
    VkRenderPass pass;
    if (g_xr.eyes_ok) return 1;
    if (g_xr.eyes_failed) return 0;
    g_xr.eyes_failed = 1;
    if (!(pass = vr_xr_init(VK_FORMAT_R8G8B8A8_UNORM))) return 0;
    if (!xr_check(xrEnumerateViewConfigurationViews(g_xr.inst, g_xr.sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vv), "read the eye sizes") || n != 2) return 0;
    for (e = 0; e < 2; e++) {
        XrSwapchainCreateInfo sw = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
        XrSwapchainImageVulkan2KHR imgs[4];
        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        VkMemoryRequirements mr;
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        g_xr.eye[e].w = vv[e].recommendedImageRectWidth; g_xr.eye[e].h = vv[e].recommendedImageRectHeight;
        sw.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
        sw.format = g_xr.srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        sw.sampleCount = 1; sw.width = g_xr.eye[e].w; sw.height = g_xr.eye[e].h;
        sw.faceCount = 1; sw.arraySize = 1; sw.mipCount = 1;
        if (!xr_check(xrCreateSwapchain(g_xr.session, &sw, &g_xr.eye[e].sc), "create an eye swapchain")) return 0;
        for (i = 0; i < 4; i++) { imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR; imgs[i].next = NULL; }
        xrEnumerateSwapchainImages(g_xr.eye[e].sc, 4, &g_xr.eye[e].n, (XrSwapchainImageBaseHeader *)imgs);
        /* depth */
        ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_D32_SFLOAT;
        ii.extent.width = g_xr.eye[e].w; ii.extent.height = g_xr.eye[e].h; ii.extent.depth = 1;
        ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        if (vkCreateImage(g_vk.dev, &ii, NULL, &g_xr.eye[e].depth) != VK_SUCCESS) return 0;
        vkGetImageMemoryRequirements(g_vk.dev, g_xr.eye[e].depth, &mr);
        mai.allocationSize = mr.size; mai.memoryTypeIndex = vkp_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(g_vk.dev, &mai, NULL, &g_xr.eye[e].depth_mem) != VK_SUCCESS) return 0;
        vkBindImageMemory(g_vk.dev, g_xr.eye[e].depth, g_xr.eye[e].depth_mem, 0);
        vi.image = g_xr.eye[e].depth; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = VK_FORMAT_D32_SFLOAT;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(g_vk.dev, &vi, NULL, &g_xr.eye[e].depth_view) != VK_SUCCESS) return 0;
        for (i = 0; i < g_xr.eye[e].n; i++) {
            VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
            VkImageView att[2];
            g_xr.eye[e].img[i] = imgs[i].image;
            vi.image = imgs[i].image; vi.format = VK_FORMAT_R8G8B8A8_UNORM;   /* the bytes as they are */
            vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            if (vkCreateImageView(g_vk.dev, &vi, NULL, &g_xr.eye[e].view[i]) != VK_SUCCESS) return 0;
            att[0] = g_xr.eye[e].view[i]; att[1] = g_xr.eye[e].depth_view;
            fi.renderPass = pass; fi.attachmentCount = 2; fi.pAttachments = att;
            fi.width = g_xr.eye[e].w; fi.height = g_xr.eye[e].h; fi.layers = 1;
            if (vkCreateFramebuffer(g_vk.dev, &fi, NULL, &g_xr.eye[e].fb[i]) != VK_SUCCESS) return 0;
        }
    }
    {   /* the table: from [vr] table_size / table_x, _y, _z (metres) */
        char path[MAX_PATH], v[32];
        snprintf(path, sizeof path, "%smmcda.ini", g_home);
        GetPrivateProfileStringA("vr", "table_size", "2.4", v, sizeof v, path); g_xr.table.size = (float)atof(v);
        GetPrivateProfileStringA("vr", "table_x", "0", v, sizeof v, path); g_xr.table.pos[0] = (float)atof(v);
        GetPrivateProfileStringA("vr", "table_y", "-0.5", v, sizeof v, path); g_xr.table.pos[1] = (float)atof(v);
        GetPrivateProfileStringA("vr", "table_z", "-1.2", v, sizeof v, path); g_xr.table.pos[2] = (float)atof(v);
        GetPrivateProfileStringA("vr", "table_yaw", "0", v, sizeof v, path); g_xr.table.yaw = (float)atof(v);
        if (g_xr.table.size < 0.1f || g_xr.table.size > 50) g_xr.table.size = 2.4f;
        {   /* camera views: car length in cm (Bumper bigger: you sit on the car) */
            static const char *keys[5] = { "car_cm_original", "car_cm_chase", "car_cm_bumper", "car_cm_topdown", "car_cm_tv" };
            static const char *defs[5] = { "30", "30", "45", "30", "30" };
            int i;
            for (i = 0; i < 5; i++) {
                GetPrivateProfileStringA("vr", keys[i], defs[i], v, sizeof v, path); g_xr.car_cm[i] = (float)atof(v);
                if (g_xr.car_cm[i] < 2 || g_xr.car_cm[i] > 2000) g_xr.car_cm[i] = (float)atof(defs[i]);
            }
        }
        g_xr.mode = GetPrivateProfileIntA("vr", "view", 0, path) ? 1 : 0;
    }
    g_xr.eyes_ok = 1; g_xr.eyes_failed = 0;
    log_msg("vr: eyes %ux%u, table %.2f m at %.2f %.2f %.2f", g_xr.eye[0].w, g_xr.eye[0].h, g_xr.table.size,
            g_xr.table.pos[0], g_xr.table.pos[1], g_xr.table.pos[2]);
    return 1;
}

/* where the eyes are this frame */
static void xr_locate_views(void)
{
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    uint32_t n = 0;
    g_xr.views[0].type = g_xr.views[1].type = XR_TYPE_VIEW;
    g_xr.views[0].next = g_xr.views[1].next = NULL;
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = g_xr.fs.predictedDisplayTime; li.space = g_xr.local;
    g_xr.views_ok = XR_SUCCEEDED(xrLocateViews(g_xr.session, &li, &vs, 2, &n, g_xr.views)) && n == 2 &&
                    (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
}

/* yaw of a pose: the heading of its forward (-z) axis, as R_y(yaw) turns it */
static float xr_yaw(const XrPosef *p)
{
    float m[16];
    m4_pose(m, p);
    return atan2f(m[8], m[10]);   /* forward = -(column z): atan2(-fx, -fz) = atan2(zx, zz) */
}

static void xr_save_table(void)
{
    char path[MAX_PATH], v[32];
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    snprintf(v, sizeof v, "%.3f", g_xr.table.size); WritePrivateProfileStringA("vr", "table_size", v, path);
    snprintf(v, sizeof v, "%.3f", g_xr.table.pos[0]); WritePrivateProfileStringA("vr", "table_x", v, path);
    snprintf(v, sizeof v, "%.3f", g_xr.table.pos[1]); WritePrivateProfileStringA("vr", "table_y", v, path);
    snprintf(v, sizeof v, "%.3f", g_xr.table.pos[2]); WritePrivateProfileStringA("vr", "table_z", v, path);
    snprintf(v, sizeof v, "%.4f", g_xr.table.yaw); WritePrivateProfileStringA("vr", "table_yaw", v, path);
}

/* Grip = grab the table: it follows the hand and turns with it. Both grips: move the hands
   apart or together to scale it (about the point between them). Saved on letting go. */
static void xr_update_grab(void)
{
    int l = g_xr.hand_ok[0] && g_xr.grip_val[0] > 0.6f, r = g_xr.hand_ok[1] && g_xr.grip_val[1] > 0.6f;
    int mode = l && r ? 3 : r ? 2 : l ? 1 : 0;
    float hp[3], hy;
    if (!mode) {
        if (g_xr.grab.on) { g_xr.grab.on = 0; xr_save_table(); log_msg("vr: table %.2f m at %.2f %.2f %.2f, yaw %.2f", g_xr.table.size, g_xr.table.pos[0], g_xr.table.pos[1], g_xr.table.pos[2], g_xr.table.yaw); }
        return;
    }
    if (mode == 3) {   /* both: the point between the hands, the heading of the line through them */
        XrVector3f a = g_xr.hand_pose[0].position, b2 = g_xr.hand_pose[1].position;
        hp[0] = (a.x + b2.x) * 0.5f; hp[1] = (a.y + b2.y) * 0.5f; hp[2] = (a.z + b2.z) * 0.5f;
        hy = atan2f(-(b2.z - a.z), b2.x - a.x);
    } else {
        XrPosef *ps = &g_xr.hand_pose[mode == 1 ? 0 : 1];
        hp[0] = ps->position.x; hp[1] = ps->position.y; hp[2] = ps->position.z;
        hy = xr_yaw(ps);
    }
    if (g_xr.grab.on != mode) {   /* start (or switch between one and two hands) */
        g_xr.grab.on = mode;
        memcpy(g_xr.grab.hand, hp, sizeof hp); g_xr.grab.hand_yaw = hy;
        memcpy(g_xr.grab.pos, g_xr.table.pos, sizeof hp); g_xr.grab.yaw = g_xr.table.yaw; g_xr.grab.size = g_xr.table.size;
        if (mode == 3) {
            XrVector3f a = g_xr.hand_pose[0].position, b2 = g_xr.hand_pose[1].position;
            g_xr.grab.dist = sqrtf((a.x - b2.x) * (a.x - b2.x) + (a.y - b2.y) * (a.y - b2.y) + (a.z - b2.z) * (a.z - b2.z));
        }
        return;
    }
    {
        float d = hy - g_xr.grab.hand_yaw, c = cosf(d), sn = sinf(d), k = 1;
        float ox = g_xr.grab.pos[0] - g_xr.grab.hand[0], oy = g_xr.grab.pos[1] - g_xr.grab.hand[1], oz = g_xr.grab.pos[2] - g_xr.grab.hand[2];
        if (mode == 3 && g_xr.grab.dist > 0.02f) {
            XrVector3f a = g_xr.hand_pose[0].position, b2 = g_xr.hand_pose[1].position;
            float dist = sqrtf((a.x - b2.x) * (a.x - b2.x) + (a.y - b2.y) * (a.y - b2.y) + (a.z - b2.z) * (a.z - b2.z));
            k = dist / g_xr.grab.dist;
            if (g_xr.grab.size * k < 0.2f) k = 0.2f / g_xr.grab.size;
            if (g_xr.grab.size * k > 50) k = 50 / g_xr.grab.size;
            g_xr.table.size = g_xr.grab.size * k;
        }
        /* R_y(d): x' = c x + s z, z' = -s x + c z */
        g_xr.table.pos[0] = hp[0] + k * (c * ox + sn * oz);
        g_xr.table.pos[1] = hp[1] + k * oy;
        g_xr.table.pos[2] = hp[2] + k * (-sn * ox + c * oz);
        g_xr.table.yaw = g_xr.grab.yaw + d;
    }
}

#define XR_CAR_UNITS 45.0f   /* a car is about 45 scene units long (the cr*.x meshes: 40-54) */
static const char *k_xr_view_key[5] = { "car_cm_original", "car_cm_chase", "car_cm_bumper", "car_cm_topdown", "car_cm_tv" };

/* Camera views: both grips, hands apart / together = the world bigger / smaller. Saved per view. */
static void xr_update_view_scale(void)
{
    int v = g_view % 5, both = g_xr.hand_ok[0] && g_xr.hand_ok[1] && g_xr.grip_val[0] > 0.6f && g_xr.grip_val[1] > 0.6f;
    XrVector3f a = g_xr.hand_pose[0].position, b2 = g_xr.hand_pose[1].position;
    float dist = sqrtf((a.x - b2.x) * (a.x - b2.x) + (a.y - b2.y) * (a.y - b2.y) + (a.z - b2.z) * (a.z - b2.z));
    if (!both) {
        if (g_xr.vscale.on) {
            char path[MAX_PATH], t[32];
            g_xr.vscale.on = 0;
            snprintf(path, sizeof path, "%smmcda.ini", g_home);
            snprintf(t, sizeof t, "%.1f", g_xr.car_cm[v]);
            WritePrivateProfileStringA("vr", k_xr_view_key[v], t, path);
            log_msg("vr: %s = %.1f cm", k_xr_view_key[v], g_xr.car_cm[v]);
        }
        return;
    }
    if (!g_xr.vscale.on) { g_xr.vscale.on = 1; g_xr.vscale.dist = dist; g_xr.vscale.cm = g_xr.car_cm[v]; return; }
    if (g_xr.vscale.dist > 0.02f) {
        float cm = g_xr.vscale.cm * dist / g_xr.vscale.dist;
        g_xr.car_cm[v] = cm < 2 ? 2 : cm > 2000 ? 2000 : cm;
    }
}

/* Camera views: LOCAL (your starting head = 0) is put at the game's race camera, life-size.
   Only its heading turns you (its tilt and roll are left out: the horizon stays level). */
static int xr_camera_matrix(float r[16], float *scale)
{
    const float *cw = g_xr_cam;                   /* rows: x, y, z (forward), position */
    float fx = cw[8], fz = cw[10], l = sqrtf(fx * fx + fz * fz), rx, rz, s = g_xr.car_cm[g_view % 5] * 0.01f / XR_CAR_UNITS;
    float cx = cw[12], cy = cw[13], cz = cw[14];
    if (!g_xr_cam_ok || l < 1e-6f) return 0;
    fx /= l; fz /= l;
    rx = fz; rz = -fx;                            /* right of the heading (left-handed, y up) */
    /* local = (s (d.r), s d.y, -s (d.f)), d = p - camera */
    memset(r, 0, 16 * sizeof(float));
    r[0] = s * rx;  r[4] = 0; r[8] = s * rz;
    r[1] = 0;       r[5] = s; r[9] = 0;
    r[2] = -s * fx; r[6] = 0; r[10] = -s * fz;
    r[12] = -s * (cx * rx + cz * rz);
    r[13] = -s * cy;
    r[14] = s * (cx * fx + cz * fz);
    r[15] = 1;
    *scale = s;
    return 1;
}

/* LOCAL metres -> world (game units) through this frame's matrix (a scaled rotation, maybe
   mirrored, plus a move: its inverse is the transpose over the scale squared) */
static void xr_local_to_world(float w[3], const float l[3], float scale, const float centre[3])
{
    const float *m = g_xr.tmat;
    float d[3] = { l[0] - m[12], l[1] - m[13], l[2] - m[14] }, k = 1.0f / (scale * scale);
    (void)centre;
    w[0] = (m[0] * d[0] + m[1] * d[1] + m[2] * d[2]) * k;
    w[1] = (m[4] * d[0] + m[5] * d[1] + m[6] * d[2]) * k;
    w[2] = (m[8] * d[0] + m[9] * d[1] + m[10] * d[2]) * k;
}

/* a simple controller: a block where it is held and a short pointer, drawn into the world copy */
#include "xrmodel.h"   /* the Quest Touch Plus models from the player's SteamVR */

static void xr_draw_hand(int h, float scale, const float centre[3])
{
    if (g_xrm.ready == 1 && !g_xrm.tex[h] && g_xrm.px[h]) {          /* its texture, once */
        g_xrm.tex[h] = vr_xr_make_tex(g_xrm.px[h], g_xrm.tw[h], g_xrm.th[h]);
        if (!g_xrm.tex[h]) { free(g_xrm.px[h]); }
        g_xrm.px[h] = NULL;
    }
    if (g_xrm.ready == 1 && g_xr.hand_ok[h] && g_xrm.n[h] > 0) {   /* the real controller */
        static float xyz[3072][3], uv[3072][2];
        static DWORD col[3072];
        float m[16];
        int i, k = 0;
        m4_pose(m, &g_xr.hand_pose[h]);
        for (i = 0; i < g_xrm.n[h]; i++) {
            const xrm_vert *v = &g_xrm.v[h][i];
            float wl[3];
            wl[0] = m[0] * v->p[0] + m[4] * v->p[1] + m[8] * v->p[2] + m[12];
            wl[1] = m[1] * v->p[0] + m[5] * v->p[1] + m[9] * v->p[2] + m[13];
            wl[2] = m[2] * v->p[0] + m[6] * v->p[1] + m[10] * v->p[2] + m[14];
            xr_local_to_world(xyz[k], wl, scale, centre);
            uv[k][0] = v->uv[0]; uv[k][1] = v->uv[1];
            col[k++] = v->col;
            if (k == 3072) { vr_xr_add_tex(xyz, uv, col, k, g_xrm.tex[h]); k = 0; }
        }
        if (k) vr_xr_add_tex(xyz, uv, col, k, g_xrm.tex[h]);
        return;
    }
    static const float box[8][3] = { { -1, -1, -1 }, { 1, -1, -1 }, { 1, 1, -1 }, { -1, 1, -1 },
                                     { -1, -1, 1 }, { 1, -1, 1 }, { 1, 1, 1 }, { -1, 1, 1 } };
    static const int tri[36] = { 0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1, 3, 2, 6, 3, 6, 7, 0, 3, 7, 0, 7, 4, 1, 5, 6, 1, 6, 2 };
    float m[16], pts[2][8][3];
    DWORD col[2];
    int part, i;
    if (!g_xr.hand_ok[h]) return;
    m4_pose(m, &g_xr.hand_pose[h]);
    col[0] = g_xr.grip_val[h] > 0.6f ? 0xFFFFD040u : (h ? 0xFFE04040u : 0xFF4080FFu);   /* body: blue left, red right; gold when gripping */
    col[1] = 0xFFF0F0F0u;                                                               /* pointer */
    for (part = 0; part < 2; part++)
        for (i = 0; i < 8; i++) {
            /* body 4 x 4 x 10 cm around the grip; pointer 0.6 x 0.6 x 12 cm ahead of it */
            float hx = part ? 0.003f : 0.02f, hy = part ? 0.003f : 0.02f, hz = part ? 0.06f : 0.05f, oz = part ? -0.11f : 0;
            float lp[3] = { box[i][0] * hx, box[i][1] * hy, box[i][2] * hz + oz }, wl[3];
            wl[0] = m[0] * lp[0] + m[4] * lp[1] + m[8] * lp[2] + m[12];
            wl[1] = m[1] * lp[0] + m[5] * lp[1] + m[9] * lp[2] + m[13];
            wl[2] = m[2] * lp[0] + m[6] * lp[1] + m[10] * lp[2] + m[14];
            xr_local_to_world(pts[part][i], wl, scale, centre);
        }
    {
        float xyz[72][3];
        DWORD c[72];
        for (part = 0; part < 2; part++)
            for (i = 0; i < 36; i++) {
                const float *q = pts[part][tri[i]];
                xyz[part * 36 + i][0] = q[0]; xyz[part * 36 + i][1] = q[1]; xyz[part * 36 + i][2] = q[2];
                c[part * 36 + i] = col[part] - (i / 6 % 3) * 0x00101010u;   /* a little shading by face */
            }
        vr_xr_add(xyz, c, 72);
    }
}

/* the tabletop for both eyes (in the frame's command buffer, after the monitor's pass) */
static void xr_record_eyes(VkCommandBuffer cmd)
{
    float scale, centre[3], inv[16], head_l[3], head_w[3], hl[3];
    int e;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    g_xr.have_eyes = 0;
    g_xr_capture = g_xr.running && g_xr.eyes_ok;
    if (!g_xr.in_frame || !g_xr.fs.shouldRender || !g_xr.views_ok || !g_race_active) return;
    if (!xr_init_eyes()) return;
    if (g_xr.mode) xr_update_view_scale();
    if (g_xr.mode && xr_camera_matrix(g_xr.tmat, &scale)) {
        centre[0] = centre[1] = centre[2] = 0;
    } else {
        xr_update_grab();
        xr_table_matrix(g_xr.tmat, &scale, centre);
    }
    xr_draw_hand(0, scale, centre);
    xr_draw_hand(1, scale, centre);
    /* the head (between the eyes) in world units, for the decals */
    head_l[0] = (g_xr.views[0].pose.position.x + g_xr.views[1].pose.position.x) * 0.5f;
    head_l[1] = (g_xr.views[0].pose.position.y + g_xr.views[1].pose.position.y) * 0.5f;
    head_l[2] = (g_xr.views[0].pose.position.z + g_xr.views[1].pose.position.z) * 0.5f;
    (void)hl;
    xr_local_to_world(head_w, head_l, scale, centre);
    (void)inv;
    if (!vr_xr_prepare(cmd, head_w)) return;
    for (e = 0; e < 2; e++) {
        float v[16], pmat[16], m[16], pose[16];
        if (!xr_check(xrAcquireSwapchainImage(g_xr.eye[e].sc, &ai, &g_xr.eye[e].cur), "acquire an eye image")) return;
        wi.timeout = 100000000;
        if (!xr_check(xrWaitSwapchainImage(g_xr.eye[e].sc, &wi), "wait for an eye image")) return;
        m4_pose(pose, &g_xr.views[e].pose);
        m4_rigid_inv(v, pose);
        m4_proj(pmat, &g_xr.views[e].fov, 0.02f, g_xr.mode ? 400.0f : 50.0f);
        m4_mul(m, pmat, v);
        m4_mul(m, m, g_xr.tmat);
        vr_xr_eye(cmd, g_xr.eye[e].fb[g_xr.eye[e].cur], g_xr.eye[e].w, g_xr.eye[e].h, m);
        if (e == 0 && g_xr.shot == 2 && !g_xr.eyeshot) {   /* with vrshot.req: the left eye too */
            VkDeviceSize sz = (VkDeviceSize)g_xr.eye[0].w * g_xr.eye[0].h * 4;
            if (!g_xr.eyeshot_buf) {
                VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
                VkMemoryRequirements mr;
                VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
                bci.size = sz; bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                if (vkCreateBuffer(g_vk.dev, &bci, NULL, &g_xr.eyeshot_buf) == VK_SUCCESS) {
                    vkGetBufferMemoryRequirements(g_vk.dev, g_xr.eyeshot_buf, &mr);
                    mai.allocationSize = mr.size;
                    mai.memoryTypeIndex = vkp_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                    vkAllocateMemory(g_vk.dev, &mai, NULL, &g_xr.eyeshot_mem);
                    vkBindBufferMemory(g_vk.dev, g_xr.eyeshot_buf, g_xr.eyeshot_mem, 0);
                    vkMapMemory(g_vk.dev, g_xr.eyeshot_mem, 0, sz, 0, (void **)&g_xr.eyeshot_ptr);
                }
            }
            if (g_xr.eyeshot_ptr) {
                VkBufferImageCopy sc;
                VkImage img = g_xr.eye[0].img[g_xr.eye[0].cur];
                memset(&sc, 0, sizeof sc);
                vkp_barrier(img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                sc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; sc.imageSubresource.layerCount = 1;
                sc.imageExtent.width = g_xr.eye[0].w; sc.imageExtent.height = g_xr.eye[0].h; sc.imageExtent.depth = 1;
                vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_xr.eyeshot_buf, 1, &sc);
                vkp_barrier(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
                g_xr.eyeshot = 1;
            }
        }
    }
    g_xr.have_eyes = 1;
}

/* session state changes (call once per frame) */
static void xr_poll(void)
{
    XrEventDataBuffer ev;
    for (;;) {
        ev.type = XR_TYPE_EVENT_DATA_BUFFER; ev.next = NULL;
        if (xrPollEvent(g_xr.inst, &ev) != XR_SUCCESS) break;
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            XrEventDataSessionStateChanged *sc = (XrEventDataSessionStateChanged *)&ev;
            g_xr.state = sc->state;
            log_msg("vr: session state %d", (int)sc->state);
            if (sc->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi = { XR_TYPE_SESSION_BEGIN_INFO };
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (xr_check(xrBeginSession(g_xr.session, &bi), "begin the session")) g_xr.running = 1;
            } else if (sc->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(g_xr.session); g_xr.running = 0;
            } else if (sc->state == XR_SESSION_STATE_EXITING || sc->state == XR_SESSION_STATE_LOSS_PENDING) {
                g_xr.running = 0;
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            log_msg("vr: the runtime is going away"); g_xr.running = 0;
        }
    }
}

/* start of a presented frame: wait for the headset (this paces the game) */
static void xr_frame_begin(void)
{
    XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
    XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };
    g_xr.in_frame = g_xr.have_image = 0;
    if (!g_xr.ok) return;
    xr_poll();
    if (!g_xr.running) return;
    g_xr.fs.type = XR_TYPE_FRAME_STATE; g_xr.fs.next = NULL;
    {   /* timing, logged every 2 s: frames, late ones, time waiting for the headset */
        static double last, wait_sum, period, t_prev;
        static int frames, late;
        double t0 = now_ms_qpc(), t1;
        if (!xr_check(xrWaitFrame(g_xr.session, &wi, &g_xr.fs), "wait for the frame")) return;
        t1 = now_ms_qpc();
        period = g_xr.fs.predictedDisplayPeriod / 1e6;
        wait_sum += t1 - t0; frames++;
        if (t_prev > 0 && period > 0 && t1 - t_prev > period * 1.5) late++;
        t_prev = t1;
        if (t1 - last > 2000) {
            if (last > 0) log_msg("vr: timing: %d frames in %.0f ms (%.1f Hz headset), %d late, waiting %.2f ms a frame",
                                  frames, t1 - last, period > 0 ? 1000 / period : 0, late, wait_sum / frames);
            last = t1; frames = late = 0; wait_sum = 0;
        }
    }
    if (!xr_check(xrBeginFrame(g_xr.session, &bi), "begin the frame")) return;
    g_xr.in_frame = 1;
    xr_read_input();
    xr_locate_views();
}

/* a new race HUD since the last one shown: into the next HUD image (a released image stays
   on show, so frames without a new HUD acquire nothing) */
static void xr_record_hud(VkCommandBuffer cmd)
{
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    VkBufferImageCopy bc;
    uint32_t idx;
    LONG seq = g_xr.hud_seq;
    (void)cmd;
    if (!g_xr.hud || !g_xr.hud_buf_ptr || seq == g_xr.hud_shown) return;
    if (!xr_check(xrAcquireSwapchainImage(g_xr.hud, &ai, &idx), "acquire the HUD image")) return;
    wi.timeout = 100000000;
    if (!xr_check(xrWaitSwapchainImage(g_xr.hud, &wi), "wait for the HUD image")) return;
    vkp_barrier(g_xr.hud_img[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    memset(&bc, 0, sizeof bc);
    bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bc.imageSubresource.layerCount = 1;
    bc.imageExtent.width = XR_HUD_W * XR_HUD_S; bc.imageExtent.height = XR_HUD_H * XR_HUD_S; bc.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cmd, g_xr.hud_buf, g_xr.hud_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
    vkp_barrier(g_xr.hud_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    (void)ri;
    g_xr.hud_shown = seq; g_xr.hud_held = 1;    /* released after the frame's commands are submitted */
}

/* a HUD panel: part (x, y, w, h) of the 320-wide HUD, height hm metres, in space sp at pose p */
static void xr_hud_quad(XrCompositionLayerQuad *q, XrSpace sp, int x, int y, int w, int h, float hm,
                        float px, float py, float pz, float tilt)
{
    memset(q, 0, sizeof *q);
    q->type = XR_TYPE_COMPOSITION_LAYER_QUAD;
    q->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q->space = sp; q->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q->subImage.swapchain = g_xr.hud;
    q->subImage.imageRect.offset.x = x * XR_HUD_S; q->subImage.imageRect.offset.y = y * XR_HUD_S;
    q->subImage.imageRect.extent.width = w * XR_HUD_S; q->subImage.imageRect.extent.height = h * XR_HUD_S;
    q->pose.orientation.x = sinf(tilt * 0.5f); q->pose.orientation.w = cosf(tilt * 0.5f);   /* about x */
    q->pose.position.x = px; q->pose.position.y = py; q->pose.position.z = pz;
    q->size.height = hm; q->size.width = hm * w / h * 1.2f;   /* HUD pixels are 1.2 wide (320x200 on 4:3) */
}

/* while the frame's commands are recorded: copy the finished game picture (rect dx,dy,dw,dh of
   the desktop image, left in PRESENT_SRC) onto the screen swapchain */
static void xr_frame_record(VkCommandBuffer cmd, VkImage desk, int dx, int dy, int dw, int dh)
{
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    VkImageBlit bl;
    if (!g_xr.in_frame || !g_xr.fs.shouldRender) return;
    if (!xr_check(xrAcquireSwapchainImage(g_xr.screen, &ai, &g_xr.cur), "acquire the screen image")) return;
    wi.timeout = 100000000;   /* 100 ms */
    if (!xr_check(xrWaitSwapchainImage(g_xr.screen, &wi), "wait for the screen image")) return;
    g_xr.have_image = 1;
    vkp_barrier(desk, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkp_barrier(g_xr.img[g_xr.cur], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (g_xr.srgb)
        vkp_barrier(g_xr.mid, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    memset(&bl, 0, sizeof bl);
    bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bl.srcSubresource.layerCount = 1;
    bl.dstSubresource = bl.srcSubresource;
    bl.srcOffsets[0].x = dx; bl.srcOffsets[0].y = dy; bl.srcOffsets[1].x = dx + dw; bl.srcOffsets[1].y = dy + dh; bl.srcOffsets[1].z = 1;
    {   /* the screen takes the picture's shape: as wide as fits 1920x1200 */
        double a = dh > 0 ? (double)dw / dh : 4.0 / 3.0;
        g_xr.rect_w = (int32_t)g_xr.screen_w; g_xr.rect_h = (int32_t)(g_xr.screen_w / a + 0.5);
        if (g_xr.rect_h > (int32_t)g_xr.screen_h) { g_xr.rect_h = (int32_t)g_xr.screen_h; g_xr.rect_w = (int32_t)(g_xr.screen_h * a + 0.5); }
    }
    bl.dstOffsets[1].x = g_xr.rect_w; bl.dstOffsets[1].y = g_xr.rect_h; bl.dstOffsets[1].z = 1;
    if (g_xr.srgb) {   /* scale into mid (UNORM to UNORM: no colour change), then copy the bytes */
        VkImageCopy cp;
        vkCmdBlitImage(cmd, desk, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_xr.mid, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &bl, VK_FILTER_LINEAR);
        vkp_barrier(g_xr.mid, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        memset(&cp, 0, sizeof cp);
        cp.srcSubresource = bl.dstSubresource; cp.dstSubresource = bl.dstSubresource;
        cp.extent.width = (uint32_t)g_xr.rect_w; cp.extent.height = (uint32_t)g_xr.rect_h; cp.extent.depth = 1;
        vkCmdCopyImage(cmd, g_xr.mid, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_xr.img[g_xr.cur], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    } else
        vkCmdBlitImage(cmd, desk, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_xr.img[g_xr.cur], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &bl, VK_FILTER_LINEAR);
    {   /* vrshot.req next to mmcda.ini: save what the headset gets as vrshot.bmp */
        static DWORD last;
        char req[MAX_PATH];
        if (!g_xr.shot && g_vk.shot_buf && GetTickCount() - last > 500) {
            last = GetTickCount();
            snprintf(req, sizeof req, "%svrshot.req", g_home);
            if (GetFileAttributesA(req) != INVALID_FILE_ATTRIBUTES) { DeleteFileA(req); g_xr.shot = 1; }
        }
        if (g_xr.shot == 1) {
            VkBufferImageCopy sc;
            memset(&sc, 0, sizeof sc);
            vkp_barrier(g_xr.img[g_xr.cur], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            sc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; sc.imageSubresource.layerCount = 1;
            sc.imageExtent.width = g_xr.screen_w; sc.imageExtent.height = g_xr.screen_h; sc.imageExtent.depth = 1;
            vkCmdCopyImageToBuffer(cmd, g_xr.img[g_xr.cur], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_vk.shot_buf, 1, &sc);
            vkp_barrier(g_xr.img[g_xr.cur], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            g_xr.shot = 2;
        }
    }
    vkp_barrier(g_xr.img[g_xr.cur], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    vkp_barrier(desk, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);    xr_record_eyes(cmd);   /* milestone 2: the race on the table */
    xr_record_hud(cmd);
}

/* after the frame's commands are submitted: hand the screen to the headset */
static void xr_frame_end(void)
{
    XrFrameEndInfo ei = { XR_TYPE_FRAME_END_INFO };
    XrCompositionLayerQuad q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    XrCompositionLayerProjectionView pv[2];
    const XrCompositionLayerBaseHeader *layers[6];
    XrCompositionLayerQuad hq[3];
    int overlay = 0;                              /* the screen over the world (paused in a camera view) */
    if (!g_xr.in_frame) return;
    if (g_xr.hud_held) {
        XrSwapchainImageReleaseInfo hri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(g_xr.hud, &hri);
        g_xr.hud_held = 0; g_xr.hud_ready = 1;
    }
    g_xr.in_frame = 0;
    if (g_xr.shot == 2) {   /* vrshot.bmp: wait for this frame, then write the buffer (RGBA or BGRA) */
        char path[MAX_PATH];
        FILE *f;
        vkWaitForFences(g_vk.dev, 1, &g_vk.fence, VK_TRUE, UINT64_MAX);
        if (g_xr.burst_n) snprintf(path, sizeof path, "%svrshot%d.bmp", g_home, g_xr.burst_n);
        else snprintf(path, sizeof path, "%svrshot.bmp", g_home);
        if ((f = fopen(path, "wb"))) {
            BITMAPFILEHEADER fh = { 0x4D42 };
            BITMAPINFOHEADER ih = { sizeof ih };
            DWORD bytes = g_xr.screen_w * g_xr.screen_h * 4, k;
            BYTE *px = (BYTE *)malloc(bytes);
            int rgba = g_xr.fmt == VK_FORMAT_R8G8B8A8_SRGB || g_xr.fmt == VK_FORMAT_R8G8B8A8_UNORM;
            if (px) {
                memcpy(px, g_vk.shot_ptr, bytes);
                if (rgba) for (k = 0; k < bytes; k += 4) { BYTE t = px[k]; px[k] = px[k + 2]; px[k + 2] = t; }
                ih.biWidth = g_xr.screen_w; ih.biHeight = -(LONG)g_xr.screen_h; ih.biPlanes = 1; ih.biBitCount = 32;
                fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + bytes;
                fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f); fwrite(px, bytes, 1, f);
                free(px);
            }
            fclose(f);
            log_msg("vr: saved what the headset was sent as %s (format %d, picture %dx%d at the top left)", path, (int)g_xr.fmt, g_xr.rect_w, g_xr.rect_h);
        }
        g_xr.shot = 0;
        if (g_xr.eyeshot && g_xr.eyeshot_ptr) {   /* the left eye (RGBA, transparent where empty: shown black) */
            DWORD bytes = g_xr.eye[0].w * g_xr.eye[0].h * 4, k;
            BYTE *px = (BYTE *)malloc(bytes);
            if (g_xr.burst_n) snprintf(path, sizeof path, "%svreye%d.bmp", g_home, g_xr.burst_n);
            else snprintf(path, sizeof path, "%svreye.bmp", g_home);
            if (px && (f = fopen(path, "wb"))) {
                BITMAPFILEHEADER fh = { 0x4D42 };
                BITMAPINFOHEADER ih = { sizeof ih };
                memcpy(px, g_xr.eyeshot_ptr, bytes);
                for (k = 0; k < bytes; k += 4) { BYTE t = px[k]; px[k] = px[k + 2]; px[k + 2] = t; }
                ih.biWidth = g_xr.eye[0].w; ih.biHeight = -(LONG)g_xr.eye[0].h; ih.biPlanes = 1; ih.biBitCount = 32;
                fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + bytes;
                fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f); fwrite(px, bytes, 1, f);
                fclose(f);
                log_msg("vr: saved the left eye as %s", path);
            }
            free(px);
            g_xr.eyeshot = 0;
        }
    }
    if (g_xr.have_image) {
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(g_xr.screen, &ri);
        q.space = g_xr.local;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = g_xr.screen;
        q.subImage.imageRect.extent.width = g_xr.rect_w;
        q.subImage.imageRect.extent.height = g_xr.rect_h;
        q.pose.orientation.w = 1;
        q.pose.position.z = -2.5f;
        q.size.height = 1.5f; q.size.width = 1.5f * g_xr.rect_w / g_xr.rect_h;   /* 16:9: 2.67 m, 4:3: 2 m */
        if (g_xr.have_eyes && g_xr.mode) {
            /* camera view: no screen in the way, except on the pause screen (0x630ed4), where it
               floats in front of you, over the world (added after the world layer below) */
            if (*(volatile int *)0x00630ED4) {
                overlay = 1;
                q.pose.position.y = -0.1f; q.pose.position.z = -1.6f;
                q.size.height = 0.9f; q.size.width = 0.9f * g_xr.rect_w / g_xr.rect_h;
            } else q.size.width = q.size.height = 0;
        } else if (g_xr.have_eyes) {   /* racing on the table: the screen behind it, higher up */
            q.pose.position.y = 0.55f; q.pose.position.z = -3.2f;
            q.size.height = 1.2f; q.size.width = 1.2f * g_xr.rect_w / g_xr.rect_h;
        }
        layers[0] = (const XrCompositionLayerBaseHeader *)&q;
        ei.layerCount = q.size.width > 0 && !overlay ? 1 : 0; ei.layers = layers;
    }
    if (g_xr.have_eyes) {
        int e;
        for (e = 0; e < 2; e++) {
            XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            xrReleaseSwapchainImage(g_xr.eye[e].sc, &ri);
            pv[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW; pv[e].next = NULL;
            pv[e].pose = g_xr.views[e].pose; pv[e].fov = g_xr.views[e].fov;
            pv[e].subImage.swapchain = g_xr.eye[e].sc;
            pv[e].subImage.imageRect.offset.x = pv[e].subImage.imageRect.offset.y = 0;
            pv[e].subImage.imageRect.extent.width = (int32_t)g_xr.eye[e].w;
            pv[e].subImage.imageRect.extent.height = (int32_t)g_xr.eye[e].h;
            pv[e].subImage.imageArrayIndex = 0;
        }
        proj.space = g_xr.local; proj.viewCount = 2; proj.views = pv;
        proj.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;   /* empty = transparent */
        layers[ei.layerCount++] = (const XrCompositionLayerBaseHeader *)&proj;
        /* the race HUD: standings and weapon on the left controller, lap and time on the right,
           and in a camera view the middle (start lights, messages) floating ahead of you */
        if (g_xr.hud_on && g_xr.hud_ready && g_race_active && g_xr.hud_h > 0) {
            int rb = g_xr.hud_h, k = 0;
            int h;
            for (h = 0; h < 2; h++) if (g_xr.hand_ok[h]) {
                /* floating [vr] hud_height above the controller, always turned to face your head */
                XrVector3f hp = g_xr.hand_pose[h].position, e0 = g_xr.views[0].pose.position, e1 = g_xr.views[1].pose.position;
                float px = hp.x, py = hp.y + g_xr.hud_lift, pz = hp.z;
                float dx = (e0.x + e1.x) * 0.5f - px, dy = (e0.y + e1.y) * 0.5f - py, dz = (e0.z + e1.z) * 0.5f - pz;
                float yaw = atan2f(dx, dz), pitch = -atan2f(dy, sqrtf(dx * dx + dz * dz));   /* +z towards the head */
                float sy = sinf(yaw * 0.5f), cy = cosf(yaw * 0.5f), sx = sinf(pitch * 0.5f), cx = cosf(pitch * 0.5f);
                XrCompositionLayerQuad *hq1 = &hq[k++];
                xr_hud_quad(hq1, g_xr.local, h ? 230 : 0, 0, h ? 90 : hud_split_l(), rb, 0.16f, px, py, pz, 0);
                hq1->pose.orientation.x = cy * sx; hq1->pose.orientation.y = sy * cx;   /* yaw(y) * pitch(x) */
                hq1->pose.orientation.z = -sy * sx; hq1->pose.orientation.w = cy * cx;
            }
            if (g_xr.mode)
                xr_hud_quad(&hq[k++], g_xr.local, hud_split_l(), 0, 230 - hud_split_l(), rb * 3 / 4, 0.68f, 0, 0.05f, -1.5f, 0);
            while (k > 0) layers[ei.layerCount++] = (const XrCompositionLayerBaseHeader *)&hq[--k];
        }
        if (overlay) layers[ei.layerCount++] = (const XrCompositionLayerBaseHeader *)&q;
        ei.layers = layers;
        g_xr.have_eyes = 0;
    }
    ei.displayTime = g_xr.fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    xr_check(xrEndFrame(g_xr.session, &ei), "end the frame");
}

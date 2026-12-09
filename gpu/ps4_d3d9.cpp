// ps4-kit's D3D9-on-Vulkan layer: seed implementation (see ps4_d3d9.h).
//
// This file owns the whole GPU stack (bootstrap -> swapchain -> the screen-space pipeline) behind
// the D3D9-shaped calls: a client drives only this header, the way a Windows program drives
// d3d9.dll - Direct3DCreate9, then the device. Every call is traced, so a client's real usage
// becomes the coverage list as the layer grows.
//
// Mapped now: Clear (TARGET), BeginScene/EndScene, Present (kit swapchain, vsync),
// DrawPrimitiveUP (FVF XYZRHW|DIFFUSE - the UI/2D path), SetRenderState, SetTransform,
// TestCooperativeLevel. Grown next: textures, index draws, real transforms, depth, blending.

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <cstring>
#include <vector>

#include "ps4_d3d9.h"
#include <cstdarg>
#include <cstdio>

#include "ps4_kit_diag.h"
#include "ps4_vk_wsi.h"
#include "rhw.vert.h"
#include "solid.frag.h"
#include "rhw_tex.vert.h"
#include "textured.frag.h"

// Log lines go to ps4_d3d9_set_log()'s hook, or to the kit's boot trace when none is set.
static void (*s_log)(const char* line) = nullptr;
extern "C" void ps4_d3d9_set_log(void (*log)(const char* line)) { s_log = log; }

static void d3d9_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void d3d9_log(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (s_log)
        s_log(line);
    else
        ps4_boot_trace(line);
}

#define VK_CHECK(call)                                                                          \
    do {                                                                                        \
        VkResult r_ = (call);                                                                   \
        if (r_ != VK_SUCCESS) {                                                                 \
            d3d9_log("[E] d3d9: %s failed: %d", #call, (int)r_);                              \
            return D3DERR_INVALIDCALL;                                                          \
        }                                                                                       \
    } while (0)

extern "C" {

constexpr uint32_t kWidth = 1920, kHeight = 1080;

// FVF_XYZRHW|DIFFUSE is exactly 16 bytes: screen pixels, depth 0..1, D3DCOLOR (ARGB in bytes 3..0).
struct RhwVertex {
    float x, y, z;
    uint32_t color;
};
// FVF_XYZRHW|DIFFUSE|TEX1 adds two floats of texture coordinates (28 bytes a vertex).
struct RhwTexVertex {
    float x, y, z, rhw;
    uint32_t color;
    float u, v;
};

static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr gdpa;
static VkInstance instance;
static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queue;
static uint32_t queue_family;

// Every Vulkan entry point the layer may call, once: declared, loaded, and checked at
// startup - an unloaded one is traced by name instead of crashing on a NULL pointer later.
#define DEV_FNS(X) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceProperties) \
    X(vkEnumeratePhysicalDevices) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
    X(vkCmdPushConstants) X(vkCreateSwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkCreateImageView) \
    X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkCreateCommandPool) \
    X(vkAllocateCommandBuffers) X(vkResetCommandPool) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) \
    X(vkQueueSubmit) X(vkCreateSemaphore) X(vkCreateFence) \
    X(vkWaitForFences) X(vkResetFences) X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkCreateGraphicsPipelines) \
    X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) \
    X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkDestroyBuffer) X(vkFreeMemory) X(vkGetDeviceQueue) \
    X(vkCreateHeadlessSurfaceEXT) X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkCreateImage) \
    X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkGetImageSubresourceLayout) \
    X(vkCreateSampler) X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkDestroyImage) \
    X(vkDestroySampler) X(vkDestroyImageView) X(vkDestroyDescriptorPool) \
    X(vkCmdBindDescriptorSets) X(vkCmdBindPipeline) X(vkCmdSetViewport) \
    X(vkCmdSetScissor) X(vkCmdBindVertexBuffers) X(vkCmdDraw)
#define DEVFN(fn) static PFN_##fn p_##fn;
DEV_FNS(DEVFN)
#undef DEVFN

static VkSurfaceKHR surface;
static VkSwapchainKHR swapchain;
static VkRenderPass render_pass;
static std::vector<VkImageView> views;
static std::vector<VkFramebuffer> framebuffers;

struct Frame {
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkSemaphore acquired;
    VkSemaphore rendered;
    VkFence fence;
};
static Frame frames[2];
static uint64_t frame_index = 0;

static VkPipelineLayout pipeline_layout;
static VkPipeline pipeline;
static VkPipelineLayout pipeline_layout_tex;
static VkPipeline pipeline_tex;
static VkDescriptorSetLayout texture_set_layout;
static VkDescriptorPool texture_pool;
static VkBuffer vertex_buffer = VK_NULL_HANDLE;
static VkDeviceMemory vertex_memory = VK_NULL_HANDLE;
static uint8_t* vertex_map = nullptr;
constexpr VkDeviceSize kVertexBufferSize = 8 * 1024 * 1024;
constexpr VkDeviceSize kVertexSlot = kVertexBufferSize / 4;  // per-frame slot, 2 MiB a frame

// The D3D9 device state the layer holds.
static VkClearColorValue clear_color{};
static bool in_scene = false;
static D3DMATRIX world_mat{}, view_mat{}, proj_mat{};
static uint32_t render_state[256] = {};
static D3DVIEWPORT9 viewport{0, 0, kWidth, kHeight, 0.0f, 1.0f};
static uint32_t current_fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
static IDirect3DTexture9* bound_texture = nullptr;   // stage 0 only, until a client needs more

// --------------------------------------------------------------------------------------------
// Vulkan bootstrap (kit-test's proven order), private to the layer.

constexpr float d3d_color_r(uint32_t c) { return (float)((c >> 16) & 0xff) / 255.0f; }
constexpr float d3d_color_g(uint32_t c) { return (float)((c >> 8) & 0xff) / 255.0f; }
constexpr float d3d_color_b(uint32_t c) { return (float)(c & 0xff) / 255.0f; }
constexpr float d3d_color_a(uint32_t c) { return (float)((c >> 24) & 0xff) / 255.0f; }

static bool find_graphics_queue(VkPhysicalDevice pd, uint32_t* family) {
    uint32_t families = 0;
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &families, nullptr);
    std::vector<VkQueueFamilyProperties> fam(families);
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &families, fam.data());
    for (uint32_t i = 0; i < families; i++)
        if (fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { *family = i; return true; }
    return false;
}

static HRESULT make_swapchain() {
    VkHeadlessSurfaceCreateInfoEXT hci{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    VK_CHECK(p_vkCreateHeadlessSurfaceEXT(instance, &hci, nullptr, &surface));
    uint32_t nformats = 0;
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &nformats, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(nformats);
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &nformats, formats.data());
    VkFormat format = nformats ? formats[0].format : VK_FORMAT_R8G8B8A8_UNORM;

    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = surface;
    sci.minImageCount = 3;
    sci.imageFormat = format;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = {kWidth, kHeight};
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;
    VK_CHECK(p_vkCreateSwapchainKHR(device, &sci, nullptr, &swapchain));
    uint32_t nimages = 0;
    p_vkGetSwapchainImagesKHR(device, swapchain, &nimages, nullptr);
    std::vector<VkImage> images(nimages);
    p_vkGetSwapchainImagesKHR(device, swapchain, &nimages, images.data());

    VkAttachmentDescription color{};
    color.format = format;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &color;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    VK_CHECK(p_vkCreateRenderPass(device, &rpi, nullptr, &render_pass));

    for (VkImage image : images) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view;
        VK_CHECK(p_vkCreateImageView(device, &vci, nullptr, &view));
        views.push_back(view);
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = render_pass;
        fci.attachmentCount = 1;
        fci.pAttachments = &view;
        fci.width = kWidth;
        fci.height = kHeight;
        fci.layers = 1;
        VkFramebuffer fb;
        VK_CHECK(p_vkCreateFramebuffer(device, &fci, nullptr, &fb));
        framebuffers.push_back(fb);
    }

    for (Frame& f : frames) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = queue_family;
        VK_CHECK(p_vkCreateCommandPool(device, &pci, nullptr, &f.pool));
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = f.pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VK_CHECK(p_vkAllocateCommandBuffers(device, &cai, &f.cmd));
        VkSemaphoreCreateInfo sci2{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(p_vkCreateSemaphore(device, &sci2, nullptr, &f.acquired));
        VK_CHECK(p_vkCreateSemaphore(device, &sci2, nullptr, &f.rendered));
        VkFenceCreateInfo fci2{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci2.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(p_vkCreateFence(device, &fci2, nullptr, &f.fence));
    }
    d3d9_log("d3d9: swapchain %u image(s) %ux%u format %d", nimages, kWidth, kHeight, (int)format);
    return D3D_OK;
}

static HRESULT make_rhw_pipeline() {
    VkShaderModule vs, fs;
    VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mci.codeSize = sizeof(rhw_vert);
    mci.pCode = rhw_vert;
    VK_CHECK(p_vkCreateShaderModule(device, &mci, nullptr, &vs));
    mci.codeSize = sizeof(solid_frag);
    mci.pCode = solid_frag;
    VK_CHECK(p_vkCreateShaderModule(device, &mci, nullptr, &fs));

    // Push block (rhw.vert): the viewport in pixels, for the D3D9 screen-space -> clip map.
    struct Push { float width, height; };
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    lci.pushConstantRangeCount = 1;
    lci.pPushConstantRanges = &range;
    VK_CHECK(p_vkCreatePipelineLayout(device, &lci, nullptr, &pipeline_layout));

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main"};
    VkVertexInputBindingDescription binding{0, sizeof(RhwVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[3] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(RhwVertex, x)},   // x,y,z: pixels + depth
        {1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(RhwVertex, color)}, // D3DCOLOR bytes -> 0..1
    };
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &binding;
    vi.vertexAttributeDescriptionCount = 2;
    vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = VK_FALSE;   // no depth attachment yet; SetRenderState(D3DRS_ZENABLE) traces
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pci.stageCount = 2;
    pci.pStages = stages;
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vp;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pDepthStencilState = &depth;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = &ds;
    pci.layout = pipeline_layout;
    pci.renderPass = render_pass;
    VK_CHECK(p_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pci, nullptr, &pipeline));
    p_vkDestroyShaderModule(device, vs, nullptr);
    p_vkDestroyShaderModule(device, fs, nullptr);

    // The mapped vertex buffer DrawPrimitiveUP fills.
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = kVertexBufferSize;
    bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VK_CHECK(p_vkCreateBuffer(device, &bci, nullptr, &vertex_buffer));
    VkMemoryRequirements req;
    p_vkGetBufferMemoryRequirements(device, vertex_buffer, &req);
    uint32_t mem_type = 3;  // kit-test's host-visible type on Liverpool (wsi picks type 3 for images)
    VkPhysicalDeviceMemoryProperties memprops;
    p_vkGetPhysicalDeviceMemoryProperties(physical, &memprops);
    for (uint32_t t = 0; t < memprops.memoryTypeCount; t++) {
        VkMemoryType mt = memprops.memoryTypes[t];
        if ((req.memoryTypeBits & (1u << t)) && (mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            (mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            mem_type = t;
            break;
        }
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = kVertexBufferSize;
    mai.memoryTypeIndex = mem_type;
    VK_CHECK(p_vkAllocateMemory(device, &mai, nullptr, &vertex_memory));
    VK_CHECK(p_vkBindBufferMemory(device, vertex_buffer, vertex_memory, 0));
    VK_CHECK(p_vkMapMemory(device, vertex_memory, 0, kVertexBufferSize, 0, (void**)&vertex_map));

    d3d9_log("d3d9: rhw|diffuse pipeline ready, %u KiB vertex buffer", unsigned(kVertexBufferSize / 1024));
    return D3D_OK;
}

// --------------------------------------------------------------------------------------------
// The COM-shaped interfaces. The vtables hold the implemented methods at their d3d9.h slots;
// unwired slots are NULL so a future caller faults at a nameable place, and each first call of a
// stub method traces - a client's usage builds the TODO list by itself.

// The textured pipeline: rhw+uv vertices, the texture's combined image sampler in set 0.
static HRESULT make_tex_pipeline() {
    VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 1;
    lci.pBindings = &binding;
    VK_CHECK(p_vkCreateDescriptorSetLayout(device, &lci, nullptr, &texture_set_layout));

    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = 64;
    pci.poolSizeCount = 1;
    pci.pPoolSizes = &size;
    VK_CHECK(p_vkCreateDescriptorPool(device, &pci, nullptr, &texture_pool));

    VkShaderModule vs, fs;
    VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mci.codeSize = sizeof(rhw_tex_vert);
    mci.pCode = rhw_tex_vert;
    VK_CHECK(p_vkCreateShaderModule(device, &mci, nullptr, &vs));
    mci.codeSize = sizeof(textured_frag);
    mci.pCode = textured_frag;
    VK_CHECK(p_vkCreateShaderModule(device, &mci, nullptr, &fs));

    struct Push { float width, height; };
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &texture_set_layout;
    VK_CHECK(p_vkCreatePipelineLayout(device, &pli, nullptr, &pipeline_layout_tex));

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main"};
    VkVertexInputBindingDescription vb{0, sizeof(RhwTexVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[3] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(RhwTexVertex, x)},   // x,y,z,rhw
        {1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(RhwTexVertex, color)},
        {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(RhwTexVertex, u)},         // uv
    };
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 3;
    vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = VK_FALSE;
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpi.stageCount = 2;
    gpi.pStages = stages;
    gpi.pVertexInputState = &vi;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vp;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pDepthStencilState = &depth;
    gpi.pColorBlendState = &cb;
    gpi.pDynamicState = &ds;
    gpi.layout = pipeline_layout_tex;
    gpi.renderPass = render_pass;
    VK_CHECK(p_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipeline_tex));
    p_vkDestroyShaderModule(device, vs, nullptr);
    p_vkDestroyShaderModule(device, fs, nullptr);
    d3d9_log("d3d9: textured pipeline ready");
    return D3D_OK;
}

struct D3D9State : IDirect3D9 { };
struct DeviceState : IDirect3DDevice9 { };

static D3D9State s_d3d9;
static DeviceState s_device;

typedef HRESULT (*Fn0)(void*);
// Slots follow IDirect3D9's declaration order in d3d9.h's reference (subset).
static const void* d3d9_vtable[] = {
    (const void*)nullptr,  // QueryInterface
    (const void*)nullptr,  // AddRef
    (const void*)nullptr,  // Release
};

// IDirect3DDevice9 slots the subset fills (d3d9.h order): Clear(43)... precise slot numbers are
// documented in the header; clients call through the typed wrappers, so the table is wired
// by slot for the ones done and NULL for the rest.
enum DeviceSlots {
    SLOT_TEST_COOP = 3, SLOT_BEGIN_SCENE = 6, SLOT_END_SCENE = 7, SLOT_CLEAR = 43,
    SLOT_SET_TRANSFORM = 44, SLOT_SET_RS = 60, SLOT_DRAW_PRIM_UP = 84, SLOT_PRESENT = 17,
};

static HRESULT d3d_clear(void* self, uint32_t flags, uint32_t color, float z, uint32_t stencil) {
    (void)self; (void)z; (void)stencil;  // z/stencil: no depth attachment yet
    if (flags & D3DCLEAR_TARGET) {
        clear_color.float32[0] = d3d_color_r(color);
        clear_color.float32[1] = d3d_color_g(color);
        clear_color.float32[2] = d3d_color_b(color);
        clear_color.float32[3] = d3d_color_a(color);
        if (flags & ~D3DCLEAR_TARGET)
            d3d9_log("d3d9: Clear with extra flags 0x%x (no depth buffer yet)", flags & ~D3DCLEAR_TARGET);
    } else {
        d3d9_log("d3d9: Clear flags 0x%x without TARGET (depth path TODO)", flags);
    }
    return D3D_OK;
}

static HRESULT d3d_begin_scene(void* self) {
    (void)self;
    if (in_scene) d3d9_log("d3d9: BeginScene while already in scene");
    in_scene = true;
    return D3D_OK;
}

static HRESULT d3d_end_scene(void* self) {
    (void)self;
    if (!in_scene) d3d9_log("d3d9: EndScene without BeginScene");
    in_scene = false;
    return D3D_OK;
}

// Draws recorded per frame: DrawPrimitiveUP fills the frame's vertex slot and queues the range;
// Present records them all inside the render pass. 256 draws a frame to start.
struct D3D9Texture : IDirect3DTexture9 {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
};

struct DrawRecord { VkDeviceSize offset; uint32_t count; bool textured; };
static DrawRecord draw_list[256];
static uint32_t draw_count = 0;
static VkDeviceSize draw_cursor = 0;

static uint32_t host_memory_type(uint32_t required_bits, bool coherent) {
    VkPhysicalDeviceMemoryProperties memprops;
    p_vkGetPhysicalDeviceMemoryProperties(physical, &memprops);
    for (uint32_t t = 0; t < memprops.memoryTypeCount; t++) {
        const VkMemoryType mt = memprops.memoryTypes[t];
        const bool ok = (required_bits & (1u << t)) && (mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                        (!coherent || (mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        if (ok)
            return t;
    }
    return memprops.memoryTypeCount;  // caller fails visibly
}

static HRESULT d3d_draw_prim_up(void* self, uint32_t prim, uint32_t count, const void* data, uint32_t stride) {
    (void)self;
    if (prim != D3DPT_TRIANGLELIST) {
        d3d9_log("d3d9: DrawPrimitiveUP prim %u (TODO: only TRIANGLELIST)", prim);
        return D3DERR_INVALIDCALL;
    }
    const bool textured = (current_fvf & D3DFVF_TEX1) != 0;
    const uint32_t expected = textured ? sizeof(RhwTexVertex) : sizeof(RhwVertex);
    if (stride != expected) {
        d3d9_log("d3d9: DrawPrimitiveUP stride %u, expected %u (FVF 0x%x)", stride, expected, current_fvf);
        return D3DERR_INVALIDCALL;
    }
    if (textured && !bound_texture) {
        d3d9_log("d3d9: textured draw with no texture bound (stage 0)");
        return D3DERR_INVALIDCALL;
    }
    const VkDeviceSize bytes = VkDeviceSize(count) * stride;
    const VkDeviceSize base = (frame_index & 1) * kVertexSlot;
    if (draw_cursor + bytes > kVertexSlot || draw_count >= 256) {
        d3d9_log("[E] d3d9: DrawPrimitiveUP: frame's vertex slot/draw list full (%u draws)", draw_count);
        return D3DERR_INVALIDCALL;
    }
    memcpy(vertex_map + base + draw_cursor, data, size_t(bytes));
    draw_list[draw_count++] = {base + draw_cursor, count, textured};
    draw_cursor += bytes;
    return D3D_OK;
}

static HRESULT d3d_set_rs(void* self, uint32_t state, uint32_t value) {
    (void)self;
    if (state < 256)
        render_state[state] = value;
    if (state != D3DRS_ZENABLE)   // the noisy default-change ones stay quiet
        d3d9_log("d3d9: SetRenderState(%u, 0x%x)", state, value);
    return D3D_OK;
}

static HRESULT d3d_set_transform(void* self, uint32_t which, const D3DMATRIX* m) {
    (void)self;
    D3DMATRIX* slot = which == D3DTS_WORLD ? &world_mat : which == D3DTS_VIEW ? &view_mat : which == D3DTS_PROJECTION ? &proj_mat : nullptr;
    if (slot && m)
        *slot = *m;
    d3d9_log("d3d9: SetTransform(%u)%s", which, slot ? "" : " (slot TODO)");
    return D3D_OK;
}

static HRESULT d3d_test_coop(void* self) {
    (void)self;
    return S_OK;
}

HRESULT d3d_present_impl(void* self) {
    (void)self;
    Frame& f = frames[frame_index & 1];
    p_vkWaitForFences(device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    p_vkResetFences(device, 1, &f.fence);

    uint32_t image = 0;
    VkResult acq = p_vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &image);
    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
        d3d9_log("[E] d3d9: vkAcquireNextImageKHR: %d", (int)acq);
        return D3DERR_INVALIDCALL;
    }

    p_vkResetCommandPool(device, f.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(p_vkBeginCommandBuffer(f.cmd, &bi));

    VkClearValue clear{};
    clear.color = clear_color;
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = render_pass;
    rbi.framebuffer = framebuffers[image];
    rbi.renderArea = {{0, 0}, {kWidth, kHeight}};
    rbi.clearValueCount = 1;
    rbi.pClearValues = &clear;
    p_vkCmdBeginRenderPass(f.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);

    // The frame's recorded draws: color pipeline for plain rhw|diffuse, the textured one for TEX1.
    if (draw_count) {
        VkViewport vp{0, 0, float(kWidth), float(kHeight), 0, 1};
        VkRect2D sc{{0, 0}, {kWidth, kHeight}};
        p_vkCmdSetViewport(f.cmd, 0, 1, &vp);
        p_vkCmdSetScissor(f.cmd, 0, 1, &sc);
        struct Push { float width, height; } push{kWidth, kHeight};
        VkBuffer vbs[1] = {vertex_buffer};
        VkPipeline bound_pipe = VK_NULL_HANDLE;
        VkPipelineLayout bound_layout = VK_NULL_HANDLE;
        for (uint32_t d = 0; d < draw_count; d++) {
            const DrawRecord& rec = draw_list[d];
            if (rec.textured && bound_pipe != pipeline_tex) {
                p_vkCmdBindPipeline(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_tex);
                p_vkCmdPushConstants(f.cmd, pipeline_layout_tex, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof push, &push);
                p_vkCmdBindDescriptorSets(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_tex, 0, 1,
                                          &reinterpret_cast<struct D3D9Texture*>(bound_texture)->set, 0, nullptr);
                bound_pipe = pipeline_tex;
                bound_layout = pipeline_layout_tex;
            } else if (!rec.textured && bound_pipe != pipeline) {
                p_vkCmdBindPipeline(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                p_vkCmdPushConstants(f.cmd, pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof push, &push);
                bound_pipe = pipeline;
                bound_layout = pipeline_layout;
            }
            (void)bound_layout;
            VkDeviceSize offsets[1] = {rec.offset};
            p_vkCmdBindVertexBuffers(f.cmd, 0, 1, vbs, offsets);
            p_vkCmdDraw(f.cmd, rec.count, 1, 0, 0);
        }
        draw_count = 0;
        draw_cursor = 0;
    }
    p_vkCmdEndRenderPass(f.cmd);
    VK_CHECK(p_vkEndCommandBuffer(f.cmd));

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f.acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &f.rendered;
    VK_CHECK(p_vkQueueSubmit(queue, 1, &si, f.fence));
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &f.rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &image;
    VkResult pr = p_vkQueuePresentKHR(queue, &pi);
    if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) {
        d3d9_log("[E] d3d9: vkQueuePresentKHR: %d", (int)pr);
        return D3DERR_INVALIDCALL;
    }
    frame_index++;
    return D3D_OK;
}

// --- Direct3DCreate9 and the device creation ---------------------------------------------------

IDirect3D9* Direct3DCreate9(uint32_t sdk_version) {
    d3d9_log("d3d9: Direct3DCreate9(sdk %u) -> RADV-on-GNM layer", sdk_version);
    return &s_d3d9;
}

// IDirect3D9::CreateDevice, reached through the vtable; clients call the
// typed wrapper below until the vtable is fully wired.
HRESULT D3D9_CreateDevice(IDirect3D9* self, uint32_t adapter, uint32_t device_type, void* focus_window,
                          uint32_t behavior, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    (void)self; (void)adapter; (void)device_type; (void)focus_window; (void)behavior; (void)pp;
    if (!out)
        return D3DERR_INVALIDCALL;

    gipa = ps4kit::vk_get_instance_proc_addr_fn();
    auto create_instance = (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance");
    const char* exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ps4-kit d3d9";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = exts;
    VK_CHECK(create_instance(&ici, nullptr, &instance));
#define LOAD(fn) p_##fn = (PFN_##fn)gipa(instance, #fn)
    LOAD(vkCreateHeadlessSurfaceEXT);
    LOAD(vkGetPhysicalDeviceSurfaceFormatsKHR);
    LOAD(vkGetPhysicalDeviceMemoryProperties);
    LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
#undef LOAD

    uint32_t count = 1;
    p_vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    VK_CHECK(p_vkEnumeratePhysicalDevices(instance, &count, &physical));
    p_vkGetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)gipa(instance, "vkGetPhysicalDeviceProperties");
    VkPhysicalDeviceProperties props;
    p_vkGetPhysicalDeviceProperties(physical, &props);
    d3d9_log("d3d9: adapter: %s", props.deviceName);

    if (!find_graphics_queue(physical, &queue_family)) {
        d3d9_log("[E] d3d9: no graphics queue");
        return D3DERR_INVALIDCALL;
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char* dexts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dexts;
    p_vkCreateDevice = (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    p_vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    gdpa = p_vkGetDeviceProcAddr;
    VK_CHECK(p_vkCreateDevice(physical, &dci, nullptr, &device));
#define LOAD_DEV(fn) p_##fn = (PFN_##fn)gdpa(device, #fn)
    LOAD_DEV(vkCreateSwapchainKHR); LOAD_DEV(vkGetSwapchainImagesKHR); LOAD_DEV(vkAcquireNextImageKHR);
    LOAD_DEV(vkQueuePresentKHR); LOAD_DEV(vkCreateImageView); LOAD_DEV(vkCreateRenderPass);
    LOAD_DEV(vkCreateFramebuffer); LOAD_DEV(vkCreateCommandPool); LOAD_DEV(vkAllocateCommandBuffers);
    LOAD_DEV(vkResetCommandPool); LOAD_DEV(vkBeginCommandBuffer); LOAD_DEV(vkEndCommandBuffer);
    LOAD_DEV(vkCmdBeginRenderPass); LOAD_DEV(vkCmdEndRenderPass); LOAD_DEV(vkQueueSubmit);
    LOAD_DEV(vkCreateSemaphore); LOAD_DEV(vkCreateFence); LOAD_DEV(vkWaitForFences); LOAD_DEV(vkResetFences);
    LOAD_DEV(vkCreateShaderModule); LOAD_DEV(vkDestroyShaderModule); LOAD_DEV(vkCreatePipelineLayout);
    LOAD_DEV(vkCreateGraphicsPipelines); LOAD_DEV(vkCreateBuffer); LOAD_DEV(vkGetBufferMemoryRequirements);
    LOAD_DEV(vkAllocateMemory); LOAD_DEV(vkBindBufferMemory); LOAD_DEV(vkMapMemory); LOAD_DEV(vkUnmapMemory);
    LOAD_DEV(vkDestroyBuffer); LOAD_DEV(vkFreeMemory); LOAD_DEV(vkGetDeviceQueue);
    LOAD_DEV(vkCmdBindPipeline); LOAD_DEV(vkCmdSetViewport); LOAD_DEV(vkCmdSetScissor);
    LOAD_DEV(vkCmdBindVertexBuffers); LOAD_DEV(vkCmdDraw); LOAD_DEV(vkCmdPushConstants);
    LOAD_DEV(vkCreateImage); LOAD_DEV(vkGetImageMemoryRequirements); LOAD_DEV(vkBindImageMemory);
    LOAD_DEV(vkGetImageSubresourceLayout); LOAD_DEV(vkCreateSampler); LOAD_DEV(vkCreateDescriptorSetLayout);
    LOAD_DEV(vkCreateDescriptorPool); LOAD_DEV(vkAllocateDescriptorSets); LOAD_DEV(vkUpdateDescriptorSets);
    LOAD_DEV(vkDestroyImage); LOAD_DEV(vkDestroySampler); LOAD_DEV(vkDestroyImageView);
    LOAD_DEV(vkDestroyDescriptorPool); LOAD_DEV(vkCmdBindDescriptorSets);
#undef LOAD_DEV
    p_vkGetDeviceQueue(device, queue_family, 0, &queue);

    // Every entry point the layer calls must be loaded NOW, by name: a missed LOAD_DEV used to be
    // a rip-0x0 crash on the first frame (push constants, then descriptor calls, both hit that).
    bool all_loaded = true;
#define CHECK_FN(fn) if (!p_##fn) { d3d9_log("[E] d3d9: %s not loaded (LOAD_DEV list incomplete)", #fn); all_loaded = false; }
    DEV_FNS(CHECK_FN)
#undef CHECK_FN
    if (!all_loaded)
        return D3DERR_INVALIDCALL;

    HRESULT hr = make_swapchain();
    if (hr != D3D_OK) return hr;
    hr = make_rhw_pipeline();
    if (hr != D3D_OK) return hr;
    hr = make_tex_pipeline();
    if (hr != D3D_OK) return hr;

    *out = &s_device;
    d3d9_log("d3d9: device created (%ux%u, D3D9-on-RADV)", kWidth, kHeight);
    return D3D_OK;
}

// The typed wrappers clients use; the vtable wiring for direct COM calls comes with the first
// client that makes them (the wrappers stay as the layer's internal surface).
HRESULT D3D9_SetFVF(IDirect3DDevice9* dev, uint32_t fvf) {
    (void)dev;
    static const uint32_t known = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
    if (fvf & ~known) {
        d3d9_log("d3d9: SetFVF(0x%x): unhandled bits 0x%x (TODO list grows)", fvf, fvf & ~known);
        return D3DERR_INVALIDCALL;
    }
    current_fvf = fvf;
    return D3D_OK;
}

HRESULT D3D9_SetTexture(IDirect3DDevice9* dev, uint32_t stage, IDirect3DTexture9* tex) {
    (void)dev;
    if (stage != 0) {
        d3d9_log("d3d9: SetTexture(stage %u) TODO", stage);
        return D3DERR_INVALIDCALL;
    }
    bound_texture = tex;
    return D3D_OK;
}

// The texture object: linear-tiled, host-visible image (unified memory - no staging pass needed).
HRESULT D3D9_CreateTexture(IDirect3DDevice9* dev, uint32_t width, uint32_t height, D3DFORMAT format,
                           const void* bits, IDirect3DTexture9** out) {
    (void)dev;
    if (!out || (format != D3DFMT_A8R8G8B8 && format != D3DFMT_X8R8G8B8)) {
        d3d9_log("d3d9: CreateTexture: format %d TODO", (int)format);
        return D3DERR_INVALIDCALL;
    }
    D3D9Texture* tex = new D3D9Texture();
    tex->width = width;
    tex->height = height;

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;   // D3DFMT_*R8G8B8 memory order
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_LINEAR;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
    VK_CHECK(p_vkCreateImage(device, &ici, nullptr, &tex->image));

    VkMemoryRequirements req;
    p_vkGetImageMemoryRequirements(device, tex->image, &req);
    const uint32_t mem_type = host_memory_type(req.memoryTypeBits, true);
    if (mem_type >= 32) {
        d3d9_log("[E] d3d9: CreateTexture: no host-visible memory type (bits 0x%x)", req.memoryTypeBits);
        return D3DERR_INVALIDCALL;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_type;
    VK_CHECK(p_vkAllocateMemory(device, &mai, nullptr, &tex->memory));
    VK_CHECK(p_vkBindImageMemory(device, tex->image, tex->memory, 0));

    // Copy the bits honouring the linear layout's row pitch.
    VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout;
    p_vkGetImageSubresourceLayout(device, tex->image, &sub, &layout);
    uint8_t* map = nullptr;
    VK_CHECK(p_vkMapMemory(device, tex->memory, 0, VK_WHOLE_SIZE, 0, (void**)&map));
    const uint8_t* src = (const uint8_t*)bits;
    for (uint32_t row = 0; row < height; row++)
        memcpy(map + layout.offset + VkDeviceSize(row) * layout.rowPitch, src + VkDeviceSize(row) * width * 4, size_t(width) * 4);
    p_vkUnmapMemory(device, tex->memory);

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = tex->image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = ici.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(p_vkCreateImageView(device, &vci, nullptr, &tex->view));
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 1.0f;
    VK_CHECK(p_vkCreateSampler(device, &sci, nullptr, &tex->sampler));

    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = texture_pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &texture_set_layout;
    VK_CHECK(p_vkAllocateDescriptorSets(device, &dai, &tex->set));
    VkDescriptorImageInfo dii{tex->sampler, tex->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = tex->set;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.descriptorCount = 1;
    write.pImageInfo = &dii;
    p_vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);

    d3d9_log("d3d9: texture %ux%u created (linear, host-visible)", width, height);
    *out = tex;
    return D3D_OK;
}

HRESULT D3D9_Clear(IDirect3DDevice9* dev, uint32_t flags, uint32_t color, float z, uint32_t stencil) { return d3d_clear(dev, flags, color, z, stencil); }
HRESULT D3D9_BeginScene(IDirect3DDevice9* dev) { return d3d_begin_scene(dev); }
HRESULT D3D9_EndScene(IDirect3DDevice9* dev) { return d3d_end_scene(dev); }
HRESULT D3D9_Present(IDirect3DDevice9* dev) { return d3d_present_impl(dev); }
HRESULT D3D9_DrawPrimitiveUP(IDirect3DDevice9* dev, uint32_t prim, uint32_t count, const void* data, uint32_t stride) { return d3d_draw_prim_up(dev, prim, count, data, stride); }
HRESULT D3D9_SetRenderState(IDirect3DDevice9* dev, uint32_t state, uint32_t value) { return d3d_set_rs(dev, state, value); }
HRESULT D3D9_SetTransform(IDirect3DDevice9* dev, uint32_t which, const D3DMATRIX* m) { return d3d_set_transform(dev, which, m); }
HRESULT D3D9_TestCooperativeLevel(IDirect3DDevice9* dev) { return d3d_test_coop(dev); }

uint32_t D3D9_FrameCount() { return (uint32_t)frame_index; }

}  // extern "C"

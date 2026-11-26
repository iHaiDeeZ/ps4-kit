// ps4-kit: Direct3D 12 on the PS4 (see ps4_d3d12.h).
//
// The device is vkd3d's, made through the kit's vkGetInstanceProcAddr (RADV + ps4_vk_wsi.cpp's VideoOut
// surface and swapchain). DXGI is the part vkd3d lacks: a factory that only makes swap chains, and a swap
// chain whose back buffers are images of ours that vkd3d wraps. Their D3D12 PRESENT state is mapped to
// COPY_SOURCE (VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL), so the app's barrier into PRESENT leaves the image ready
// for the blit: Present takes vkd3d's queue (vkd3d_acquire_vk_queue: nothing else submits meanwhile), acquires
// a VideoOut image, blits the back buffer into it, submits and presents, all behind the frame's own work on
// the same queue. The back buffers can be any size (the live renderer's 1280x720); the screen is 1920x1080.
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vkd3d.h>  // vkd3d_windows.h, vkd3d_d3d12.h (IUnknown and the D3D12 IIDs: defined in libvkd3d), Vulkan

// The DXGI interface IDs are defined here: nothing in vkd3d defines them.
#undef DEFINE_GUID
#define DEFINE_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
    const GUID name = {l, w1, w2, {b1, b2, b3, b4, b5, b6, b7, b8}}
#include <vkd3d_dxgi1_4.h>
#define PS4KIT_DXGI_DEFINE_LARGE_INTEGER
#include "include/d3d/ps4_dxgi_complete.h"

#include "ps4_d3d12.h"

void ps4_boot_trace(const char* line);  // ps4-kit runtime (a weak no-op without ps4_crashlog.cpp)
void* ps4kit_vk_get_instance_proc_addr(void);  // ps4_vk_wsi.cpp
HRESULT vkd3d_signal_event(HANDLE event);      // vkd3d-utils (its header would rename D3D12CreateDevice)

#define SCREEN_W 1920u
#define SCREEN_H 1080u
#define MAX_BUFFERS 4u   // D3D12 back buffers
#define MAX_IMAGES 3u    // VideoOut images (the kit's swapchains have 2-3)
#define SLOTS 4u         // command buffers in flight (each with its fence)

static void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[ps4_d3d12] %s\n", line);
    ps4_boot_trace(line);
}

// --- Events ---------------------------------------------------------------------------------------------

static ps4_d3d12_signal_event_fn s_signal_event;

void ps4_d3d12_set_event_signaler(ps4_d3d12_signal_event_fn fn) { __atomic_store_n(&s_signal_event, fn, __ATOMIC_RELEASE); }

static HRESULT signal_event(HANDLE event) {
    const ps4_d3d12_signal_event_fn fn = __atomic_load_n(&s_signal_event, __ATOMIC_ACQUIRE);
    return fn ? (HRESULT)fn(event) : vkd3d_signal_event(event);
}

// --- vkd3d's threads ------------------------------------------------------------------------------------

void ps4_kit_name_thread(const char* name);  // ps4-kit runtime (ps4_kstate.c)
void ps4_boost_thread(void);                 // ps4-kit runtime: the kit's boost priority (650)

// libvkd3d's calls to vkd3d_set_thread_name come here (build-vkd3d.sh redirects them; vkd3d-common's own names
// nothing on the PS4): the kernel's name for the thread (the kit's kernel view, starvation guard and hang dumps).
// Each command queue's fence worker ("vkd3d_fence") sleeps until the GPU finishes a submission, then signals the
// D3D12 fence the app waits on: at the default priority it waited for a core behind busy threads of the same
// priority (GoW Ascension v00.06: four SPU workers ~85% each), and every frame's GPU wait grew by that much.
// It runs above them now, at the kit's boost priority.
void ps4_vkd3d_set_thread_name(const char* name) {
    if (!name)
        return;
    ps4_kit_name_thread(name);
    if (!strcmp(name, "vkd3d_fence"))
        ps4_boost_thread();
}

// --- The device -----------------------------------------------------------------------------------------

HRESULT __stdcall D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL minimum_feature_level, REFIID iid,
                                    void** device) {
    static const char* const instance_extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                                       VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    static const char* const device_extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    struct vkd3d_application_info application;
    struct vkd3d_instance_create_info instance_info;
    struct vkd3d_device_create_info device_info;
    (void)adapter;  // the PS4's one GPU

    memset(&application, 0, sizeof application);
    application.type = VKD3D_STRUCTURE_TYPE_APPLICATION_INFO;
    application.application_name = "ps4-kit";
    application.engine_name = "ps4-kit d3d12";
    application.api_version = VKD3D_API_VERSION_2_1;

    memset(&instance_info, 0, sizeof instance_info);
    instance_info.type = VKD3D_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instance_info.next = &application;
    instance_info.pfn_signal_event = signal_event;
    instance_info.wchar_size = sizeof(WCHAR);
    instance_info.pfn_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)ps4kit_vk_get_instance_proc_addr();
    instance_info.instance_extensions = instance_extensions;
    instance_info.instance_extension_count = 2;

    memset(&device_info, 0, sizeof device_info);
    device_info.type = VKD3D_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    device_info.minimum_feature_level = minimum_feature_level;
    device_info.instance_create_info = &instance_info;
    device_info.device_extensions = device_extensions;
    device_info.device_extension_count = 1;

    const HRESULT hr = vkd3d_create_device(&device_info, iid, device);
    say("D3D12CreateDevice (feature level %#x): vkd3d on RADV %s (hr %#x)", (unsigned)minimum_feature_level,
        SUCCEEDED(hr) ? "up" : "FAILED", (unsigned)hr);
    return hr;
}

// --- The swap chain -------------------------------------------------------------------------------------

struct vk_fns {
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    PFN_vkCreateHeadlessSurfaceEXT CreateHeadlessSurfaceEXT;
    PFN_vkDestroySurfaceKHR DestroySurfaceKHR;
    PFN_vkCreateSwapchainKHR CreateSwapchainKHR;
    PFN_vkDestroySwapchainKHR DestroySwapchainKHR;
    PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR;
    PFN_vkAcquireNextImageKHR AcquireNextImageKHR;
    PFN_vkQueuePresentKHR QueuePresentKHR;
    PFN_vkCreateImage CreateImage;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdBlitImage CmdBlitImage;
    PFN_vkCmdCopyImage CmdCopyImage;
    PFN_vkCmdClearColorImage CmdClearColorImage;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkQueueWaitIdle QueueWaitIdle;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
};

struct swapchain {
    IDXGISwapChain3 iface;
    LONG refcount;
    IDXGIFactory4* factory;
    ID3D12CommandQueue* queue;
    ID3D12Device* device;
    DXGI_SWAP_CHAIN_DESC1 desc;
    struct vk_fns vk;
    VkDevice vk_device;
    VkSurfaceKHR surface;
    VkSwapchainKHR vk_swapchain;
    uint32_t image_count;
    VkImage images[MAX_IMAGES];
    VkFormat format;      // the back buffers' and the screen's (R8G8B8A8 or B8G8R8A8)
    uint32_t buffer_count;
    VkImage buffers[MAX_BUFFERS];
    VkDeviceMemory memory[MAX_BUFFERS];
    ID3D12Resource* resources[MAX_BUFFERS];
    uint32_t current;     // GetCurrentBackBufferIndex
    VkCommandPool pool;
    VkCommandBuffer cmd[SLOTS];
    VkFence fences[SLOTS];
    uint32_t slot;
    VkOffset3D dst0, dst1;   // where a back buffer lands on the screen (letterboxed when its shape differs)
    int letterbox;
    uint64_t presents, dropped;
};

static pthread_mutex_t s_stats_lock = PTHREAD_MUTEX_INITIALIZER;
static ps4_d3d12_present_stats_t s_stats;

void ps4_d3d12_present_stats(ps4_d3d12_present_stats_t* out) {
    pthread_mutex_lock(&s_stats_lock);
    *out = s_stats;
    pthread_mutex_unlock(&s_stats_lock);
}

static struct swapchain* impl_from_swapchain(IDXGISwapChain3* iface) {
    return CONTAINING_RECORD(iface, struct swapchain, iface);
}

static int is_swapchain_iid(REFIID iid) {
    return IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDXGIObject) ||
           IsEqualGUID(iid, &IID_IDXGIDeviceSubObject) || IsEqualGUID(iid, &IID_IDXGISwapChain) ||
           IsEqualGUID(iid, &IID_IDXGISwapChain1) || IsEqualGUID(iid, &IID_IDXGISwapChain2) ||
           IsEqualGUID(iid, &IID_IDXGISwapChain3);
}

static HRESULT STDMETHODCALLTYPE sc_QueryInterface(IDXGISwapChain3* iface, REFIID iid, void** out) {
    if (is_swapchain_iid(iid)) {
        iface->lpVtbl->AddRef(iface);
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE sc_AddRef(IDXGISwapChain3* iface) {
    return (ULONG)__atomic_add_fetch(&impl_from_swapchain(iface)->refcount, 1, __ATOMIC_ACQ_REL);
}

static void swapchain_destroy(struct swapchain* sc) {
    if (sc->queue) {
        const VkQueue q = vkd3d_acquire_vk_queue(sc->queue);
        if (sc->vk.QueueWaitIdle) sc->vk.QueueWaitIdle(q);
        vkd3d_release_vk_queue(sc->queue);
    }
    for (uint32_t i = 0; i < MAX_BUFFERS; i++) {
        if (sc->resources[i]) vkd3d_resource_decref(sc->resources[i]);
        if (sc->buffers[i]) sc->vk.DestroyImage(sc->vk_device, sc->buffers[i], NULL);
        if (sc->memory[i]) sc->vk.FreeMemory(sc->vk_device, sc->memory[i], NULL);
    }
    for (uint32_t i = 0; i < SLOTS; i++)
        if (sc->fences[i]) sc->vk.DestroyFence(sc->vk_device, sc->fences[i], NULL);
    if (sc->pool) sc->vk.DestroyCommandPool(sc->vk_device, sc->pool, NULL);
    if (sc->vk_swapchain) sc->vk.DestroySwapchainKHR(sc->vk_device, sc->vk_swapchain, NULL);
    if (sc->surface) {
        const VkInstance instance = vkd3d_instance_get_vk_instance(vkd3d_instance_from_device(sc->device));
        sc->vk.DestroySurfaceKHR(instance, sc->surface, NULL);
    }
    if (sc->device) sc->device->lpVtbl->Release(sc->device);
    if (sc->queue) sc->queue->lpVtbl->Release(sc->queue);
    if (sc->factory) sc->factory->lpVtbl->Release(sc->factory);
    free(sc);
}

static ULONG STDMETHODCALLTYPE sc_Release(IDXGISwapChain3* iface) {
    struct swapchain* sc = impl_from_swapchain(iface);
    const LONG n = __atomic_sub_fetch(&sc->refcount, 1, __ATOMIC_ACQ_REL);
    if (!n) swapchain_destroy(sc);
    return (ULONG)n;
}

static HRESULT STDMETHODCALLTYPE sc_SetPrivateData(IDXGISwapChain3* iface, REFGUID name, UINT size, const void* data) {
    (void)iface; (void)name; (void)size; (void)data;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetPrivateDataInterface(IDXGISwapChain3* iface, REFGUID name, const IUnknown* unknown) {
    (void)iface; (void)name; (void)unknown;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetPrivateData(IDXGISwapChain3* iface, REFGUID name, UINT* size, void* data) {
    (void)iface; (void)name; (void)data;
    if (size) *size = 0;
    return DXGI_ERROR_NOT_FOUND;
}
static HRESULT STDMETHODCALLTYPE sc_GetParent(IDXGISwapChain3* iface, REFIID iid, void** parent) {
    struct swapchain* sc = impl_from_swapchain(iface);
    return sc->factory->lpVtbl->QueryInterface(sc->factory, iid, parent);
}
static HRESULT STDMETHODCALLTYPE sc_GetDevice(IDXGISwapChain3* iface, REFIID iid, void** device) {
    struct swapchain* sc = impl_from_swapchain(iface);
    return sc->device->lpVtbl->QueryInterface(sc->device, iid, device);
}

// Records the blit of back buffer `buffer` into VideoOut image `image` (back buffer in TRANSFER_SRC_OPTIMAL:
// its PRESENT state; the image from UNDEFINED to PRESENT_SRC).
static void record_blit(struct swapchain* sc, VkCommandBuffer cmd, uint32_t buffer, uint32_t image) {
    VkImageMemoryBarrier barrier;
    memset(&barrier, 0, sizeof barrier);
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = sc->images[image];
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    sc->vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
                              NULL, 1, &barrier);
    const VkImageSubresourceLayers layers = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    if (sc->letterbox) {
        const VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
        sc->vk.CmdClearColorImage(cmd, sc->images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                                  &barrier.subresourceRange);
        VkMemoryBarrier order;
        memset(&order, 0, sizeof order);
        order.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        order.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        order.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        sc->vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &order, 0,
                                  NULL, 0, NULL);
    }
    if (!sc->letterbox && sc->desc.Width == SCREEN_W && sc->desc.Height == SCREEN_H) {
        VkImageCopy copy;
        memset(&copy, 0, sizeof copy);
        copy.srcSubresource = layers;
        copy.dstSubresource = layers;
        copy.extent.width = SCREEN_W;
        copy.extent.height = SCREEN_H;
        copy.extent.depth = 1;
        sc->vk.CmdCopyImage(cmd, sc->buffers[buffer], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->images[image],
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    } else {
        VkImageBlit blit;
        memset(&blit, 0, sizeof blit);
        blit.srcSubresource = layers;
        blit.srcOffsets[1].x = (int32_t)sc->desc.Width;
        blit.srcOffsets[1].y = (int32_t)sc->desc.Height;
        blit.srcOffsets[1].z = 1;
        blit.dstSubresource = layers;
        blit.dstOffsets[0] = sc->dst0;
        blit.dstOffsets[1] = sc->dst1;
        sc->vk.CmdBlitImage(cmd, sc->buffers[buffer], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->images[image],
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    sc->vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0,
                              NULL, 1, &barrier);
}

// Every Present's counts, for ps4_d3d12_present_stats (an app's watchdog reads them: a frozen game is one
// whose count stands still).
static void publish_counts(const struct swapchain* sc) {
    pthread_mutex_lock(&s_stats_lock);
    s_stats.presents = sc->presents;
    s_stats.dropped = sc->dropped;
    pthread_mutex_unlock(&s_stats_lock);
}

static HRESULT STDMETHODCALLTYPE sc_Present(IDXGISwapChain3* iface, UINT sync_interval, UINT flags) {
    struct swapchain* sc = impl_from_swapchain(iface);
    if (flags & DXGI_PRESENT_TEST) return S_OK;
    const uint32_t buffer = sc->current;
    sc->current = (sc->current + 1) % sc->buffer_count;   // (as DXGI: the index moves on whatever happens)

    const VkQueue queue = vkd3d_acquire_vk_queue(sc->queue);
    uint32_t image = 0;
    // sync interval 0: no wait for an image still on screen; the frame is dropped instead
    VkResult vr = sc->vk.AcquireNextImageKHR(sc->vk_device, sc->vk_swapchain, sync_interval ? UINT64_MAX : 0,
                                             VK_NULL_HANDLE, VK_NULL_HANDLE, &image);
    if (vr == VK_NOT_READY || vr == VK_TIMEOUT) {
        vkd3d_release_vk_queue(sc->queue);
        sc->dropped++;
        publish_counts(sc);
        return S_OK;
    }
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
        vkd3d_release_vk_queue(sc->queue);
        say("Present: vkAcquireNextImageKHR failed (%d)", (int)vr);
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    const uint32_t slot = sc->slot;
    sc->slot = (slot + 1) % SLOTS;
    sc->vk.WaitForFences(sc->vk_device, 1, &sc->fences[slot], VK_TRUE, UINT64_MAX);
    sc->vk.ResetFences(sc->vk_device, 1, &sc->fences[slot]);
    VkCommandBufferBeginInfo begin;
    memset(&begin, 0, sizeof begin);
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    sc->vk.BeginCommandBuffer(sc->cmd[slot], &begin);
    record_blit(sc, sc->cmd[slot], buffer, image);
    sc->vk.EndCommandBuffer(sc->cmd[slot]);
    VkSubmitInfo submit;
    memset(&submit, 0, sizeof submit);
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &sc->cmd[slot];
    vr = sc->vk.QueueSubmit(queue, 1, &submit, sc->fences[slot]);
    if (vr == VK_SUCCESS) {
        VkPresentInfoKHR present;
        memset(&present, 0, sizeof present);
        present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.swapchainCount = 1;
        present.pSwapchains = &sc->vk_swapchain;
        present.pImageIndices = &image;
        vr = sc->vk.QueuePresentKHR(queue, &present);
    }
    vkd3d_release_vk_queue(sc->queue);
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
        say("Present: submit/present failed (%d)", (int)vr);
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    sc->presents++;
    publish_counts(sc);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetBuffer(IDXGISwapChain3* iface, UINT index, REFIID iid, void** surface) {
    struct swapchain* sc = impl_from_swapchain(iface);
    if (index >= sc->buffer_count || !sc->resources[index]) return DXGI_ERROR_INVALID_CALL;
    return sc->resources[index]->lpVtbl->QueryInterface(sc->resources[index], iid, surface);
}
static HRESULT STDMETHODCALLTYPE sc_SetFullscreenState(IDXGISwapChain3* iface, BOOL fullscreen, IDXGIOutput* target) {
    (void)iface; (void)fullscreen; (void)target;
    return S_OK;  // always the whole screen
}
static HRESULT STDMETHODCALLTYPE sc_GetFullscreenState(IDXGISwapChain3* iface, BOOL* fullscreen, IDXGIOutput** target) {
    (void)iface;
    if (fullscreen) *fullscreen = TRUE;
    if (target) *target = NULL;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetDesc(IDXGISwapChain3* iface, DXGI_SWAP_CHAIN_DESC* desc) {
    struct swapchain* sc = impl_from_swapchain(iface);
    memset(desc, 0, sizeof *desc);
    desc->BufferDesc.Width = sc->desc.Width;
    desc->BufferDesc.Height = sc->desc.Height;
    desc->BufferDesc.RefreshRate.Numerator = 60000;
    desc->BufferDesc.RefreshRate.Denominator = 1001;
    desc->BufferDesc.Format = sc->desc.Format;
    desc->SampleDesc = sc->desc.SampleDesc;
    desc->BufferUsage = sc->desc.BufferUsage;
    desc->BufferCount = sc->desc.BufferCount;
    desc->Windowed = FALSE;
    desc->SwapEffect = sc->desc.SwapEffect;
    desc->Flags = sc->desc.Flags;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_ResizeBuffers(IDXGISwapChain3* iface, UINT count, UINT w, UINT h, DXGI_FORMAT f,
                                                  UINT flags) {
    struct swapchain* sc = impl_from_swapchain(iface);
    (void)count; (void)flags;
    // the screen never changes: only a call that keeps the buffers as they are succeeds
    if ((!w || w == sc->desc.Width) && (!h || h == sc->desc.Height) && (f == DXGI_FORMAT_UNKNOWN || f == sc->desc.Format))
        return S_OK;
    say("ResizeBuffers %ux%u: not supported (the back buffers stay %ux%u)", w, h, sc->desc.Width, sc->desc.Height);
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE sc_ResizeTarget(IDXGISwapChain3* iface, const DXGI_MODE_DESC* desc) {
    (void)iface; (void)desc;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetContainingOutput(IDXGISwapChain3* iface, IDXGIOutput** output) {
    (void)iface;
    *output = NULL;
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE sc_GetFrameStatistics(IDXGISwapChain3* iface, DXGI_FRAME_STATISTICS* stats) {
    (void)iface; (void)stats;
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE sc_GetLastPresentCount(IDXGISwapChain3* iface, UINT* count) {
    *count = (UINT)impl_from_swapchain(iface)->presents;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetDesc1(IDXGISwapChain3* iface, DXGI_SWAP_CHAIN_DESC1* desc) {
    *desc = impl_from_swapchain(iface)->desc;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetFullscreenDesc(IDXGISwapChain3* iface, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) {
    (void)iface;
    memset(desc, 0, sizeof *desc);
    desc->RefreshRate.Numerator = 60000;
    desc->RefreshRate.Denominator = 1001;
    desc->Windowed = FALSE;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetHwnd(IDXGISwapChain3* iface, HWND* hwnd) {
    (void)iface;
    *hwnd = NULL;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetCoreWindow(IDXGISwapChain3* iface, REFIID iid, void** object) {
    (void)iface; (void)iid;
    *object = NULL;
    return DXGI_ERROR_INVALID_CALL;
}
static HRESULT STDMETHODCALLTYPE sc_Present1(IDXGISwapChain3* iface, UINT sync_interval, UINT flags,
                                             const DXGI_PRESENT_PARAMETERS* parameters) {
    (void)parameters;
    return sc_Present(iface, sync_interval, flags);
}
static BOOL STDMETHODCALLTYPE sc_IsTemporaryMonoSupported(IDXGISwapChain3* iface) {
    (void)iface;
    return FALSE;
}
static HRESULT STDMETHODCALLTYPE sc_GetRestrictToOutput(IDXGISwapChain3* iface, IDXGIOutput** output) {
    (void)iface;
    *output = NULL;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_SetBackgroundColor(IDXGISwapChain3* iface, const DXGI_RGBA* color) {
    (void)iface; (void)color;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetBackgroundColor(IDXGISwapChain3* iface, DXGI_RGBA* color) {
    (void)iface;
    memset(color, 0, sizeof *color);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_SetRotation(IDXGISwapChain3* iface, DXGI_MODE_ROTATION rotation) {
    (void)iface;
    return rotation == DXGI_MODE_ROTATION_IDENTITY ? S_OK : DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE sc_GetRotation(IDXGISwapChain3* iface, DXGI_MODE_ROTATION* rotation) {
    (void)iface;
    *rotation = DXGI_MODE_ROTATION_IDENTITY;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_SetSourceSize(IDXGISwapChain3* iface, UINT width, UINT height) {
    (void)iface; (void)width; (void)height;
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE sc_GetSourceSize(IDXGISwapChain3* iface, UINT* width, UINT* height) {
    struct swapchain* sc = impl_from_swapchain(iface);
    *width = sc->desc.Width;
    *height = sc->desc.Height;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_SetMaximumFrameLatency(IDXGISwapChain3* iface, UINT latency) {
    (void)iface; (void)latency;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetMaximumFrameLatency(IDXGISwapChain3* iface, UINT* latency) {
    (void)iface;
    *latency = MAX_IMAGES;
    return S_OK;
}
static HANDLE STDMETHODCALLTYPE sc_GetFrameLatencyWaitableObject(IDXGISwapChain3* iface) {
    (void)iface;
    return NULL;
}
static HRESULT STDMETHODCALLTYPE sc_SetMatrixTransform(IDXGISwapChain3* iface, const DXGI_MATRIX_3X2_F* matrix) {
    (void)iface; (void)matrix;
    return DXGI_ERROR_INVALID_CALL;
}
static HRESULT STDMETHODCALLTYPE sc_GetMatrixTransform(IDXGISwapChain3* iface, DXGI_MATRIX_3X2_F* matrix) {
    (void)iface; (void)matrix;
    return DXGI_ERROR_INVALID_CALL;
}
static UINT STDMETHODCALLTYPE sc_GetCurrentBackBufferIndex(IDXGISwapChain3* iface) {
    return impl_from_swapchain(iface)->current;
}
static HRESULT STDMETHODCALLTYPE sc_CheckColorSpaceSupport(IDXGISwapChain3* iface, DXGI_COLOR_SPACE_TYPE type, UINT* support) {
    (void)iface;
    *support = type == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_SetColorSpace1(IDXGISwapChain3* iface, DXGI_COLOR_SPACE_TYPE type) {
    (void)iface;
    return type == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE sc_ResizeBuffers1(IDXGISwapChain3* iface, UINT count, UINT w, UINT h, DXGI_FORMAT f,
                                                   UINT flags, const UINT* node_mask, IUnknown* const* present_queue) {
    (void)node_mask; (void)present_queue;
    return sc_ResizeBuffers(iface, count, w, h, f, flags);
}

static const IDXGISwapChain3Vtbl s_swapchain_vtbl = {
    .QueryInterface = sc_QueryInterface,
    .AddRef = sc_AddRef,
    .Release = sc_Release,
    .SetPrivateData = sc_SetPrivateData,
    .GetPrivateDataInterface = sc_GetPrivateDataInterface,
    .GetPrivateData = sc_GetPrivateData,
    .GetParent = sc_GetParent,
    .GetDevice = sc_GetDevice,
    .Present = sc_Present,
    .GetBuffer = sc_GetBuffer,
    .SetFullscreenState = sc_SetFullscreenState,
    .GetFullscreenState = sc_GetFullscreenState,
    .GetDesc = sc_GetDesc,
    .ResizeBuffers = sc_ResizeBuffers,
    .ResizeTarget = sc_ResizeTarget,
    .GetContainingOutput = sc_GetContainingOutput,
    .GetFrameStatistics = sc_GetFrameStatistics,
    .GetLastPresentCount = sc_GetLastPresentCount,
    .GetDesc1 = sc_GetDesc1,
    .GetFullscreenDesc = sc_GetFullscreenDesc,
    .GetHwnd = sc_GetHwnd,
    .GetCoreWindow = sc_GetCoreWindow,
    .Present1 = sc_Present1,
    .IsTemporaryMonoSupported = sc_IsTemporaryMonoSupported,
    .GetRestrictToOutput = sc_GetRestrictToOutput,
    .SetBackgroundColor = sc_SetBackgroundColor,
    .GetBackgroundColor = sc_GetBackgroundColor,
    .SetRotation = sc_SetRotation,
    .GetRotation = sc_GetRotation,
    .SetSourceSize = sc_SetSourceSize,
    .GetSourceSize = sc_GetSourceSize,
    .SetMaximumFrameLatency = sc_SetMaximumFrameLatency,
    .GetMaximumFrameLatency = sc_GetMaximumFrameLatency,
    .GetFrameLatencyWaitableObject = sc_GetFrameLatencyWaitableObject,
    .SetMatrixTransform = sc_SetMatrixTransform,
    .GetMatrixTransform = sc_GetMatrixTransform,
    .GetCurrentBackBufferIndex = sc_GetCurrentBackBufferIndex,
    .CheckColorSpaceSupport = sc_CheckColorSpaceSupport,
    .SetColorSpace1 = sc_SetColorSpace1,
    .ResizeBuffers1 = sc_ResizeBuffers1,
};

static int load_vk(struct swapchain* sc, VkInstance instance) {
    const PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)ps4kit_vk_get_instance_proc_addr();
#define INSTANCE_FN(name) (sc->vk.name = (PFN_vk##name)gipa(instance, "vk" #name))
#define DEVICE_FN(name) (sc->vk.name = (PFN_vk##name)sc->vk.GetDeviceProcAddr(sc->vk_device, "vk" #name))
    if (!INSTANCE_FN(GetDeviceProcAddr) || !INSTANCE_FN(GetPhysicalDeviceMemoryProperties) ||
        !INSTANCE_FN(CreateHeadlessSurfaceEXT) || !INSTANCE_FN(DestroySurfaceKHR))
        return 0;
    return DEVICE_FN(CreateSwapchainKHR) && DEVICE_FN(DestroySwapchainKHR) && DEVICE_FN(GetSwapchainImagesKHR) &&
           DEVICE_FN(AcquireNextImageKHR) && DEVICE_FN(QueuePresentKHR) && DEVICE_FN(CreateImage) &&
           DEVICE_FN(DestroyImage) && DEVICE_FN(GetImageMemoryRequirements) && DEVICE_FN(AllocateMemory) &&
           DEVICE_FN(FreeMemory) && DEVICE_FN(BindImageMemory) && DEVICE_FN(CreateCommandPool) &&
           DEVICE_FN(DestroyCommandPool) && DEVICE_FN(AllocateCommandBuffers) && DEVICE_FN(BeginCommandBuffer) &&
           DEVICE_FN(EndCommandBuffer) && DEVICE_FN(CmdPipelineBarrier) && DEVICE_FN(CmdBlitImage) &&
           DEVICE_FN(CmdCopyImage) && DEVICE_FN(CmdClearColorImage) && DEVICE_FN(QueueSubmit) &&
           DEVICE_FN(QueueWaitIdle) && DEVICE_FN(CreateFence) && DEVICE_FN(DestroyFence) && DEVICE_FN(WaitForFences) &&
           DEVICE_FN(ResetFences);
#undef INSTANCE_FN
#undef DEVICE_FN
}

// A back buffer: an image of ours, device-local, that vkd3d wraps as an ID3D12Resource.
static HRESULT create_buffer(struct swapchain* sc, VkPhysicalDevice physical, uint32_t i) {
    VkImageCreateInfo info;
    memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;  // (views in another format of the same class, e.g. sRGB)
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = sc->format;
    info.extent.width = sc->desc.Width;
    info.extent.height = sc->desc.Height;
    info.extent.depth = 1;
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (sc->desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult vr = sc->vk.CreateImage(sc->vk_device, &info, NULL, &sc->buffers[i]);
    if (vr != VK_SUCCESS) return E_FAIL;
    VkMemoryRequirements req;
    sc->vk.GetImageMemoryRequirements(sc->vk_device, sc->buffers[i], &req);
    VkPhysicalDeviceMemoryProperties props;
    sc->vk.GetPhysicalDeviceMemoryProperties(physical, &props);
    uint32_t type = UINT32_MAX;
    for (uint32_t t = 0; t < props.memoryTypeCount && type == UINT32_MAX; t++)
        if ((req.memoryTypeBits & (1u << t)) && (props.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = t;
    for (uint32_t t = 0; t < props.memoryTypeCount && type == UINT32_MAX; t++)
        if (req.memoryTypeBits & (1u << t)) type = t;
    VkMemoryAllocateInfo alloc;
    memset(&alloc, 0, sizeof alloc);
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = type;
    if (type == UINT32_MAX || sc->vk.AllocateMemory(sc->vk_device, &alloc, NULL, &sc->memory[i]) != VK_SUCCESS ||
        sc->vk.BindImageMemory(sc->vk_device, sc->buffers[i], sc->memory[i], 0) != VK_SUCCESS)
        return E_OUTOFMEMORY;

    struct vkd3d_image_resource_create_info wrap;
    memset(&wrap, 0, sizeof wrap);
    wrap.type = VKD3D_STRUCTURE_TYPE_IMAGE_RESOURCE_CREATE_INFO;
    wrap.vk_image = sc->buffers[i];
    wrap.desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    wrap.desc.Width = sc->desc.Width;
    wrap.desc.Height = sc->desc.Height;
    wrap.desc.DepthOrArraySize = 1;
    wrap.desc.MipLevels = 1;
    wrap.desc.Format = sc->desc.Format;
    wrap.desc.SampleDesc.Count = 1;
    wrap.desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    wrap.desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (sc->desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) wrap.desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // PRESENT = COPY_SOURCE: ready for the blit after the app's barrier into PRESENT
    wrap.flags = VKD3D_RESOURCE_INITIAL_STATE_TRANSITION | VKD3D_RESOURCE_PRESENT_STATE_TRANSITION;
    wrap.present_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    return vkd3d_create_image_resource(sc->device, &wrap, &sc->resources[i]);
}

static HRESULT swapchain_init(struct swapchain* sc, IDXGIFactory4* factory, ID3D12CommandQueue* queue,
                              const DXGI_SWAP_CHAIN_DESC1* desc) {
    sc->iface.lpVtbl = &s_swapchain_vtbl;
    sc->refcount = 1;
    sc->factory = factory;
    factory->lpVtbl->AddRef(factory);
    sc->queue = queue;
    queue->lpVtbl->AddRef(queue);
    HRESULT hr = queue->lpVtbl->GetDevice(queue, &IID_ID3D12Device, (void**)&sc->device);
    if (FAILED(hr)) return hr;
    sc->desc = *desc;
    if (!sc->desc.Width) sc->desc.Width = 1280;
    if (!sc->desc.Height) sc->desc.Height = 720;
    sc->buffer_count = desc->BufferCount < 1 ? 1 : desc->BufferCount > MAX_BUFFERS ? MAX_BUFFERS : desc->BufferCount;
    switch (desc->Format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: sc->format = VK_FORMAT_R8G8B8A8_UNORM; break;
    case DXGI_FORMAT_B8G8R8A8_UNORM: sc->format = VK_FORMAT_B8G8R8A8_UNORM; break;
    default:
        say("CreateSwapChain: back buffer format %u not supported (R8G8B8A8_UNORM, B8G8R8A8_UNORM)", (unsigned)desc->Format);
        return DXGI_ERROR_UNSUPPORTED;
    }
    sc->vk_device = vkd3d_get_vk_device(sc->device);
    const VkPhysicalDevice physical = vkd3d_get_vk_physical_device(sc->device);
    const VkInstance instance = vkd3d_instance_get_vk_instance(vkd3d_instance_from_device(sc->device));
    if (!load_vk(sc, instance)) {
        say("CreateSwapChain: Vulkan functions missing");
        return E_FAIL;
    }

    VkHeadlessSurfaceCreateInfoEXT surface_info;
    memset(&surface_info, 0, sizeof surface_info);
    surface_info.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
    VkResult vr = sc->vk.CreateHeadlessSurfaceEXT(instance, &surface_info, NULL, &sc->surface);
    if (vr != VK_SUCCESS) {
        say("CreateSwapChain: vkCreateHeadlessSurfaceEXT failed (%d)", (int)vr);
        return E_FAIL;
    }
    VkSwapchainCreateInfoKHR info;
    memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = sc->surface;
    info.minImageCount = MAX_IMAGES;
    info.imageFormat = sc->format;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent.width = SCREEN_W;
    info.imageExtent.height = SCREEN_H;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    vr = sc->vk.CreateSwapchainKHR(sc->vk_device, &info, NULL, &sc->vk_swapchain);
    if (vr != VK_SUCCESS) {
        say("CreateSwapChain: vkCreateSwapchainKHR failed (%d)", (int)vr);
        return E_FAIL;
    }
    sc->image_count = MAX_IMAGES;
    vr = sc->vk.GetSwapchainImagesKHR(sc->vk_device, sc->vk_swapchain, &sc->image_count, sc->images);
    if (vr != VK_SUCCESS && vr != VK_INCOMPLETE) return E_FAIL;

    for (uint32_t i = 0; i < sc->buffer_count; i++)
        if (FAILED(hr = create_buffer(sc, physical, i))) {
            say("CreateSwapChain: back buffer %u failed (hr %#x)", i, (unsigned)hr);
            return hr;
        }

    VkCommandPoolCreateInfo pool_info;
    memset(&pool_info, 0, sizeof pool_info);
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = vkd3d_get_vk_queue_family_index(queue);
    if (sc->vk.CreateCommandPool(sc->vk_device, &pool_info, NULL, &sc->pool) != VK_SUCCESS) return E_FAIL;
    VkCommandBufferAllocateInfo cmd_info;
    memset(&cmd_info, 0, sizeof cmd_info);
    cmd_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmd_info.commandPool = sc->pool;
    cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd_info.commandBufferCount = SLOTS;
    if (sc->vk.AllocateCommandBuffers(sc->vk_device, &cmd_info, sc->cmd) != VK_SUCCESS) return E_FAIL;
    VkFenceCreateInfo fence_info;
    memset(&fence_info, 0, sizeof fence_info);
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (uint32_t i = 0; i < SLOTS; i++)
        if (sc->vk.CreateFence(sc->vk_device, &fence_info, NULL, &sc->fences[i]) != VK_SUCCESS) return E_FAIL;

    // The back buffer's place on the screen: all of it, or the largest rectangle of the back buffer's shape
    uint32_t w = SCREEN_W, h = SCREEN_H;
    if ((uint64_t)sc->desc.Width * SCREEN_H > (uint64_t)sc->desc.Height * SCREEN_W)
        h = (uint32_t)((uint64_t)SCREEN_W * sc->desc.Height / sc->desc.Width);
    else if ((uint64_t)sc->desc.Width * SCREEN_H < (uint64_t)sc->desc.Height * SCREEN_W)
        w = (uint32_t)((uint64_t)SCREEN_H * sc->desc.Width / sc->desc.Height);
    sc->letterbox = w != SCREEN_W || h != SCREEN_H;
    sc->dst0.x = (int32_t)((SCREEN_W - w) / 2);
    sc->dst0.y = (int32_t)((SCREEN_H - h) / 2);
    sc->dst1.x = sc->dst0.x + (int32_t)w;
    sc->dst1.y = sc->dst0.y + (int32_t)h;
    sc->dst1.z = 1;

    pthread_mutex_lock(&s_stats_lock);
    memset(&s_stats, 0, sizeof s_stats);
    s_stats.back_width = sc->desc.Width;
    s_stats.back_height = sc->desc.Height;
    s_stats.screen_width = SCREEN_W;
    s_stats.screen_height = SCREEN_H;
    pthread_mutex_unlock(&s_stats_lock);
    say("swap chain: %u back buffers %ux%u (format %u) -> %u VideoOut images %ux%u%s", sc->buffer_count,
        sc->desc.Width, sc->desc.Height, (unsigned)sc->desc.Format, sc->image_count, SCREEN_W, SCREEN_H,
        sc->letterbox ? " (letterboxed)" : "");
    return S_OK;
}

// --- The factory ----------------------------------------------------------------------------------------

struct factory {
    IDXGIFactory4 iface;
    LONG refcount;
};

static struct factory* impl_from_factory(IDXGIFactory4* iface) { return CONTAINING_RECORD(iface, struct factory, iface); }

static HRESULT STDMETHODCALLTYPE f_QueryInterface(IDXGIFactory4* iface, REFIID iid, void** out) {
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDXGIObject) || IsEqualGUID(iid, &IID_IDXGIFactory) ||
        IsEqualGUID(iid, &IID_IDXGIFactory1) || IsEqualGUID(iid, &IID_IDXGIFactory2) ||
        IsEqualGUID(iid, &IID_IDXGIFactory3) || IsEqualGUID(iid, &IID_IDXGIFactory4)) {
        iface->lpVtbl->AddRef(iface);
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;  // IDXGIFactory5/6 among others: the callers fall back
}
static ULONG STDMETHODCALLTYPE f_AddRef(IDXGIFactory4* iface) {
    return (ULONG)__atomic_add_fetch(&impl_from_factory(iface)->refcount, 1, __ATOMIC_ACQ_REL);
}
static ULONG STDMETHODCALLTYPE f_Release(IDXGIFactory4* iface) {
    struct factory* f = impl_from_factory(iface);
    const LONG n = __atomic_sub_fetch(&f->refcount, 1, __ATOMIC_ACQ_REL);
    if (!n) free(f);
    return (ULONG)n;
}
static HRESULT STDMETHODCALLTYPE f_SetPrivateData(IDXGIFactory4* iface, REFGUID name, UINT size, const void* data) {
    (void)iface; (void)name; (void)size; (void)data;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_GetPrivateDataInterface(IDXGIFactory4* iface, REFGUID name, const IUnknown* unknown) {
    (void)iface; (void)name; (void)unknown;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_GetPrivateData(IDXGIFactory4* iface, REFGUID name, UINT* size, void* data) {
    (void)iface; (void)name; (void)data;
    if (size) *size = 0;
    return DXGI_ERROR_NOT_FOUND;
}
static HRESULT STDMETHODCALLTYPE f_GetParent(IDXGIFactory4* iface, REFIID iid, void** parent) {
    (void)iface; (void)iid;
    *parent = NULL;
    return E_NOINTERFACE;
}
static HRESULT STDMETHODCALLTYPE f_EnumAdapters(IDXGIFactory4* iface, UINT index, IDXGIAdapter** adapter) {
    (void)iface; (void)index;
    *adapter = NULL;
    return DXGI_ERROR_NOT_FOUND;  // no adapter objects: D3D12CreateDevice takes NULL
}
static HRESULT STDMETHODCALLTYPE f_MakeWindowAssociation(IDXGIFactory4* iface, HWND hwnd, UINT flags) {
    (void)iface; (void)hwnd; (void)flags;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_GetWindowAssociation(IDXGIFactory4* iface, HWND* hwnd) {
    (void)iface;
    *hwnd = NULL;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_CreateSwapChainForHwnd(IDXGIFactory4* iface, IUnknown* device, HWND window,
                                                          const DXGI_SWAP_CHAIN_DESC1* desc,
                                                          const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
                                                          IDXGIOutput* output, IDXGISwapChain1** out) {
    (void)window; (void)fullscreen; (void)output;
    *out = NULL;
    ID3D12CommandQueue* queue = NULL;
    if (!device || FAILED(device->lpVtbl->QueryInterface(device, &IID_ID3D12CommandQueue, (void**)&queue))) {
        say("CreateSwapChain: the device must be a D3D12 command queue");
        return DXGI_ERROR_INVALID_CALL;
    }
    struct swapchain* sc = calloc(1, sizeof *sc);
    if (!sc) {
        queue->lpVtbl->Release(queue);
        return E_OUTOFMEMORY;
    }
    const HRESULT hr = swapchain_init(sc, iface, queue, desc);
    queue->lpVtbl->Release(queue);
    if (FAILED(hr)) {
        swapchain_destroy(sc);
        return hr;
    }
    *out = (IDXGISwapChain1*)&sc->iface;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE f_CreateSwapChain(IDXGIFactory4* iface, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                                   IDXGISwapChain** out) {
    DXGI_SWAP_CHAIN_DESC1 d1;
    memset(&d1, 0, sizeof d1);
    d1.Width = desc->BufferDesc.Width;
    d1.Height = desc->BufferDesc.Height;
    d1.Format = desc->BufferDesc.Format;
    d1.SampleDesc = desc->SampleDesc;
    d1.BufferUsage = desc->BufferUsage;
    d1.BufferCount = desc->BufferCount;
    d1.SwapEffect = desc->SwapEffect;
    d1.Flags = desc->Flags;
    return f_CreateSwapChainForHwnd(iface, device, desc->OutputWindow, &d1, NULL, NULL, (IDXGISwapChain1**)out);
}
static HRESULT STDMETHODCALLTYPE f_CreateSoftwareAdapter(IDXGIFactory4* iface, HMODULE module, IDXGIAdapter** adapter) {
    (void)iface; (void)module;
    *adapter = NULL;
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE f_EnumAdapters1(IDXGIFactory4* iface, UINT index, IDXGIAdapter1** adapter) {
    (void)iface; (void)index;
    *adapter = NULL;
    return DXGI_ERROR_NOT_FOUND;
}
static BOOL STDMETHODCALLTYPE f_IsCurrent(IDXGIFactory4* iface) {
    (void)iface;
    return TRUE;
}
static BOOL STDMETHODCALLTYPE f_IsWindowedStereoEnabled(IDXGIFactory4* iface) {
    (void)iface;
    return FALSE;
}
static HRESULT STDMETHODCALLTYPE f_CreateSwapChainForCoreWindow(IDXGIFactory4* iface, IUnknown* device, IUnknown* window,
                                                                const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* output,
                                                                IDXGISwapChain1** out) {
    (void)window;
    return f_CreateSwapChainForHwnd(iface, device, NULL, desc, NULL, output, out);
}
static HRESULT STDMETHODCALLTYPE f_GetSharedResourceAdapterLuid(IDXGIFactory4* iface, HANDLE resource, LUID* luid) {
    (void)iface; (void)resource; (void)luid;
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE f_RegisterStereoStatusWindow(IDXGIFactory4* iface, HWND window, UINT msg, DWORD* cookie) {
    (void)iface; (void)window; (void)msg; (void)cookie;
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE f_RegisterStereoStatusEvent(IDXGIFactory4* iface, HANDLE event, DWORD* cookie) {
    (void)iface; (void)event; (void)cookie;
    return DXGI_ERROR_UNSUPPORTED;
}
static void STDMETHODCALLTYPE f_UnregisterStereoStatus(IDXGIFactory4* iface, DWORD cookie) { (void)iface; (void)cookie; }
static HRESULT STDMETHODCALLTYPE f_RegisterOcclusionStatusWindow(IDXGIFactory4* iface, HWND window, UINT msg,
                                                                 DWORD* cookie) {
    (void)iface; (void)window; (void)msg; (void)cookie;
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE f_RegisterOcclusionStatusEvent(IDXGIFactory4* iface, HANDLE event, DWORD* cookie) {
    (void)iface; (void)event; (void)cookie;
    return DXGI_ERROR_UNSUPPORTED;
}
static void STDMETHODCALLTYPE f_UnregisterOcclusionStatus(IDXGIFactory4* iface, DWORD cookie) { (void)iface; (void)cookie; }
static HRESULT STDMETHODCALLTYPE f_CreateSwapChainForComposition(IDXGIFactory4* iface, IUnknown* device,
                                                                 const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* output,
                                                                 IDXGISwapChain1** out) {
    return f_CreateSwapChainForHwnd(iface, device, NULL, desc, NULL, output, out);
}
static UINT STDMETHODCALLTYPE f_GetCreationFlags(IDXGIFactory4* iface) {
    (void)iface;
    return 0;
}
static HRESULT STDMETHODCALLTYPE f_EnumAdapterByLuid(IDXGIFactory4* iface, LUID luid, REFIID iid, void** adapter) {
    (void)iface; (void)luid; (void)iid;
    *adapter = NULL;
    return DXGI_ERROR_NOT_FOUND;
}
static HRESULT STDMETHODCALLTYPE f_EnumWarpAdapter(IDXGIFactory4* iface, REFIID iid, void** adapter) {
    (void)iface; (void)iid;
    *adapter = NULL;
    return DXGI_ERROR_UNSUPPORTED;
}

static const IDXGIFactory4Vtbl s_factory_vtbl = {
    .QueryInterface = f_QueryInterface,
    .AddRef = f_AddRef,
    .Release = f_Release,
    .SetPrivateData = f_SetPrivateData,
    .GetPrivateDataInterface = f_GetPrivateDataInterface,
    .GetPrivateData = f_GetPrivateData,
    .GetParent = f_GetParent,
    .EnumAdapters = f_EnumAdapters,
    .MakeWindowAssociation = f_MakeWindowAssociation,
    .GetWindowAssociation = f_GetWindowAssociation,
    .CreateSwapChain = f_CreateSwapChain,
    .CreateSoftwareAdapter = f_CreateSoftwareAdapter,
    .EnumAdapters1 = f_EnumAdapters1,
    .IsCurrent = f_IsCurrent,
    .IsWindowedStereoEnabled = f_IsWindowedStereoEnabled,
    .CreateSwapChainForHwnd = f_CreateSwapChainForHwnd,
    .CreateSwapChainForCoreWindow = f_CreateSwapChainForCoreWindow,
    .GetSharedResourceAdapterLuid = f_GetSharedResourceAdapterLuid,
    .RegisterStereoStatusWindow = f_RegisterStereoStatusWindow,
    .RegisterStereoStatusEvent = f_RegisterStereoStatusEvent,
    .UnregisterStereoStatus = f_UnregisterStereoStatus,
    .RegisterOcclusionStatusWindow = f_RegisterOcclusionStatusWindow,
    .RegisterOcclusionStatusEvent = f_RegisterOcclusionStatusEvent,
    .UnregisterOcclusionStatus = f_UnregisterOcclusionStatus,
    .CreateSwapChainForComposition = f_CreateSwapChainForComposition,
    .GetCreationFlags = f_GetCreationFlags,
    .EnumAdapterByLuid = f_EnumAdapterByLuid,
    .EnumWarpAdapter = f_EnumWarpAdapter,
};

static HRESULT create_factory(REFIID iid, void** out) {
    struct factory* f = calloc(1, sizeof *f);
    if (!f) return E_OUTOFMEMORY;
    f->iface.lpVtbl = &s_factory_vtbl;
    f->refcount = 1;
    const HRESULT hr = f->iface.lpVtbl->QueryInterface(&f->iface, iid, out);
    f->iface.lpVtbl->Release(&f->iface);
    return hr;
}

HRESULT __stdcall CreateDXGIFactory(REFIID iid, void** factory) { return create_factory(iid, factory); }
HRESULT __stdcall CreateDXGIFactory1(REFIID iid, void** factory) { return create_factory(iid, factory); }
HRESULT __stdcall CreateDXGIFactory2(UINT flags, REFIID iid, void** factory) {
    (void)flags;
    return create_factory(iid, factory);
}

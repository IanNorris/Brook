// Vulkan: device, content shader, buffers (staging, dmabuf, host import), modifier images and swapchains.
#include "pb.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#define VK_USE_PLATFORM_XCB_KHR
#define VK_USE_PLATFORM_WAYLAND_KHR
#include <vulkan/vulkan.h>
#include "content_spv.h"

#define VKC(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
    pb_log("VK_FAIL %s result=%d", #call, r_); return false; } } while (0)
#define VKF(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) pb_fail("VK_FAIL %s result=%d", #call, r_); } while (0)
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

struct pb_vk {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    uint32_t qfam;
    VkQueue queue;
    VkPhysicalDeviceMemoryProperties mem;
    VkPhysicalDeviceProperties props;
    char driver[VK_MAX_DRIVER_NAME_SIZE];
    bool ext_dmabuf, ext_modifier, ext_host, ext_drm, ext_swapchain;
    VkDeviceSize host_align;
    int render_minor;
    bool nouveau;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkDescriptorPool dpool;
    VkCommandPool cpool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkQueryPool qpool;
    double ts_ns;
    bool ts_ok;
    bool pending; /* a vk_frame submission not yet waited for */
    PFN_vkGetMemoryFdKHR get_memory_fd;
    PFN_vkGetMemoryHostPointerPropertiesEXT host_props;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT image_modifier;
};

struct push { uint32_t width, height, stride, frame, dx0, dy0, dx1, dy1, cell, work, pad0, pad1; };

static bool has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; ++i)
        if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

static int device_rank(VkPhysicalDeviceType t)
{
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return 1;
    default: return 0;
    }
}

struct pb_vk *vk_create(const struct pb_opts *o, bool x11, bool wl)
{
    struct pb_vk *vk = calloc(1, sizeof(*vk));
    const char *iext[4];
    uint32_t ni = 0;
    if (x11 || wl) iext[ni++] = VK_KHR_SURFACE_EXTENSION_NAME;
    if (x11) iext[ni++] = VK_KHR_XCB_SURFACE_EXTENSION_NAME;
    if (wl) iext[ni++] = VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "brook-presentbench",
        .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = ni, .ppEnabledExtensionNames = iext};
    VkResult r = vkCreateInstance(&ici, NULL, &vk->inst);
    if (r != VK_SUCCESS) { pb_log("VK_FAIL vkCreateInstance result=%d", r); free(vk); return NULL; }
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(vk->inst, &n, NULL);
    if (!n) { pb_log("VK_FAIL no physical devices"); vkDestroyInstance(vk->inst, NULL); free(vk); return NULL; }
    VkPhysicalDevice *list = calloc(n, sizeof(*list));
    vkEnumeratePhysicalDevices(vk->inst, &n, list);
    int best = -1, rank = -1;
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(list[i], &p);
        if (o->verbose) pb_log("device %u: %s type=%d", i, p.deviceName, p.deviceType);
        if (o->device_index >= 0) { if ((int)i == o->device_index) best = i; continue; }
        if (device_rank(p.deviceType) > rank) { rank = device_rank(p.deviceType); best = i; }
    }
    if (best < 0) pb_fail("no Vulkan device %d (of %u)", o->device_index, n);
    vk->phys = list[best];
    free(list);
    vkGetPhysicalDeviceProperties(vk->phys, &vk->props);
    vkGetPhysicalDeviceMemoryProperties(vk->phys, &vk->mem);
    VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceDrmPropertiesEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hostp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(vk->phys, NULL, &ne, NULL);
    VkExtensionProperties *ext = calloc(ne ? ne : 1, sizeof(*ext));
    vkEnumerateDeviceExtensionProperties(vk->phys, NULL, &ne, ext);
    const char *dext[16];
    uint32_t nd = 0;
    vk->ext_dmabuf = has_ext(ext, ne, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
                     has_ext(ext, ne, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    if (vk->ext_dmabuf) {
        dext[nd++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        dext[nd++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
    }
    vk->ext_modifier = vk->ext_dmabuf && has_ext(ext, ne, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    if (vk->ext_modifier) dext[nd++] = VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME;
    vk->ext_host = has_ext(ext, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    if (vk->ext_host) dext[nd++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    vk->ext_drm = has_ext(ext, ne, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    if (vk->ext_drm) dext[nd++] = VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME;
    vk->ext_swapchain = (x11 || wl) && has_ext(ext, ne, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (vk->ext_swapchain) dext[nd++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    free(ext);
    drv.pNext = vk->ext_drm ? (void *)&drm : NULL;
    if (vk->ext_host) { hostp.pNext = drv.pNext; drv.pNext = &hostp; }
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv};
    vkGetPhysicalDeviceProperties2(vk->phys, &p2);
    snprintf(vk->driver, sizeof(vk->driver), "%s", drv.driverName);
    vk->render_minor = vk->ext_drm && drm.hasRender ? (int)drm.renderMinor : -1;
    vk->host_align = vk->ext_host ? hostp.minImportedHostPointerAlignment : 0;
    vk->nouveau = drv.driverID == VK_DRIVER_ID_MESA_NVK;

    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(vk->phys, &nq, NULL);
    VkQueueFamilyProperties *qf = calloc(nq, sizeof(*qf));
    vkGetPhysicalDeviceQueueFamilyProperties(vk->phys, &nq, qf);
    vk->qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; ++i)
        if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) { vk->qfam = i; break; }
    if (vk->qfam == UINT32_MAX)
        for (uint32_t i = 0; i < nq; ++i) if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { vk->qfam = i; break; }
    vk->ts_ok = o->timestamps && vk->qfam != UINT32_MAX && qf[vk->qfam].timestampValidBits > 0;
    free(qf);
    if (vk->qfam == UINT32_MAX) pb_fail("no compute queue");
    vk->ts_ns = vk->props.limits.timestampPeriod;

    const float prio = 1;
    const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk->qfam, .queueCount = 1, .pQueuePriorities = &prio};
    const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci, .enabledExtensionCount = nd, .ppEnabledExtensionNames = dext};
    VKF(vkCreateDevice(vk->phys, &dci, NULL, &vk->dev));
    vkGetDeviceQueue(vk->dev, vk->qfam, 0, &vk->queue);
    if (vk->ext_dmabuf) vk->get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(vk->dev, "vkGetMemoryFdKHR");
    if (vk->ext_host)
        vk->host_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(vk->dev,
            "vkGetMemoryHostPointerPropertiesEXT");
    if (vk->ext_modifier)
        vk->image_modifier = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(vk->dev,
            "vkGetImageDrmFormatModifierPropertiesEXT");

    const VkDescriptorSetLayoutBinding bind = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    const VkDescriptorSetLayoutCreateInfo dslci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind};
    VKF(vkCreateDescriptorSetLayout(vk->dev, &dslci, NULL, &vk->dsl));
    const VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct push)};
    const VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &vk->dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
    VKF(vkCreatePipelineLayout(vk->dev, &plci, NULL, &vk->layout));
    const VkShaderModuleCreateInfo smci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(content_spv), .pCode = content_spv};
    VkShaderModule sm;
    VKF(vkCreateShaderModule(vk->dev, &smci, NULL, &sm));
    const VkComputePipelineCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = sm, .pName = "main"},
        .layout = vk->layout};
    VKF(vkCreateComputePipelines(vk->dev, VK_NULL_HANDLE, 1, &cpci, NULL, &vk->pipe));
    vkDestroyShaderModule(vk->dev, sm, NULL);
    const VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64};
    const VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = 64, .poolSizeCount = 1,
        .pPoolSizes = &ps};
    VKF(vkCreateDescriptorPool(vk->dev, &dpci, NULL, &vk->dpool));
    const VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk->qfam};
    VKF(vkCreateCommandPool(vk->dev, &cpi, NULL, &vk->cpool));
    const VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VKF(vkAllocateCommandBuffers(vk->dev, &cai, &vk->cmd));
    const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VKF(vkCreateFence(vk->dev, &fci, NULL, &vk->fence));
    if (vk->ts_ok) {
        const VkQueryPoolCreateInfo qpci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 3};
        if (vkCreateQueryPool(vk->dev, &qpci, NULL, &vk->qpool) != VK_SUCCESS) vk->ts_ok = false;
    }
    if (o->verbose)
        pb_log("vk: %s driver=%s render_minor=%d dmabuf=%d modifiers=%d host_import=%d(align %llu) ts=%d",
               vk->props.deviceName, vk->driver, vk->render_minor, vk->ext_dmabuf, vk->ext_modifier, vk->ext_host,
               (unsigned long long)vk->host_align, vk->ts_ok);
    return vk;
}

void vk_destroy(struct pb_vk *vk)
{
    if (!vk) return;
    vkDeviceWaitIdle(vk->dev);
    if (vk->qpool) vkDestroyQueryPool(vk->dev, vk->qpool, NULL);
    vkDestroyFence(vk->dev, vk->fence, NULL);
    vkDestroyCommandPool(vk->dev, vk->cpool, NULL);
    vkDestroyDescriptorPool(vk->dev, vk->dpool, NULL);
    vkDestroyPipeline(vk->dev, vk->pipe, NULL);
    vkDestroyPipelineLayout(vk->dev, vk->layout, NULL);
    vkDestroyDescriptorSetLayout(vk->dev, vk->dsl, NULL);
    vkDestroyDevice(vk->dev, NULL);
    vkDestroyInstance(vk->inst, NULL);
    free(vk);
}

const char *vk_device_name(struct pb_vk *vk) { return vk->props.deviceName; }
const char *vk_driver_name(struct pb_vk *vk) { return vk->driver; }
bool vk_has_dmabuf(struct pb_vk *vk) { return vk->ext_dmabuf; }
bool vk_has_modifiers(struct pb_vk *vk) { return vk->ext_modifier; }
bool vk_has_host_import(struct pb_vk *vk) { return vk->ext_host; }

const char *vk_mem_desc(struct pb_vk *vk, uint32_t t, char *buf, size_t n)
{
    if (t >= vk->mem.memoryTypeCount) { snprintf(buf, n, "none"); return buf; }
    const VkMemoryPropertyFlags f = vk->mem.memoryTypes[t].propertyFlags;
    const uint32_t h = vk->mem.memoryTypes[t].heapIndex;
    snprintf(buf, n, "type%u:%s%s%s%s/heap%u%s", t, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "D" : "",
             f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "V" : "", f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? "C" : "",
             f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "H" : "", h,
             vk->mem.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "L" : "");
    return buf;
}

static int pick_memory(struct pb_vk *vk, uint32_t bits, enum pb_place place)
{
    int best = -1, score = -1;
    for (uint32_t i = 0; i < vk->mem.memoryTypeCount; ++i) {
        if (!(bits & (1u << i))) continue;
        const VkMemoryPropertyFlags f = vk->mem.memoryTypes[i].propertyFlags;
        const bool local_heap = vk->mem.memoryHeaps[vk->mem.memoryTypes[i].heapIndex].flags &
                                VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
        const bool dl = f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, hv = f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                   hc = f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT, coh = f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        int s = -1;
        switch (place) {
        case PLACE_VRAM: if (dl) s = 4 + (hv ? 0 : 2) + (local_heap ? 1 : 0); break;
        case PLACE_GART: if (hv && coh) s = (local_heap ? 0 : 4) + (hc ? 0 : 1) + (dl ? 0 : 2); break;
        case PLACE_HOST: if (hv) s = (hc ? 4 : 0) + (local_heap ? 0 : 2) + (coh ? 1 : 0); break;
        case PLACE_BAR: if (dl && hv) s = 2 + (local_heap ? 1 : 0); break;
        default: s = 0;
        }
        if (s > score) { score = s; best = (int)i; }
    }
    return best;
}

static void gem_domain(struct pb_vk *vk, int fd, char *out, size_t n)
{
    snprintf(out, n, "unknown");
    if (vk->render_minor < 0 || fd < 0) return;
    char node[64];
    snprintf(node, sizeof(node), "/dev/dri/renderD%d", vk->render_minor);
    const int drm = open(node, O_RDWR | O_CLOEXEC);
    if (drm < 0) return;
    struct prime_handle { uint32_t handle, flags; int32_t fd; } prime = {.fd = fd};
    if (ioctl(drm, _IOWR('d', 0x2e, struct prime_handle), &prime) == 0) {
        if (vk->nouveau) {
            struct gem_info { uint32_t handle, domain; uint64_t size, offset, token; uint32_t tile_mode, tile_flags; }
                info = {.handle = prime.handle};
            if (ioctl(drm, _IOWR('d', 0x84, struct gem_info), &info) == 0)
                snprintf(out, n, "%s(0x%x) tile=%u/%#x", (info.domain & 6) == 2 ? "vram" : (info.domain & 4) ? "gart" : "?",
                         info.domain, info.tile_mode, info.tile_flags);
        } else {
            snprintf(out, n, "handle-ok");
        }
        struct gem_close { uint32_t handle, pad; } c = {.handle = prime.handle};
        ioctl(drm, _IOW('d', 0x09, struct gem_close), &c);
    }
    close(drm);
}

static bool bind_descriptor(struct pb_vk *vk, struct pb_target *t)
{
    const VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = vk->dpool, .descriptorSetCount = 1, .pSetLayouts = &vk->dsl};
    VkDescriptorSet ds;
    VKC(vkAllocateDescriptorSets(vk->dev, &ai, &ds));
    const VkDescriptorBufferInfo bi = {(VkBuffer)t->vk_buffer, 0, VK_WHOLE_SIZE};
    const VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi};
    vkUpdateDescriptorSets(vk->dev, 1, &w, 0, NULL);
    t->desc = ds;
    return true;
}

bool vk_target_alloc(struct pb_vk *vk, struct pb_target *t, uint64_t size, uint32_t stride, enum pb_place place,
                     bool dmabuf)
{
    memset(t, 0, sizeof(*t));
    t->dmabuf_fd = -1;
    t->stride = stride;
    if (dmabuf && !vk->ext_dmabuf) { pb_log("device has no dma-buf export"); return false; }
    const VkExternalMemoryBufferCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    const VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = dmabuf ? &ext : NULL,
        .size = size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer b;
    VKC(vkCreateBuffer(vk->dev, &bci, NULL, &b));
    t->vk_buffer = b;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk->dev, b, &req);
    const int type = pick_memory(vk, req.memoryTypeBits, place);
    if (type < 0) { pb_log("no memory type for placement %d (bits %#x)", place, req.memoryTypeBits); return false; }
    const VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    const VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = dmabuf ? &exp : NULL, .buffer = b};
    const VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ded,
        .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type};
    VkDeviceMemory m;
    VKC(vkAllocateMemory(vk->dev, &mai, NULL, &m));
    t->vk_memory = m;
    t->mtype = (uint32_t)type;
    t->size = size;
    VKC(vkBindBufferMemory(vk->dev, b, m, 0));
    if (vk->mem.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        VKC(vkMapMemory(vk->dev, m, 0, VK_WHOLE_SIZE, 0, &t->map));
    if (dmabuf) {
        const VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = m,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VKC(vk->get_memory_fd(vk->dev, &gi, &t->dmabuf_fd));
        gem_domain(vk, t->dmabuf_fd, t->domain, sizeof(t->domain));
    }
    return bind_descriptor(vk, t);
}

bool vk_target_import_host(struct pb_vk *vk, struct pb_target *t, void *ptr, uint64_t size, uint32_t stride)
{
    memset(t, 0, sizeof(*t));
    t->dmabuf_fd = -1;
    t->stride = stride;
    if (!vk->ext_host) { pb_log("device has no VK_EXT_external_memory_host"); return false; }
    if (((uintptr_t)ptr % vk->host_align) || (size % vk->host_align)) {
        pb_log("host import needs %llu alignment", (unsigned long long)vk->host_align);
        return false;
    }
    VkMemoryHostPointerPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VKC(vk->host_props(vk->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hp));
    const VkExternalMemoryBufferCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    const VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VkBuffer b;
    VKC(vkCreateBuffer(vk->dev, &bci, NULL, &b));
    t->vk_buffer = b;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk->dev, b, &req);
    const int type = pick_memory(vk, req.memoryTypeBits & hp.memoryTypeBits, PLACE_HOST);
    if (type < 0) { pb_log("no memory type for host import"); return false; }
    const VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = ptr};
    const VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
        .allocationSize = size, .memoryTypeIndex = (uint32_t)type};
    VkDeviceMemory m;
    VKC(vkAllocateMemory(vk->dev, &mai, NULL, &m));
    t->vk_memory = m;
    t->mtype = (uint32_t)type;
    t->size = size;
    t->map = ptr;
    VKC(vkBindBufferMemory(vk->dev, b, m, 0));
    snprintf(t->domain, sizeof(t->domain), "host-import");
    return bind_descriptor(vk, t);
}

bool vk_target_alloc_image(struct pb_vk *vk, struct pb_target *t, uint32_t w, uint32_t h, const uint64_t *mods,
                           uint32_t nmods, enum pb_place place)
{
    memset(t, 0, sizeof(*t));
    t->dmabuf_fd = -1;
    if (!vk->ext_modifier) { pb_log("device has no VK_EXT_image_drm_format_modifier"); return false; }
    const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkDrmFormatModifierPropertiesListEXT ml = {.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 fp = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &ml};
    vkGetPhysicalDeviceFormatProperties2(vk->phys, fmt, &fp);
    VkDrmFormatModifierPropertiesEXT *dm = calloc(ml.drmFormatModifierCount + 1, sizeof(*dm));
    ml.pDrmFormatModifierProperties = dm;
    vkGetPhysicalDeviceFormatProperties2(vk->phys, fmt, &fp);
    uint64_t *ok = calloc(nmods + 1, sizeof(*ok));
    uint32_t nok = 0;
    for (uint32_t i = 0; i < nmods; ++i) {
        for (uint32_t j = 0; j < ml.drmFormatModifierCount; ++j) {
            if (dm[j].drmFormatModifier != mods[i] || dm[j].drmFormatModifierPlaneCount != 1 ||
                !(dm[j].drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) continue;
            const VkPhysicalDeviceImageDrmFormatModifierInfoEXT mi = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                .drmFormatModifier = mods[i], .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
            const VkPhysicalDeviceExternalImageFormatInfo ei = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .pNext = &mi,
                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
            const VkPhysicalDeviceImageFormatInfo2 ii = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                .pNext = &ei, .format = fmt, .type = VK_IMAGE_TYPE_2D,
                .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT};
            VkExternalImageFormatProperties ep = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 ip = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ep};
            if (vkGetPhysicalDeviceImageFormatProperties2(vk->phys, &ii, &ip) == VK_SUCCESS &&
                (ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
                ip.imageFormatProperties.maxExtent.width >= w && ip.imageFormatProperties.maxExtent.height >= h)
                ok[nok++] = mods[i];
        }
    }
    free(dm);
    if (!nok) { free(ok); pb_log("no common exportable modifier (offered %u)", nmods); return false; }
    const VkImageDrmFormatModifierListCreateInfoEXT lci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .drmFormatModifierCount = nok, .pDrmFormatModifiers = ok};
    const VkExternalMemoryImageCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &lci, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    const VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext,
        .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    VkResult r = vkCreateImage(vk->dev, &ici, NULL, &img);
    free(ok);
    if (r != VK_SUCCESS) { pb_log("VK_FAIL vkCreateImage(modifier) result=%d", r); return false; }
    t->vk_image = img;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(vk->dev, img, &req);
    const int type = pick_memory(vk, req.memoryTypeBits, place);
    if (type < 0) { pb_log("no memory type for the modifier image"); return false; }
    const VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    const VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &exp, .image = img};
    const VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ded,
        .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type};
    VkDeviceMemory m;
    VKC(vkAllocateMemory(vk->dev, &mai, NULL, &m));
    t->vk_memory = m;
    t->mtype = (uint32_t)type;
    t->size = req.size;
    VKC(vkBindImageMemory(vk->dev, img, m, 0));
    VkImageDrmFormatModifierPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
    VKC(vk->image_modifier(vk->dev, img, &mp));
    t->modifier = mp.drmFormatModifier;
    const VkImageSubresource sub = {.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT};
    VkSubresourceLayout lay;
    vkGetImageSubresourceLayout(vk->dev, img, &sub, &lay);
    t->offset = (uint32_t)lay.offset;
    t->stride = (uint32_t)lay.rowPitch;
    const VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = m,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VKC(vk->get_memory_fd(vk->dev, &gi, &t->dmabuf_fd));
    gem_domain(vk, t->dmabuf_fd, t->domain, sizeof(t->domain));
    return true;
}

void vk_target_free(struct pb_vk *vk, struct pb_target *t)
{
    if (!vk || !t) return;
    vkDeviceWaitIdle(vk->dev);
    if (t->desc) vkFreeDescriptorSets(vk->dev, vk->dpool, 1, (VkDescriptorSet *)&t->desc);
    if (t->vk_buffer) vkDestroyBuffer(vk->dev, (VkBuffer)t->vk_buffer, NULL);
    if (t->vk_image) vkDestroyImage(vk->dev, (VkImage)t->vk_image, NULL);
    if (t->vk_memory) vkFreeMemory(vk->dev, (VkDeviceMemory)t->vk_memory, NULL);
    if (t->dmabuf_fd >= 0) close(t->dmabuf_fd);
    memset(t, 0, sizeof(*t));
    t->dmabuf_fd = -1;
}

static void record_render(struct pb_vk *vk, VkCommandBuffer cmd, struct pb_target *render, uint32_t frame,
                          const uint32_t d[4])
{
    const VkMemoryBarrier pre = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &pre, 0, NULL, 0, NULL);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk->pipe);
    VkDescriptorSet ds = render->desc;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk->layout, 0, 1, &ds, 0, NULL);
    const struct push pc = {g_opt.width, g_opt.height, render->stride / 4, frame, d[0], d[1], d[0] + d[2],
                            d[1] + d[3], g_opt.cell, g_opt.gpu_work, 0, 0};
    vkCmdPushConstants(cmd, vk->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (g_opt.width + 15) / 16, (g_opt.height + 15) / 16, 1);
}

static void record_copy(VkCommandBuffer cmd, struct pb_target *render, struct pb_target *dst)
{
    const VkMemoryBarrier mid = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mid,
                         0, NULL, 0, NULL);
    if (dst->vk_image) {
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = (VkImage)dst->vk_image, .subresourceRange = range};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
                             NULL, 1, &ib);
        const VkBufferImageCopy c = {.bufferRowLength = render->stride / 4,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {g_opt.width, g_opt.height, 1}};
        vkCmdCopyBufferToImage(cmd, (VkBuffer)render->vk_buffer, (VkImage)dst->vk_image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
                             0, NULL, 1, &ib);
    } else if (render->stride == dst->stride) {
        const VkBufferCopy c = {0, 0, (VkDeviceSize)render->stride * g_opt.height};
        vkCmdCopyBuffer(cmd, (VkBuffer)render->vk_buffer, (VkBuffer)dst->vk_buffer, 1, &c);
    } else {
        VkBufferCopy rows[64];
        uint32_t n = 0;
        for (uint32_t y = 0; y < g_opt.height; ++y) {
            rows[n++] = (VkBufferCopy){(VkDeviceSize)y * render->stride, (VkDeviceSize)y * dst->stride,
                                       (VkDeviceSize)g_opt.width * 4};
            if (n == ARRAY_LEN(rows) || y + 1 == g_opt.height) {
                vkCmdCopyBuffer(cmd, (VkBuffer)render->vk_buffer, (VkBuffer)dst->vk_buffer, n, rows);
                n = 0;
            }
        }
    }
}

bool vk_frame(struct pb_vk *vk, struct pb_target *render, struct pb_target *dst, uint32_t frame,
              const uint32_t d[4], struct pb_stats *st, bool wait)
{
    VkCommandBuffer cmd = vk->cmd;
    if (vk->pending && !vk_wait_idle_frame(vk, st)) return false;
    const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VKC(vkResetCommandBuffer(cmd, 0));
    VKC(vkBeginCommandBuffer(cmd, &bi));
    if (vk->ts_ok) {
        vkCmdResetQueryPool(cmd, vk->qpool, 0, 3);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk->qpool, 0);
    }
    record_render(vk, cmd, render, frame, d);
    if (vk->ts_ok) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, vk->qpool, 1);
    struct pb_target *last = render;
    if (dst && dst != render) { record_copy(cmd, render, dst); last = dst; }
    if (vk->ts_ok) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, vk->qpool, 2);
    if (last->map) {
        const VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    }
    VKC(vkEndCommandBuffer(cmd));
    const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    VKC(vkResetFences(vk->dev, 1, &vk->fence));
    VKC(vkQueueSubmit(vk->queue, 1, &si, vk->fence));
    vk->pending = true;
    if (!wait) return true;
    return vk_wait_idle_frame(vk, st);
}

bool vk_wait_idle_frame(struct pb_vk *vk, struct pb_stats *st)
{
    if (!vk->pending) return true;
    vk->pending = false;
    set_wait(WAIT_GPU);
    const double t0 = now_s();
    VKC(vkWaitForFences(vk->dev, 1, &vk->fence, VK_TRUE, 10ull * 1000 * 1000 * 1000));
    if (st) series_add(&st->gpu_ms, (now_s() - t0) * 1e3);
    set_wait(WAIT_NONE);
    if (vk->ts_ok && st) {
        uint64_t ts[3];
        if (vkGetQueryPoolResults(vk->dev, vk->qpool, 0, 3, sizeof(ts), ts, sizeof(ts[0]),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            series_add(&st->gpu_render_us, (double)(ts[1] - ts[0]) * vk->ts_ns / 1e3);
            series_add(&st->gpu_copy_us, (double)(ts[2] - ts[1]) * vk->ts_ns / 1e3);
        }
    }
    return true;
}

/* ---- Swapchain paths ---------------------------------------------------- */

static const char *mode_name(VkPresentModeKHR m)
{
    switch (m) {
    case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo_relaxed";
    default: return "other";
    }
}

int vk_swapchain_run(struct pb_vk *vk, int kind, void *a, void *b, struct pb_stats *st, void (*pump)(void *),
                     void *pump_ctx)
{
    VkSurfaceKHR surf;
    if (!vk->ext_swapchain) { pb_log("device has no VK_KHR_swapchain"); return 2; }
    if (kind == 0) {
        const VkXcbSurfaceCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
            .connection = a, .window = (xcb_window_t)(uintptr_t)b};
        if (vkCreateXcbSurfaceKHR(vk->inst, &ci, NULL, &surf) != VK_SUCCESS) { pb_log("xcb surface failed"); return 2; }
    } else {
        const VkWaylandSurfaceCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
            .display = a, .surface = b};
        if (vkCreateWaylandSurfaceKHR(vk->inst, &ci, NULL, &surf) != VK_SUCCESS) {
            pb_log("wayland surface failed");
            return 2;
        }
    }
    VkBool32 ok = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(vk->phys, vk->qfam, surf, &ok);
    if (!ok) { pb_log("queue family %u cannot present to this surface", vk->qfam); return 2; }
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->phys, surf, &caps) != VK_SUCCESS) {
        pb_log("surface capabilities failed");
        return 2;
    }
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) { pb_log("swapchain has no TRANSFER_DST"); return 2; }
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->phys, surf, &nf, NULL);
    VkSurfaceFormatKHR *fmts = calloc(nf + 1, sizeof(*fmts));
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->phys, surf, &nf, fmts);
    VkSurfaceFormatKHR fmt = fmts[0];
    for (uint32_t i = 0; i < nf; ++i)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) { fmt = fmts[i]; break; }
    free(fmts);
    if (fmt.format != VK_FORMAT_B8G8R8A8_UNORM)
        pb_note(st, "swapchain format %d (not B8G8R8A8_UNORM: marker colours may be swizzled)", fmt.format);
    const VkPresentModeKHR want = g_opt.mode == MODE_MAILBOX ? VK_PRESENT_MODE_MAILBOX_KHR :
                                  g_opt.mode == MODE_IMMEDIATE ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t nm = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(vk->phys, surf, &nm, NULL);
    VkPresentModeKHR *modes = calloc(nm + 1, sizeof(*modes));
    vkGetPhysicalDeviceSurfacePresentModesKHR(vk->phys, surf, &nm, modes);
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < nm; ++i) if (modes[i] == want) mode = want;
    free(modes);
    if (mode != want) pb_note(st, "present mode %s unsupported, using fifo", mode_name(want));
    uint32_t count = g_opt.buffers < caps.minImageCount ? caps.minImageCount : g_opt.buffers;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkExtent2D extent = {g_opt.width, g_opt.height};
    if (caps.currentExtent.width != UINT32_MAX && (caps.currentExtent.width != extent.width ||
                                                   caps.currentExtent.height != extent.height)) {
        pb_note(st, "surface extent %ux%u differs from frame %ux%u", caps.currentExtent.width,
                caps.currentExtent.height, extent.width, extent.height);
        extent = caps.currentExtent;
        if (extent.width < g_opt.width || extent.height < g_opt.height) {
            pb_log("surface %ux%u is smaller than the frame", extent.width, extent.height);
            return 2;
        }
    }
    const VkSwapchainCreateInfoKHR sci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surf,
        .minImageCount = count, .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace, .imageExtent = extent,
        .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ?
                          VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : (VkCompositeAlphaFlagBitsKHR)caps.supportedCompositeAlpha,
        .presentMode = mode, .clipped = VK_TRUE};
    VkSwapchainKHR sc;
    VkResult r = vkCreateSwapchainKHR(vk->dev, &sci, NULL, &sc);
    if (r != VK_SUCCESS) { pb_log("vkCreateSwapchainKHR result=%d", r); return 2; }
    uint32_t ni = 0;
    vkGetSwapchainImagesKHR(vk->dev, sc, &ni, NULL);
    VkImage *imgs = calloc(ni, sizeof(*imgs));
    vkGetSwapchainImagesKHR(vk->dev, sc, &ni, imgs);
    snprintf(st->note + strlen(st->note), sizeof(st->note) - strlen(st->note), "%sswapchain images=%u mode=%s",
             st->note[0] ? "; " : "", ni, mode_name(mode));
    struct pb_target render;
    if (!vk_target_alloc(vk, &render, (uint64_t)g_opt.width * 4 * g_opt.height, g_opt.width * 4,
                         g_opt.render_mem == PLACE_SAME ? PLACE_VRAM : g_opt.render_mem, false))
        return 2;
    VkCommandBuffer *cmds = calloc(ni, sizeof(*cmds));
    VkFence *fences = calloc(ni, sizeof(*fences));
    VkSemaphore *done = calloc(ni, sizeof(*done)), *acq = calloc(ni + 1, sizeof(*acq));
    const VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = ni};
    VKF(vkAllocateCommandBuffers(vk->dev, &cai, cmds));
    const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    const VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < ni; ++i) {
        VKF(vkCreateFence(vk->dev, &fci, NULL, &fences[i]));
        VKF(vkCreateSemaphore(vk->dev, &semi, NULL, &done[i]));
    }
    for (uint32_t i = 0; i <= ni; ++i) VKF(vkCreateSemaphore(vk->dev, &semi, NULL, &acq[i]));
    uint32_t d[4];
    damage_rect(&g_opt, d);
    int rc = 0;
    uint64_t frame = 0;
    while (frame_due(&g_opt, st)) {
        VkSemaphore as = acq[frame % (ni + 1)];
        uint32_t idx;
        set_wait(WAIT_ACQUIRE);
        double t0 = now_s();
        r = vkAcquireNextImageKHR(vk->dev, sc, 10ull * 1000 * 1000 * 1000, as, VK_NULL_HANDLE, &idx);
        series_add(&st->wait_buffer_ms, (now_s() - t0) * 1e3);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { pb_note(st, "acquire result=%d", r); rc = 1; break; }
        set_wait(WAIT_GPU);
        t0 = now_s();
        vkWaitForFences(vk->dev, 1, &fences[idx], VK_TRUE, UINT64_MAX);
        series_add(&st->gpu_ms, (now_s() - t0) * 1e3);
        vkResetFences(vk->dev, 1, &fences[idx]);
        set_wait(WAIT_NONE);
        VkCommandBuffer cmd = cmds[idx];
        const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkResetCommandBuffer(cmd, 0);
        vkBeginCommandBuffer(cmd, &bi);
        record_render(vk, cmd, &render, (uint32_t)st->frames, d);
        const VkMemoryBarrier mid = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = imgs[idx], .subresourceRange = range};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mid,
                             0, NULL, 1, &ib);
        const VkBufferImageCopy c = {.bufferRowLength = g_opt.width,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {g_opt.width, g_opt.height, 1}};
        vkCmdCopyBufferToImage(cmd, (VkBuffer)render.vk_buffer, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.dstAccessMask = 0;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
                             0, NULL, 1, &ib);
        vkEndCommandBuffer(cmd);
        const VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
        const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
            .pWaitSemaphores = &as, .pWaitDstStageMask = &ws, .commandBufferCount = 1, .pCommandBuffers = &cmd,
            .signalSemaphoreCount = 1, .pSignalSemaphores = &done[idx]};
        if (vkQueueSubmit(vk->queue, 1, &si, fences[idx]) != VK_SUCCESS) { pb_note(st, "submit failed"); rc = 1; break; }
        const VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
            .pWaitSemaphores = &done[idx], .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx};
        set_wait(WAIT_PRESENT);
        t0 = now_s();
        r = vkQueuePresentKHR(vk->queue, &pi);
        series_add(&st->present_ms, (now_s() - t0) * 1e3);
        set_wait(WAIT_NONE);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { pb_note(st, "present result=%d", r); rc = 1; break; }
        st->bytes += (uint64_t)g_opt.width * g_opt.height * 4;
        frame_presented(&g_opt, st);
        ++frame;
        if (pump) pump(pump_ctx);
        pace(&g_opt, st);
    }
    vkDeviceWaitIdle(vk->dev);
    for (uint32_t i = 0; i < ni; ++i) {
        vkDestroyFence(vk->dev, fences[i], NULL);
        vkDestroySemaphore(vk->dev, done[i], NULL);
    }
    for (uint32_t i = 0; i <= ni; ++i) vkDestroySemaphore(vk->dev, acq[i], NULL);
    vkFreeCommandBuffers(vk->dev, vk->cpool, ni, cmds);
    vk_target_free(vk, &render);
    vkDestroySwapchainKHR(vk->dev, sc, NULL);
    vkDestroySurfaceKHR(vk->inst, surf, NULL);
    free(cmds); free(fences); free(done); free(acq); free(imgs);
    return rc;
}

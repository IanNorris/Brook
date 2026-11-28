// Sample a linear BGRA image shared between two independent Vulkan devices.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "nv_image_sample_spv.h"

enum { width = 127, height = 65, output_bytes = width * height * 4 };
static const VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
static const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
static const VkExternalMemoryHandleTypeFlagBits dma_buf = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
static const VkExternalSemaphoreHandleTypeFlagBits sync_file = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
static const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
static const char *extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};

#define REQUIRE(condition) do { \
    if (!(condition)) { fprintf(stderr, "NV_IMAGE_FAIL %s errno=%d\n", #condition, errno); exit(1); } \
} while (0)
#define VK_REQUIRE(call) do { \
    VkResult result_ = (call); \
    if (result_ != VK_SUCCESS) { \
        fprintf(stderr, "NV_IMAGE_VK_FAIL %s result=%d\n", #call, result_); exit(1); \
    } \
} while (0)
#define ARRAY_LENGTH(array) (sizeof(array) / sizeof((array)[0]))

struct context {
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer command;
    VkFence complete;
};

struct image {
    VkImage handle;
    VkDeviceMemory memory;
    VkMemoryRequirements needs;
    VkSubresourceLayout layout;
};

static struct context make_context(VkPhysicalDevice physical, uint32_t family, bool shared)
{
    struct context context = {0};
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const VkDeviceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = shared ? ARRAY_LENGTH(extensions) : 0,
        .ppEnabledExtensionNames = extensions};
    VK_REQUIRE(vkCreateDevice(physical, &create, NULL, &context.device));
    vkGetDeviceQueue(context.device, family, 0, &context.queue);
    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
    VK_REQUIRE(vkCreateCommandPool(context.device, &pool, NULL, &context.pool));
    const VkCommandBufferAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = context.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK_REQUIRE(vkAllocateCommandBuffers(context.device, &allocation, &context.command));
    const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_REQUIRE(vkCreateFence(context.device, &fence, NULL, &context.complete));
    return context;
}

static void destroy_context(struct context *context)
{
    vkDestroyFence(context->device, context->complete, NULL);
    vkDestroyCommandPool(context->device, context->pool, NULL);
    vkDestroyDevice(context->device, NULL);
}

static struct image make_image(VkDevice device, bool shared)
{
    const VkExternalMemoryImageCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = dma_buf};
    const VkImageCreateInfo create = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = shared ? &external : NULL, .imageType = VK_IMAGE_TYPE_2D, .format = format,
        .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    struct image image = {0};
    VK_REQUIRE(vkCreateImage(device, &create, NULL, &image.handle));
    vkGetImageMemoryRequirements(device, image.handle, &image.needs);
    const VkImageSubresource subresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
    vkGetImageSubresourceLayout(device, image.handle, &subresource, &image.layout);
    return image;
}

static uint32_t memory_type(const VkPhysicalDeviceMemoryProperties *props, uint32_t allowed,
                            VkMemoryPropertyFlags required, VkMemoryPropertyFlags avoid)
{
    for (uint32_t i = 0; i < props->memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags flags = props->memoryTypes[i].propertyFlags;
        if ((allowed & (1u << i)) && (flags & required) == required && !(flags & avoid))
            return i;
    }
    fprintf(stderr, "NV_IMAGE_NO_MEMORY allowed=%#x required=%#x avoid=%#x\n", allowed, required, avoid);
    exit(1);
}

static void bind_image(VkDevice device, struct image *image, uint32_t type, const void *external)
{
    const VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = external, .image = image->handle};
    const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &dedicated,
        .allocationSize = image->needs.size, .memoryTypeIndex = type};
    VK_REQUIRE(vkAllocateMemory(device, &allocate, NULL, &image->memory));
    VK_REQUIRE(vkBindImageMemory(device, image->handle, image->memory, 0));
}

static void destroy_image(VkDevice device, const struct image *image)
{
    vkDestroyImage(device, image->handle, NULL);
    vkFreeMemory(device, image->memory, NULL);
}

static void require_external_support(VkPhysicalDevice device)
{
    const VkPhysicalDeviceExternalImageFormatInfo share = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = dma_buf};
    const VkPhysicalDeviceImageFormatInfo2 info = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &share, .format = format, .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = usage};
    VkExternalImageFormatProperties external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 output = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &external};
    VkResult result = vkGetPhysicalDeviceImageFormatProperties2(device, &info, &output);
    const VkExternalMemoryProperties *memory = &external.externalMemoryProperties;
    const VkExternalMemoryFeatureFlags both =
        VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
    printf("NV_IMAGE_CAP result=%d features=%#x compatible=%#x max=%ux%u\n", result,
           memory->externalMemoryFeatures, memory->compatibleHandleTypes,
           output.imageFormatProperties.maxExtent.width, output.imageFormatProperties.maxExtent.height);
    REQUIRE(result == VK_SUCCESS && (memory->externalMemoryFeatures & both) == both &&
            (memory->compatibleHandleTypes & dma_buf) &&
            output.imageFormatProperties.maxExtent.width >= width &&
            output.imageFormatProperties.maxExtent.height >= height);
}

static void require_vram(int fd, const struct image *image)
{
    struct prime_handle { uint32_t handle, flags; int32_t fd; } prime = {.fd = fd};
    struct gem_info { uint32_t handle, domain; uint64_t size, offset, token; uint32_t tile_mode, tile_flags; };
    struct gem_close { uint32_t handle, pad; };
    // Separate DRM open, so this also checks the PRIME backing and metadata identity.
    int drm = open("/dev/dri/renderD130", O_RDWR | O_CLOEXEC);
    REQUIRE(drm >= 0);
    REQUIRE(ioctl(drm, _IOWR('d', 0x2e, struct prime_handle), &prime) == 0);
    struct gem_info info = {.handle = prime.handle};
    REQUIRE(ioctl(drm, _IOWR('d', 0x84, struct gem_info), &info) == 0);
    printf("NV_IMAGE_GEM domain=%#x size=%" PRIu64 " tile_mode=%#x tile_flags=%#x offset=%" PRIu64 " pitch=%" PRIu64 "\n",
           info.domain, info.size, info.tile_mode, info.tile_flags, image->layout.offset, image->layout.rowPitch);
    const struct gem_close close_handle = {.handle = prime.handle};
    REQUIRE(ioctl(drm, _IOW('d', 0x09, struct gem_close), &close_handle) == 0);
    close(drm);
    REQUIRE((info.domain & 6) == 2 && info.tile_mode == 0 && ((info.tile_flags >> 8) & 0xff) == 0 &&
            info.size >= image->needs.size);
}

static VkSemaphore make_semaphore(VkDevice device, bool export)
{
    const VkExportSemaphoreCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = sync_file};
    const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = export ? &external : NULL};
    VkSemaphore semaphore;
    VK_REQUIRE(vkCreateSemaphore(device, &info, NULL, &semaphore));
    return semaphore;
}

static void image_barrier(VkCommandBuffer command, const struct image *image,
                          VkPipelineStageFlags from, VkPipelineStageFlags to,
                          VkAccessFlags read, VkAccessFlags write,
                          VkImageLayout old, VkImageLayout next, uint32_t owner, uint32_t receiver)
{
    const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = read, .dstAccessMask = write, .oldLayout = old, .newLayout = next,
        .srcQueueFamilyIndex = owner, .dstQueueFamilyIndex = receiver, .image = image->handle,
        .subresourceRange = range};
    vkCmdPipelineBarrier(command, from, to, 0, 0, NULL, 0, NULL, 1, &barrier);
}

static void begin(struct context *context)
{
    const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_REQUIRE(vkBeginCommandBuffer(context->command, &info));
}

static void submit(struct context *context, VkSemaphore wait, VkSemaphore signal, VkFence complete)
{
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo submit_info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = wait != VK_NULL_HANDLE, .pWaitSemaphores = &wait, .pWaitDstStageMask = &stage,
        .commandBufferCount = 1, .pCommandBuffers = &context->command,
        .signalSemaphoreCount = signal != VK_NULL_HANDLE, .pSignalSemaphores = &signal};
    VK_REQUIRE(vkEndCommandBuffer(context->command));
    VK_REQUIRE(vkQueueSubmit(context->queue, 1, &submit_info, complete));
}

struct sampling {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkImageView view;
    VkSampler sampler;
    VkDescriptorSetLayout bindings;
    VkDescriptorPool pool;
    VkDescriptorSet descriptors;
    VkPipelineLayout layout;
    VkPipeline pipeline;
};

static struct sampling make_sampling(VkDevice device, const struct image *image,
                                     const VkPhysicalDeviceMemoryProperties *props)
{
    struct sampling sample = {0};
    const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = output_bytes,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VK_REQUIRE(vkCreateBuffer(device, &buffer, NULL, &sample.buffer));
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(device, sample.buffer, &needs);
    const VkMemoryAllocateInfo memory = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size,
        .memoryTypeIndex = memory_type(props, needs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
    VK_REQUIRE(vkAllocateMemory(device, &memory, NULL, &sample.memory));
    VK_REQUIRE(vkBindBufferMemory(device, sample.buffer, sample.memory, 0));
    const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image->handle,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = range};
    VK_REQUIRE(vkCreateImageView(device, &view, NULL, &sample.view));
    const VkSamplerCreateInfo sampler = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VK_REQUIRE(vkCreateSampler(device, &sampler, NULL, &sample.sampler));

    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    const VkDescriptorSetLayoutCreateInfo set_layout = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = ARRAY_LENGTH(bindings), .pBindings = bindings};
    VK_REQUIRE(vkCreateDescriptorSetLayout(device, &set_layout, NULL, &sample.bindings));
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    const VkDescriptorPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = ARRAY_LENGTH(sizes), .pPoolSizes = sizes};
    VK_REQUIRE(vkCreateDescriptorPool(device, &pool, NULL, &sample.pool));
    const VkDescriptorSetAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = sample.pool, .descriptorSetCount = 1, .pSetLayouts = &sample.bindings};
    VK_REQUIRE(vkAllocateDescriptorSets(device, &allocation, &sample.descriptors));
    const VkDescriptorImageInfo image_info = {sample.sampler, sample.view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorBufferInfo buffer_info = {sample.buffer, 0, output_bytes};
    const VkWriteDescriptorSet writes[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sample.descriptors, .dstBinding = 0,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image_info},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sample.descriptors, .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer_info}};
    vkUpdateDescriptorSets(device, ARRAY_LENGTH(writes), writes, 0, NULL);

    const VkShaderModuleCreateInfo code = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(nv_image_sample_spv), .pCode = nv_image_sample_spv};
    VkShaderModule shader;
    VK_REQUIRE(vkCreateShaderModule(device, &code, NULL, &shader));
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &sample.bindings};
    VK_REQUIRE(vkCreatePipelineLayout(device, &layout, NULL, &sample.layout));
    const VkComputePipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"}, .layout = sample.layout};
    VK_REQUIRE(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline, NULL, &sample.pipeline));
    vkDestroyShaderModule(device, shader, NULL);
    return sample;
}

static void sample_pixels(const struct context *context, const struct sampling *sample)
{
    vkCmdBindPipeline(context->command, VK_PIPELINE_BIND_POINT_COMPUTE, sample->pipeline);
    vkCmdBindDescriptorSets(context->command, VK_PIPELINE_BIND_POINT_COMPUTE,
        sample->layout, 0, 1, &sample->descriptors, 0, NULL);
    vkCmdDispatch(context->command, (width+7)/8, (height+7)/8, 1);
    const VkBufferMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = sample->buffer, .size = output_bytes};
    vkCmdPipelineBarrier(context->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
        0, 0, NULL, 1, &barrier, 0, NULL);
}

static void check_pixels(VkDevice device, struct sampling *sample, uint32_t expected)
{
    void *mapped;
    VK_REQUIRE(vkMapMemory(device, sample->memory, 0, output_bytes, 0, &mapped));
    const uint32_t *pixels = mapped;
    for (unsigned i = 0; i < width*height; ++i) {
        if (pixels[i] != expected) {
            fprintf(stderr, "NV_IMAGE_PIXEL_FAIL x=%u y=%u got=%08x want=%08x\n",
                    i % width, i / width, pixels[i], expected);
            exit(1);
        }
    }
    vkUnmapMemory(device, sample->memory);
}

static void destroy_sampling(VkDevice device, const struct sampling *sample)
{
    vkDestroyPipeline(device, sample->pipeline, NULL);
    vkDestroyPipelineLayout(device, sample->layout, NULL);
    vkDestroyDescriptorPool(device, sample->pool, NULL);
    vkDestroyDescriptorSetLayout(device, sample->bindings, NULL);
    vkDestroySampler(device, sample->sampler, NULL);
    vkDestroyImageView(device, sample->view, NULL);
    vkDestroyBuffer(device, sample->buffer, NULL);
    vkFreeMemory(device, sample->memory, NULL);
}

static VkPhysicalDevice choose_device(VkInstance instance, bool control, uint32_t *family)
{
    VkPhysicalDevice devices[16];
    uint32_t count = ARRAY_LENGTH(devices);
    VK_REQUIRE(vkEnumeratePhysicalDevices(instance, &count, devices));
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devices[i], &props);
        if (control ? props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU : props.vendorID != 0x10de)
            continue;
        VkQueueFamilyProperties families[32];
        uint32_t n = ARRAY_LENGTH(families);
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, families);
        for (uint32_t j = 0; j < n; ++j) {
            const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if ((families[j].queueFlags & required) != required)
                continue;
            printf("NV_IMAGE_DEVICE name=%s vendor=%#x device=%#x family=%u mode=%s\n",
                   props.deviceName, props.vendorID, props.deviceID, j, control ? "control" : "dma-buf");
            *family = j;
            return devices[i];
        }
    }
    fprintf(stderr, "NV_IMAGE_NO_DEVICE mode=%s\n", control ? "control" : "dma-buf");
    exit(1);
}

static void validate_layout(const struct image *image)
{
    const uint64_t row_bytes = width * 4;
    REQUIRE(image->needs.size > 0 && image->needs.size <= 4 * 1024 * 1024);
    REQUIRE(image->layout.rowPitch >= row_bytes && image->layout.rowPitch <= image->needs.size);
    REQUIRE(image->layout.offset <= image->needs.size &&
            (height - 1) * image->layout.rowPitch + row_bytes <= image->needs.size - image->layout.offset);
}

static struct image import_image(VkDevice producer, VkDevice consumer, const struct image *source,
                                 const VkPhysicalDeviceMemoryProperties *props)
{
    const PFN_vkGetMemoryFdKHR get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(producer, "vkGetMemoryFdKHR");
    const PFN_vkGetMemoryFdPropertiesKHR get_props =
        (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(consumer, "vkGetMemoryFdPropertiesKHR");
    REQUIRE(get_fd && get_props);
    const VkMemoryGetFdInfoKHR memory = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = source->memory, .handleType = dma_buf};
    int fd = -1;
    VK_REQUIRE(get_fd(producer, &memory, &fd));
    require_vram(fd, source);

    struct image image = make_image(consumer, true);
    validate_layout(&image);
    REQUIRE(image.needs.size == source->needs.size && image.layout.offset == source->layout.offset &&
            image.layout.rowPitch == source->layout.rowPitch);
    VkMemoryFdPropertiesKHR fd_props = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    VK_REQUIRE(get_props(consumer, dma_buf, fd, &fd_props));
    const uint32_t type = memory_type(props, fd_props.memoryTypeBits & image.needs.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    const VkImportMemoryFdInfoKHR import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .handleType = dma_buf, .fd = fd};
    bind_image(consumer, &image, type, &import);
    return image;
}

static bool handoff(struct context *producer, struct context *consumer)
{
    const VkSemaphore released = make_semaphore(producer->device, true);
    const VkSemaphore acquired = make_semaphore(consumer->device, false);
    submit(producer, VK_NULL_HANDLE, released, producer->complete);

    const PFN_vkGetSemaphoreFdKHR get_fd =
        (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(producer->device, "vkGetSemaphoreFdKHR");
    const PFN_vkImportSemaphoreFdKHR import_fd =
        (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(consumer->device, "vkImportSemaphoreFdKHR");
    REQUIRE(get_fd && import_fd);
    const VkSemaphoreGetFdInfoKHR get = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = released, .handleType = sync_file};
    int fd = -1;
    VK_REQUIRE(get_fd(producer->device, &get, &fd));
    struct pollfd pending = {.fd = fd, .events = POLLIN};
    const int status = fd < 0 ? 1 : poll(&pending, 1, 0);
    REQUIRE(status == 0 || (status == 1 && (fd == -1 || pending.revents == POLLIN)));
    const VkImportSemaphoreFdInfoKHR import = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = acquired, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT, .handleType = sync_file, .fd = fd};
    VK_REQUIRE(import_fd(consumer->device, &import));
    submit(consumer, acquired, VK_NULL_HANDLE, consumer->complete);
    VK_REQUIRE(vkWaitForFences(consumer->device, 1, &consumer->complete, VK_TRUE, 10000000000ull));
    VK_REQUIRE(vkWaitForFences(producer->device, 1, &producer->complete, VK_TRUE, 10000000000ull));

    vkDestroySemaphore(consumer->device, acquired, NULL);
    vkDestroySemaphore(producer->device, released, NULL);
    return status == 0;
}

static void reset_context(struct context *context)
{
    VK_REQUIRE(vkResetFences(context->device, 1, &context->complete));
    VK_REQUIRE(vkResetCommandPool(context->device, context->pool, 0));
}

static void roundtrip(struct context *producer, struct context *consumer, uint32_t family,
                      const VkPhysicalDeviceMemoryProperties *props, uint32_t rgba)
{
    const bool shared = producer != consumer;
    struct image source = make_image(producer->device, shared);
    validate_layout(&source);
    const uint32_t type = memory_type(props, source.needs.memoryTypeBits,
        shared ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0, shared ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : 0);
    const VkExportMemoryAllocateInfo export = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = dma_buf};
    bind_image(producer->device, &source, type, shared ? &export : NULL);
    const struct image imported = shared ? import_image(producer->device, consumer->device, &source, props) : source;
    struct sampling sample = make_sampling(consumer->device, &imported, props);
    begin(producer);
    image_barrier(producer->command, &source, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    const VkClearColorValue color = {.float32 = {
        (rgba & 255) / 255.0f, ((rgba >> 8) & 255) / 255.0f,
        ((rgba >> 16) & 255) / 255.0f, (rgba >> 24) / 255.0f}};
    vkCmdClearColorImage(producer->command, source.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
    image_barrier(producer->command, &source, VK_PIPELINE_STAGE_TRANSFER_BIT,
        shared ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, shared ? 0 : VK_ACCESS_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
        shared ? family : VK_QUEUE_FAMILY_IGNORED, shared ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED);
    if (shared) {
        begin(consumer);
        image_barrier(consumer->command, &imported, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_EXTERNAL, family);
    }
    sample_pixels(consumer, &sample);
    bool was_pending = false;
    if (shared) {
        was_pending = handoff(producer, consumer);
        reset_context(producer);
    } else {
        submit(consumer, VK_NULL_HANDLE, VK_NULL_HANDLE, consumer->complete);
        VK_REQUIRE(vkWaitForFences(consumer->device, 1, &consumer->complete, VK_TRUE, 10000000000ull));
    }
    check_pixels(consumer->device, &sample, rgba);
    reset_context(consumer);
    destroy_sampling(consumer->device, &sample);
    if (shared)
        destroy_image(consumer->device, &imported);
    destroy_image(producer->device, &source);
    printf("NV_IMAGE_FRAME_PASS rgba=%08x pixels=%u pending_sync_file=%u\n", rgba, width * height, was_pending);
}

int main(int argc, char **argv)
{
    bool control = argc == 2 && strcmp(argv[1], "--software-control") == 0;
    if (argc != 1 && !control) {
        fprintf(stderr, "Usage: %s [--software-control]\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const VkApplicationInfo identity = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "brook-nv-image-roundtrip", .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo setup = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &identity};
    VkInstance instance;
    VK_REQUIRE(vkCreateInstance(&setup, NULL, &instance));
    uint32_t family;
    VkPhysicalDevice physical = choose_device(instance, control, &family);
    if (!control)
        require_external_support(physical);
    struct context producer = make_context(physical, family, !control);
    struct context separate = {0};
    if (!control)
        separate = make_context(physical, family, true);
    struct context *consumer = control ? &producer : &separate;
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    const uint32_t colors[] = {0xff694327, 0xff587fbc, 0xdd9426e1};
    for (unsigned i = 0; i < ARRAY_LENGTH(colors); ++i)
        roundtrip(&producer, consumer, family, &props, colors[i]);

    if (!control)
        destroy_context(consumer);
    destroy_context(&producer);
    vkDestroyInstance(instance, NULL);
    puts(control ? "NV_IMAGE_CONTROL_PASS frames=3" : "NV_IMAGE_VRAM_PASS frames=3");
    return 0;
}

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#include "memory_bandwidth_spv.h"

#define CHECK(call) do { \
    const VkResult rc = (call); \
    if (rc != VK_SUCCESS) { fprintf(stderr, "%s: VkResult %d\n", #call, rc); exit(1); } \
} while (0)

enum { lanes = 16384, group_size = 128, max_samples = 16, chunk_bytes = 4 << 20 };
enum Placement { vram, gart, shared, coherent };
struct Context {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties memory;
    uint32_t family, timestamp_bits;
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
};
struct Allocation { VkDeviceMemory memory; uint32_t type; VkDeviceSize alignment; };
struct Buffer { VkBuffer handle; struct Allocation alloc; };
struct Texture { VkImage image; VkImageView view; VkSampler sampler; struct Allocation alloc; };
struct Pipeline {
    VkDescriptorSetLayout bindings;
    VkDescriptorPool descriptors;
    VkPipelineLayout layout;
    VkPipeline handle;
    VkDescriptorSet set;
    VkQueryPool queries;
};
struct Parameters {
    uint32_t words, width, mode, sweeps;
    VkDeviceAddress source;
};
_Static_assert(offsetof(struct Parameters, source) == 16, "SPIR-V push constant address offset");
struct Measurement { double gpu_ns, wall_ns; };

static void fail(const char *message)
{
    fprintf(stderr, "%s\n", message);
    exit(1);
}

static unsigned number(const char *text, unsigned low, unsigned high)
{
    char *end;
    errno = 0;
    const unsigned long n = strtoul(text, &end, 10);
    if (errno || !*text || *end || n < low || n > high) fail("Numeric argument out of range");
    return (unsigned)n;
}

static void open_context(struct Context *c, enum Placement placement)
{
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                   .pApplicationName = "brook-vulkan-memory-bandwidth",
                                   .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                         .pApplicationInfo = &app};
    CHECK(vkCreateInstance(&create, NULL, &c->instance));
    uint32_t count = 0;
    CHECK(vkEnumeratePhysicalDevices(c->instance, &count, NULL));
    if (!count) fail("No Vulkan devices");
    VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
    if (!devices) fail("No device list storage");
    CHECK(vkEnumeratePhysicalDevices(c->instance, &count, devices));
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
        vkGetPhysicalDeviceProperties2(devices[i], &props);
        if ((placement == shared && props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ||
            (placement != shared && driver.driverID == VK_DRIVER_ID_MESA_NVK &&
             props.properties.vendorID == 0x10de && props.properties.deviceID == 0x1e87)) {
            c->physical = devices[i];
            c->props = props.properties;
            break;
        }
    }
    free(devices);
    if (!c->physical) fail(placement == shared ? "No software device for shared-memory control" : "No RTX 2080 NVK device");
    vkGetPhysicalDeviceMemoryProperties(c->physical, &c->memory);
    vkGetPhysicalDeviceQueueFamilyProperties(c->physical, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    if (!families) fail("No queue family storage");
    vkGetPhysicalDeviceQueueFamilyProperties(c->physical, &count, families);
    c->family = count;
    for (uint32_t i = 0; i < count; ++i) {
        if ((families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && families[i].timestampValidBits) {
            c->family = i;
            c->timestamp_bits = families[i].timestampValidBits;
            break;
        }
    }
    free(families);
    if (c->family == count) fail("No compute queue with GPU timestamps");

    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                           .queueFamilyIndex = c->family, .queueCount = 1,
                                           .pQueuePriorities = &priority};
    VkPhysicalDeviceBufferDeviceAddressFeatures address = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
    };
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &address,
    };
    vkGetPhysicalDeviceFeatures2(c->physical, &features);
    if (!address.bufferDeviceAddress) fail("Buffer device address unsupported");
    address.bufferDeviceAddressCaptureReplay = VK_FALSE;
    address.bufferDeviceAddressMultiDevice = VK_FALSE;
    const VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &address,
                                     .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue};
    CHECK(vkCreateDevice(c->physical, &info, NULL, &c->device));
    vkGetDeviceQueue(c->device, c->family, 0, &c->queue);
    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                          .queueFamilyIndex = c->family};
    CHECK(vkCreateCommandPool(c->device, &pool, NULL, &c->pool));
    const VkCommandBufferAllocateInfo cmd = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                             .commandPool = c->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                             .commandBufferCount = 1};
    CHECK(vkAllocateCommandBuffers(c->device, &cmd, &c->cmd));
    const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHECK(vkCreateFence(c->device, &fence, NULL, &c->fence));
}

static struct Allocation allocate(struct Context *c, VkMemoryRequirements req, enum Placement placement,
                                  VkMemoryAllocateFlags flags)
{
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t i;
    for (i = 0; i < c->memory.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i))) continue;
        const VkMemoryType type = c->memory.memoryTypes[i];
        const int local_heap = (c->memory.memoryHeaps[type.heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
        const int local_type = (type.propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
        if (placement == vram) {
            if (local_heap && local_type && !(type.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) break;
        } else if ((type.propertyFlags & host) == host) {
            if (placement != gart || (!local_heap && !local_type)) break;
        }
    }
    if (i == c->memory.memoryTypeCount) fail("No memory type meets required residency");
    const VkMemoryAllocateFlagsInfo address = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = flags,
    };
    const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                       .pNext = flags ? &address : NULL,
                                       .allocationSize = req.size, .memoryTypeIndex = i};
    struct Allocation out = {.type = i, .alignment = req.alignment};
    CHECK(vkAllocateMemory(c->device, &info, NULL, &out.memory));
    return out;
}

static struct Buffer buffer(struct Context *c, VkDeviceSize size, VkBufferUsageFlags usage, enum Placement placement)
{
    struct Buffer out;
    const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
    CHECK(vkCreateBuffer(c->device, &info, NULL, &out.handle));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(c->device, out.handle, &req);
    const VkMemoryAllocateFlags flags = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ?
                                       VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0;
    out.alloc = allocate(c, req, placement, flags);
    CHECK(vkBindBufferMemory(c->device, out.handle, out.alloc.memory, 0));
    return out;
}

static struct Texture texture(struct Context *c, uint32_t width, uint32_t height, enum Placement placement)
{
    VkFormatProperties format;
    vkGetPhysicalDeviceFormatProperties(c->physical, VK_FORMAT_R32_UINT, &format);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((format.optimalTilingFeatures & needed) != needed) fail("R32_UINT optimal sampled texture unsupported");
    const VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R32_UINT, .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    struct Texture out;
    CHECK(vkCreateImage(c->device, &info, NULL, &out.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(c->device, out.image, &req);
    out.alloc = allocate(c, req, placement, 0);
    CHECK(vkBindImageMemory(c->device, out.image, out.alloc.memory, 0));
    const VkImageViewCreateInfo view = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = out.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32_UINT,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    CHECK(vkCreateImageView(c->device, &view, NULL, &out.view));
    const VkSamplerCreateInfo sampler = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                          .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST};
    CHECK(vkCreateSampler(c->device, &sampler, NULL, &out.sampler));
    return out;
}

static void begin(struct Context *c)
{
    const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                           .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkResetCommandBuffer(c->cmd, 0));
    CHECK(vkBeginCommandBuffer(c->cmd, &info));
}
static void submit(struct Context *c)
{
    const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                               .commandBufferCount = 1, .pCommandBuffers = &c->cmd};
    CHECK(vkEndCommandBuffer(c->cmd));
    CHECK(vkResetFences(c->device, 1, &c->fence));
    CHECK(vkQueueSubmit(c->queue, 1, &info, c->fence));
    CHECK(vkWaitForFences(c->device, 1, &c->fence, VK_TRUE, 30000000000ull));
}

static uint32_t value(uint32_t index)
{
    return (index * 0x7f4a7c15u) ^ ((index >> 7) + 0xc40203u);
}

static void upload(struct Context *c, VkBuffer dst, VkImage image, uint32_t width, uint32_t height, enum Placement placement)
{
    struct Buffer staging = buffer(c, chunk_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, placement);
    void *mapped;
    CHECK(vkMapMemory(c->device, staging.alloc.memory, 0, chunk_bytes, 0, &mapped));
    uint32_t *data = mapped;
    VkImageMemoryBarrier transition = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .image = image,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    begin(c);
    vkCmdPipelineBarrier(c->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &transition);
    submit(c);
    const uint32_t rows_per_chunk = chunk_bytes / (width * sizeof(uint32_t));
    for (uint32_t y = 0; y < height;) {
        const uint32_t rows = height - y < rows_per_chunk ? height - y : rows_per_chunk;
        const uint32_t words = rows * width;
        for (uint32_t i = 0; i < words; ++i) data[i] = value(y * width + i);
        const VkBufferCopy slice = {.dstOffset = (VkDeviceSize)y * width * 4, .size = (VkDeviceSize)words * 4};
        const VkBufferImageCopy region = {
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {0, (int32_t)y, 0}, .imageExtent = {width, rows, 1},
        };
        begin(c);
        vkCmdCopyBuffer(c->cmd, staging.handle, dst, 1, &slice);
        vkCmdCopyBufferToImage(c->cmd, staging.handle, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        submit(c);
        y += rows;
    }
    transition.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    transition.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    transition.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    transition.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    const VkBufferMemoryBarrier read_ready = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .buffer = dst, .size = VK_WHOLE_SIZE,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
    };
    begin(c);
    vkCmdPipelineBarrier(c->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, NULL, 1, &read_ready, 1, &transition);
    submit(c);
    vkUnmapMemory(c->device, staging.alloc.memory);
    vkDestroyBuffer(c->device, staging.handle, NULL);
    vkFreeMemory(c->device, staging.alloc.memory, NULL);
}

static struct Pipeline pipeline(struct Context *c, struct Texture tex, VkBuffer output)
{
    struct Pipeline p;
    const VkDescriptorSetLayoutBinding entries[] = {
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    const VkDescriptorSetLayoutCreateInfo bindings = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                      .bindingCount = 2, .pBindings = entries};
    CHECK(vkCreateDescriptorSetLayout(c->device, &bindings, NULL, &p.bindings));
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
                                          {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}};
    const VkDescriptorPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                             .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes};
    CHECK(vkCreateDescriptorPool(c->device, &pool, NULL, &p.descriptors));
    const VkDescriptorSetAllocateInfo set = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                             .descriptorPool = p.descriptors, .descriptorSetCount = 1,
                                             .pSetLayouts = &p.bindings};
    CHECK(vkAllocateDescriptorSets(c->device, &set, &p.set));
    const VkDescriptorBufferInfo dst = {output, 0, VK_WHOLE_SIZE};
    const VkDescriptorImageInfo img = {tex.sampler, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet write[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = p.set, .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &img},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = p.set, .dstBinding = 2,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dst},
    };
    vkUpdateDescriptorSets(c->device, 2, write, 0, NULL);
    const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct Parameters)};
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                               .setLayoutCount = 1, .pSetLayouts = &p.bindings,
                                               .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    CHECK(vkCreatePipelineLayout(c->device, &layout, NULL, &p.layout));
    const VkShaderModuleCreateInfo spv = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                          .codeSize = sizeof(memory_code), .pCode = memory_code};
    VkShaderModule shader;
    CHECK(vkCreateShaderModule(c->device, &spv, NULL, &shader));
    const VkComputePipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = p.layout,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"},
    };
    CHECK(vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &info, NULL, &p.handle));
    vkDestroyShaderModule(c->device, shader, NULL);
    const VkQueryPoolCreateInfo timer = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                         .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
    CHECK(vkCreateQueryPool(c->device, &timer, NULL, &p.queries));
    return p;
}

static uint64_t monotonic_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) fail("CLOCK_MONOTONIC unavailable");
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static struct Measurement measure(struct Context *c, struct Pipeline p, struct Parameters params)
{
    begin(c);
    vkCmdResetQueryPool(c->cmd, p.queries, 0, 2);
    vkCmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.handle);
    vkCmdBindDescriptorSets(c->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 1, &p.set, 0, NULL);
    vkCmdPushConstants(c->cmd, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
    vkCmdWriteTimestamp(c->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, p.queries, 0);
    vkCmdDispatch(c->cmd, lanes / group_size, 1, 1);
    vkCmdWriteTimestamp(c->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, p.queries, 1);
    const VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(c->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &host, 0, NULL, 0, NULL);
    const uint64_t start = monotonic_ns();
    submit(c);
    const uint64_t wall = monotonic_ns() - start;
    uint64_t time[2];
    CHECK(vkGetQueryPoolResults(c->device, p.queries, 0, 2, sizeof(time), time, sizeof(time[0]),
                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    uint64_t elapsed = time[1] - time[0];
    if (c->timestamp_bits < 64) elapsed &= (1ull << c->timestamp_bits) - 1;
    if (!elapsed) fail("GPU timestamps did not advance");
    return (struct Measurement){elapsed * (double)c->props.limits.timestampPeriod, (double)wall};
}

static void verify(const uint32_t *gpu, const struct Parameters params)
{
    for (uint32_t lane = 0; lane < lanes; ++lane) {
        uint32_t expected = 0;
        for (uint32_t i = lane; i < params.words; i += lanes) {
            const uint32_t index = params.mode ? (i * 0x9e3779b1u + 0x1735u) & (params.words - 1u) : i;
            expected += value(index);
        }
        expected *= params.sweeps;
        if (gpu[lane] != expected) {
            fprintf(stderr, "mode %u lane %u expected %08x got %08x\n", params.mode, lane, expected, gpu[lane]);
            exit(1);
        }
    }
}

static int compare_ns(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    enum Placement placement = vram;
    unsigned mib = 64, samples = 7, target_ms = 60;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--placement") && i + 1 < argc) {
            const char *mode = argv[++i];
            if (!strcmp(mode, "vram")) placement = vram;
            else if (!strcmp(mode, "gart")) placement = gart;
            else if (!strcmp(mode, "shared")) placement = shared;
            else fail("Unknown placement");
        } else if (!strcmp(argv[i], "--mib") && i + 1 < argc) mib = number(argv[++i], 8, 1024);
        else if (!strcmp(argv[i], "--samples") && i + 1 < argc) samples = number(argv[++i], 3, max_samples);
        else if (!strcmp(argv[i], "--target-ms") && i + 1 < argc) target_ms = number(argv[++i], 1, 500);
        else fail("Usage: vulkan-memory-bandwidth [--placement vram|gart|shared] [--mib 8..1024] "
                  "[--samples 3..16] [--target-ms 1..500]");
    }
    if (mib & (mib - 1)) fail("Working-set MiB must be a power of two");
    const uint32_t bytes = mib << 20, words = bytes / 4;
    uint32_t width = 1;
    while ((uint64_t)width * width * 4 <= words) width *= 2;
    const uint32_t height = words / width;
    struct Context c = {0};
    open_context(&c, placement);
    if (height > c.props.limits.maxImageDimension2D ||
        width > c.props.limits.maxImageDimension2D || c.props.limits.maxMemoryAllocationCount < 4)
        fail("Working set exceeds a Vulkan device limit");

    const enum Placement host = placement == shared ? coherent : gart;
    const struct Buffer input = buffer(&c, bytes, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT, placement);
    const VkBufferDeviceAddressInfo address_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = input.handle,
    };
    const VkDeviceAddress source = vkGetBufferDeviceAddress(c.device, &address_info);
    if (!source) fail("GPU buffer address unavailable");
    printf("buffer_gpu_va=0x%" PRIx64 "\n", (uint64_t)source);
    const struct Texture tex = texture(&c, width, height, placement);
    const struct Buffer output = buffer(&c, lanes * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host);
    void *mapped;
    CHECK(vkMapMemory(c.device, output.alloc.memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    upload(&c, input.handle, tex.image, width, height, host);
    const struct Pipeline p = pipeline(&c, tex, output.handle);

    printf("device=%s placement=%s set_mib=%u texture=%ux%u workgroups=%u upload_chunk_bytes=%d timestamp_bits=%u timestamp_period_ns=%.9g\n",
           c.props.deviceName, placement == vram ? "vram" : placement == gart ? "gart" : "software_shared",
           mib, width, height, lanes / group_size, chunk_bytes, c.timestamp_bits, c.props.limits.timestampPeriod);
    const struct Allocation memory[] = {input.alloc, tex.alloc, output.alloc};
    const char *names[] = {"buffer", "texture", "result"};
    for (unsigned i = 0; i < 3; ++i) {
        const VkMemoryType type = c.memory.memoryTypes[memory[i].type];
        const VkMemoryHeap heap = c.memory.memoryHeaps[type.heapIndex];
        printf("memory=%s type=%u heap=%u flags=0x%x heap_flags=0x%x alignment=%" PRIu64 "\n",
               names[i], memory[i].type, type.heapIndex, type.propertyFlags, heap.flags, (uint64_t)memory[i].alignment);
    }

    const char *modes[] = {"stream", "gather", "texture"};
    for (uint32_t mode = 0; mode < 3; ++mode) {
        struct Parameters params = {words, width, mode, 1, source};
        struct Measurement calibration = measure(&c, p, params);
        verify(mapped, params);
        const double target_ns = target_ms * 1e6;
        while (calibration.gpu_ns < target_ns && params.sweeps < 4096) {
            const double scale = target_ns / calibration.gpu_ns * params.sweeps;
            params.sweeps = scale >= 4095 ? 4096 : (unsigned)scale + 1;
            calibration = measure(&c, p, params);
        }
        verify(mapped, params);
        double gpu[max_samples], wall[max_samples];
        for (unsigned i = 0; i < samples; ++i) {
            const struct Measurement elapsed = measure(&c, p, params);
            gpu[i] = elapsed.gpu_ns;
            wall[i] = elapsed.wall_ns;
        }
        verify(mapped, params);
        qsort(gpu, samples, sizeof(gpu[0]), compare_ns);
        qsort(wall, samples, sizeof(wall[0]), compare_ns);
        const double median_gpu = (gpu[samples / 2] + gpu[(samples - 1) / 2]) / 2;
        const double median_wall = (wall[samples / 2] + wall[(samples - 1) / 2]) / 2;
        const uint64_t logical_bytes = (uint64_t)bytes * params.sweeps;
        printf("mode=%s samples=%u sweeps=%u logical_bytes=%" PRIu64
               " gpu_median_ms=%.6f wall_median_ms=%.6f gpu_logical_GBps=%.4f wall_logical_GBps=%.4f "
               "gpu_min_ms=%.6f checked_lanes=%u\n",
               modes[mode], samples, params.sweeps, logical_bytes, median_gpu / 1e6, median_wall / 1e6,
               logical_bytes / median_gpu, logical_bytes / median_wall, gpu[0] / 1e6, lanes);
    }

    vkDestroyQueryPool(c.device, p.queries, NULL);
    vkDestroyPipeline(c.device, p.handle, NULL);
    vkDestroyPipelineLayout(c.device, p.layout, NULL);
    vkDestroyDescriptorPool(c.device, p.descriptors, NULL);
    vkDestroyDescriptorSetLayout(c.device, p.bindings, NULL);
    vkUnmapMemory(c.device, output.alloc.memory);
    vkDestroyBuffer(c.device, output.handle, NULL);
    vkFreeMemory(c.device, output.alloc.memory, NULL);
    vkDestroySampler(c.device, tex.sampler, NULL);
    vkDestroyImageView(c.device, tex.view, NULL);
    vkDestroyImage(c.device, tex.image, NULL);
    vkFreeMemory(c.device, tex.alloc.memory, NULL);
    vkDestroyBuffer(c.device, input.handle, NULL);
    vkFreeMemory(c.device, input.alloc.memory, NULL);
    vkDestroyFence(c.device, c.fence, NULL);
    vkDestroyCommandPool(c.device, c.pool, NULL);
    vkDestroyDevice(c.device, NULL);
    vkDestroyInstance(c.instance, NULL);
    return 0;
}

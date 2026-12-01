// Verify CPU writes to a local, host-visible heap reach a GPU transfer and
// that the same BAR mapping sees the GPU write back.
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK(call) do { \
    VkResult result = (call); \
    if (result != VK_SUCCESS) { \
        fprintf(stderr, "%s failed (%d)\n", #call, result); \
        exit(1); \
    } \
} while (0)

enum { bytes = 256 * 1024 };
static const VkMemoryPropertyFlags coherent =
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
static uint64_t bar_size = 48ull << 20;

struct buffer {
    VkBuffer handle;
    VkDeviceMemory memory;
    uint32_t *data;
    uint32_t type, heap;
};

static struct buffer make_buffer(VkDevice device, VkPhysicalDeviceMemoryProperties *props,
                                 int local, int control, VkDeviceSize length)
{
    struct buffer out = {0};
    const VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = length,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    CHECK(vkCreateBuffer(device, &info, NULL, &out.handle));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, out.handle, &req);
    for (uint32_t i = 0; i < props->memoryTypeCount; ++i) {
        const VkMemoryType *type = &props->memoryTypes[i];
        const VkMemoryHeap *heap = &props->memoryHeaps[type->heapIndex];
        if (!(req.memoryTypeBits & (1u << i)) || (type->propertyFlags & coherent) != coherent)
            continue;
        const int device_local = (type->propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
        if (!control && (device_local != local || (local && heap->size != bar_size)))
            continue;
        const VkMemoryAllocateInfo alloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size,
            .memoryTypeIndex = i,
        };
        CHECK(vkAllocateMemory(device, &alloc, NULL, &out.memory));
        CHECK(vkBindBufferMemory(device, out.handle, out.memory, 0));
        void *map;
        CHECK(vkMapMemory(device, out.memory, 0, length, 0, &map));
        out.data = map;
        out.type = i;
        out.heap = type->heapIndex;
        return out;
    }
    if (local)
        fprintf(stderr, "No compatible coherent local memory type on %" PRIu64 " MiB heap\n",
                bar_size >> 20);
    else fprintf(stderr, "No compatible coherent host memory type\n");
    exit(1);
}

static void copy_and_check(VkDevice device, VkQueue queue, VkCommandBuffer cmd,
                           struct buffer *from, struct buffer *to, uint32_t salt,
                           struct buffer *churn, size_t length, int host_read_barrier)
{
    for (uint32_t i = 0; i < bytes / sizeof(uint32_t); ++i)
        from->data[i] = (i * 2654435761u) ^ salt;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    const VkBufferCopy region = {.size = bytes};
    vkCmdCopyBuffer(cmd, from->handle, to->handle, 1, &region);
    if (host_read_barrier) {
        const VkBufferMemoryBarrier barrier = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = to->handle,
            .size = bytes,
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, NULL, 1, &barrier, 0, NULL);
    }
    CHECK(vkEndCommandBuffer(cmd));
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    // Keep touching the same BO after submission. The CPU touches disjoint
    // slots outside the 256 KiB GPU transfer.
    if (churn) {
        volatile uint32_t *mapped = churn->data;
        for (size_t i = bytes; i < length; i += 64 * 1024)
            mapped[i / sizeof(uint32_t)] = (uint32_t)i ^ salt;
    }
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull));
    for (uint32_t i = 0; i < bytes / sizeof(uint32_t); ++i) {
        if (to->data[i] != ((i * 2654435761u) ^ salt)) {
            fprintf(stderr, "GPU copy %u -> %u mismatch at word %u, got 0x%08x\n",
                    from->type, to->type, i, to->data[i]);
            exit(1);
        }
    }
    if (churn) {
        for (size_t i = bytes; i < length; i += 64 * 1024) {
            if (churn->data[i / sizeof(uint32_t)] != ((uint32_t)i ^ salt)) {
                fprintf(stderr, "CPU write lost while GPU transfer was submitted at byte %zu\n", i);
                exit(1);
            }
        }
    }
    vkDestroyFence(device, fence, NULL);
}

static void destroy_buffer(VkDevice device, struct buffer *buffer)
{
    vkUnmapMemory(device, buffer->memory);
    vkDestroyBuffer(device, buffer->handle, NULL);
    vkFreeMemory(device, buffer->memory, NULL);
}

static void check_oversubscription(VkDevice device, VkQueue queue, VkCommandBuffer cmd,
                                   VkPhysicalDeviceMemoryProperties *props, struct buffer *host, int control)
{
    enum { count = 4, stride = 64 * 1024 };
    const size_t length = control ? 1024 * 1024 : 192 * 1024 * 1024;
    const size_t slots = length / stride;
    const size_t total = count * slots;
    struct buffer local[count];
    for (size_t i = 0; i < count; ++i)
        local[i] = make_buffer(device, props, 1, control, length);
    for (size_t i = 0; i < total; ++i) {
        const size_t index = (i * 4093) % total;
        const size_t word = (index % slots) * stride / sizeof(uint32_t);
        local[index / slots].data[word] = (uint32_t)index ^ 0x84270f61u;
    }
    for (size_t i = total; i-- > 0;) {
        const size_t index = (i * 5099) % total;
        const size_t word = (index % slots) * stride / sizeof(uint32_t);
        if (local[index / slots].data[word] != ((uint32_t)index ^ 0x84270f61u)) {
            fprintf(stderr, "Mapped slot %zu lost data across eviction\n", index);
            exit(1);
        }
    }
    for (size_t i = 0; i < count; ++i) {
        copy_and_check(device, queue, cmd, &local[i], host, (uint32_t)i ^ 0x29ba3d10u, &local[i], length, 0);
        copy_and_check(device, queue, cmd, host, &local[i], (uint32_t)i ^ 0x50b0ce32u, &local[i], length, 0);
        destroy_buffer(device, &local[i]);
    }
    printf("Persistent-map test PASS, %zu MiB mapped, %zu slots, GPU copies both ways\n",
           count * length / (1024 * 1024), total);
}

int main(int argc, char **argv)
{
    int control = 0, oversubscribe = 0, gart = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--allow-shared-heap")) control = 1;
        else if (!strcmp(argv[i], "--oversubscribe")) oversubscribe = 1;
        else if (!strcmp(argv[i], "--gart-coherence")) gart = 1;
        else {
            fprintf(stderr, "Usage: %s [--allow-shared-heap] [--oversubscribe|--gart-coherence]\n", argv[0]);
            return 2;
        }
    }
    if (gart && oversubscribe) {
        fprintf(stderr, "--gart-coherence conflicts with --oversubscribe\n");
        return 2;
    }
    if (oversubscribe) bar_size = 1ull << 30;
    const VkInstanceCreateInfo init = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    VkInstance instance;
    CHECK(vkCreateInstance(&init, NULL, &instance));
    VkPhysicalDevice list[16], physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties gpu;
    uint32_t count = sizeof(list) / sizeof(list[0]);
    CHECK(vkEnumeratePhysicalDevices(instance, &count, list));
    for (uint32_t i = 0; i < count; ++i) {
        vkGetPhysicalDeviceProperties(list[i], &gpu);
        if (control || (gpu.vendorID == 0x10de && gpu.deviceID == 0x1e87 &&
                        gpu.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)) {
            physical = list[i];
            break;
        }
    }
    if (!physical) {
        fprintf(stderr, "No TU104 RTX 2080 Vulkan device\n");
        return 1;
    }
    VkQueueFamilyProperties families[32];
    count = sizeof(families) / sizeof(families[0]);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        ++family;
    if (family == count) {
        fprintf(stderr, "No graphics queue\n");
        return 1;
    }
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
        .queueCount = 1, .pQueuePriorities = &priority,
    };
    const VkDeviceCreateInfo dev_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
    };
    VkDevice device;
    CHECK(vkCreateDevice(physical, &dev_info, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);

    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    struct buffer local = make_buffer(device, &props, !gart, control, bytes);
    struct buffer host = make_buffer(device, &props, 0, control, bytes);
    const VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
    };
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    const VkCommandBufferAllocateInfo cmd_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .commandBufferCount = 1,
    };
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(device, &cmd_info, &cmd));
    if (gart) {
        enum { rounds = 128 };
        // The same two host mappings survive every submit. Alternating the
        // direction and changing the pattern forces repeated CPU overwrites
        // of lines the GPU just read or dirtied.
        for (uint32_t i = 0; i < rounds; ++i) {
            copy_and_check(device, queue, cmd, &local, &host, 2 * i + 1, NULL, 0, 1);
            copy_and_check(device, queue, cmd, &host, &local, 2 * i + 2, NULL, 0, 1);
        }
        printf("%s: %s, memory types %u/%u, %u submits, %u bytes each\n",
               control ? "Vulkan coherence control PASS" : "GART coherence PASS", gpu.deviceName, local.type, host.type, 2 * rounds, bytes);
    } else {
        copy_and_check(device, queue, cmd, &local, &host, 0x1298345d, NULL, 0, 0);
        copy_and_check(device, queue, cmd, &host, &local, 0xba93a155, NULL, 0, 0);
        printf("%s: %s, local type %u heap %u (%" PRIu64 " bytes), host type %u, %u bytes each way\n",
               control ? "Vulkan control PASS" : "BAR1 round-trip PASS", gpu.deviceName,
               local.type, local.heap, (uint64_t)props.memoryHeaps[local.heap].size, host.type, bytes);
        if (oversubscribe) check_oversubscription(device, queue, cmd, &props, &host, control);
    }
    vkDestroyCommandPool(device, pool, NULL);
    destroy_buffer(device, &local);
    destroy_buffer(device, &host);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return 0;
}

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
static const uint64_t bar_size = 48ull << 20;

struct buffer {
    VkBuffer handle;
    VkDeviceMemory memory;
    uint32_t *data;
    uint32_t type, heap;
};

static struct buffer make_buffer(VkDevice device, VkPhysicalDeviceMemoryProperties *props,
                                 int local, int control)
{
    struct buffer out = {0};
    const VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes,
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
        CHECK(vkMapMemory(device, out.memory, 0, bytes, 0, &map));
        out.data = map;
        out.type = i;
        out.heap = type->heapIndex;
        return out;
    }
    fprintf(stderr, "No compatible coherent %s memory type\n", local ? "48 MiB local" : "host");
    exit(1);
}

static void copy_and_check(VkDevice device, VkQueue queue, VkCommandBuffer cmd,
                           struct buffer *from, struct buffer *to, uint32_t salt)
{
    for (uint32_t i = 0; i < bytes / sizeof(uint32_t); ++i)
        from->data[i] = (i * 2654435761u) ^ salt;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    const VkBufferCopy region = {.size = bytes};
    vkCmdCopyBuffer(cmd, from->handle, to->handle, 1, &region);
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
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull));
    for (uint32_t i = 0; i < bytes / sizeof(uint32_t); ++i) {
        if (to->data[i] != ((i * 2654435761u) ^ salt)) {
            fprintf(stderr, "GPU copy %u -> %u mismatch at word %u, got 0x%08x\n",
                    from->type, to->type, i, to->data[i]);
            exit(1);
        }
    }
    vkDestroyFence(device, fence, NULL);
}

int main(int argc, char **argv)
{
    const int control = argc == 2 && strcmp(argv[1], "--allow-shared-heap") == 0;
    if (argc != 1 && !control) {
        fprintf(stderr, "Usage: %s [--allow-shared-heap]\n", argv[0]);
        return 2;
    }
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
    struct buffer local = make_buffer(device, &props, 1, control);
    struct buffer host = make_buffer(device, &props, 0, control);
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
    copy_and_check(device, queue, cmd, &local, &host, 0x1298345d);
    copy_and_check(device, queue, cmd, &host, &local, 0xba93a155);
    printf("%s: %s, local type %u heap %u (%" PRIu64 " bytes), host type %u, %u bytes each way\n",
           control ? "Vulkan control PASS" : "BAR1 round-trip PASS", gpu.deviceName,
           local.type, local.heap, (uint64_t)props.memoryHeaps[local.heap].size, host.type, bytes);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyBuffer(device, local.handle, NULL);
    vkDestroyBuffer(device, host.handle, NULL);
    vkFreeMemory(device, local.memory, NULL);
    vkFreeMemory(device, host.memory, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return 0;
}

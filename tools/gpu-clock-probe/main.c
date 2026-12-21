// brook-gpu-clock-probe: measures the GPU's shader (SM) clock from the GPU itself.
//
// One workgroup reads the SM cycle counter (VK_KHR_shader_clock) before and after a dependent FMA
// loop, and GPU timestamps bracket the dispatch. Cycles over nanoseconds is the SM clock. Pairs of
// runs at N and 2N iterations give a second estimate from the differences, which cancels the fixed
// launch and timestamp overhead; the two must agree (the self-check). A sample whose cycles per
// iteration is well above the best seen was disturbed (preempted or migrated) and is not "clean".
// Each sample is a few milliseconds of one workgroup, spaced --interval-ms apart, so it can run
// beside a game. --warm-ms first fills the GPU with the same loop so an idle GPU leaves its idle
// clock before the measurement.
//
// --bandwidth [MiB] is a separate mode: a GPU-timestamped streaming copy through a device-local,
// non-host-visible buffer (a compute copy and a vkCmdCopyBuffer), reported as GB/s of read plus
// write traffic, which shows the memory clock the GPU is running at. See README.md.
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#include "bandwidth_spv.h"
#include "clock_spv.h"
#include "stats.h"

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "GPU_CLOCK_ERROR %s = %d\n", #call, (int)r_); exit(2); } } while (0)

enum { NvidiaVendor = 0x10de, MaxSamples = 4096, WarmGroups = 4096 };
// --bandwidth: buffer size limits and default in MiB, the copy shader's workgroup size and element
// size, the dispatch limit every Vulkan device supports, and the GPU time one sample should stay under.
enum { BandwidthDefaultMiB = 256, BandwidthMinMiB = 16, BandwidthMaxMiB = 2048, CopyGroupSize = 256,
       CopyElementBytes = 16, MaxGroupsX = 65535, BandwidthWarmRuns = 3 };
static const double SampleLimitMs = 50.0;

struct Options { int device; unsigned samples, intervalMs, timerCheckMs, bandwidthMiB; double targetMs, warmMs; };
struct Result { uint32_t start[2], end[2]; float sink; uint32_t padding; };
struct Gpu {
    VkInstance instance; VkPhysicalDevice physical; VkDevice device; VkQueue queue;
    uint32_t family; double periodNs; uint64_t timestampMask;
    VkBuffer buffer; VkDeviceMemory memory; struct Result* mapped;
    VkDescriptorSetLayout setLayout; VkPipelineLayout layout; VkPipeline pipeline;
    VkDescriptorPool pool; VkDescriptorSet set; VkQueryPool queries;
    VkCommandPool commandPool; VkCommandBuffer commands; VkFence fence;
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE]; uint32_t vendor, driverVersion;
};

static void usage(void)
{
    fprintf(stderr, "usage: brook-gpu-clock-probe [--samples N] [--interval-ms MS] [--target-ms MS]\n"
                    "                             [--warm-ms MS] [--timer-check-ms MS] [--device INDEX]\n"
                    "                             [--bandwidth [MiB]]\n");
    exit(1);
}

static struct Options parse(int argc, char** argv)
{
    struct Options o = { .device = -1, .samples = 20, .intervalMs = 200, .targetMs = 2.0, .warmMs = 0.0, .timerCheckMs = 1000 };
    for (int i = 1; i < argc; ++i) {
        const char* v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(argv[i], "--samples") && v) o.samples = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--interval-ms") && v) o.intervalMs = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--target-ms") && v) o.targetMs = strtod(argv[++i], NULL);
        else if (!strcmp(argv[i], "--warm-ms") && v) o.warmMs = strtod(argv[++i], NULL);
        else if (!strcmp(argv[i], "--device") && v) o.device = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--timer-check-ms") && v) o.timerCheckMs = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--bandwidth")) {
            // The size is optional: take the next argument only when it is a number.
            o.bandwidthMiB = BandwidthDefaultMiB;
            if (v && v[0] >= '0' && v[0] <= '9') o.bandwidthMiB = (unsigned)strtoul(argv[++i], NULL, 10);
            if (o.bandwidthMiB < BandwidthMinMiB || o.bandwidthMiB > BandwidthMaxMiB) usage();
        }
        else usage();
    }
    if (o.samples < 2 || o.samples > MaxSamples || o.targetMs <= 0.0 || o.warmMs < 0.0) usage();
    return o;
}

static void sleep_ms(unsigned ms)
{
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) && errno == EINTR) {}
}

static int has_extension(VkPhysicalDevice physical, const char* name)
{
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(physical, NULL, &n, NULL);
    VkExtensionProperties* list = calloc(n ? n : 1, sizeof *list);
    vkEnumerateDeviceExtensionProperties(physical, NULL, &n, list);
    int found = 0;
    for (uint32_t i = 0; i < n && !found; ++i) found = !strcmp(list[i].extensionName, name);
    free(list);
    return found;
}

// The requested device, else the first NVIDIA one, else device 0.
static VkPhysicalDevice pick(VkInstance instance, int wanted)
{
    uint32_t n = 0;
    CHECK(vkEnumeratePhysicalDevices(instance, &n, NULL));
    if (!n) { fprintf(stderr, "GPU_CLOCK_ERROR no Vulkan devices\n"); exit(2); }
    VkPhysicalDevice* list = calloc(n, sizeof *list);
    CHECK(vkEnumeratePhysicalDevices(instance, &n, list));
    VkPhysicalDevice chosen = list[0];
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(list[i], &p);
        printf("GPU_CLOCK_DEVICE index=%u name=\"%s\" vendor=0x%04x\n", i, p.deviceName, p.vendorID);
        if (wanted >= 0 ? (int)i == wanted : p.vendorID == NvidiaVendor) { chosen = list[i]; wanted = (int)i; }
    }
    free(list);
    return chosen;
}

static uint32_t memory_type(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties m; vkGetPhysicalDeviceMemoryProperties(physical, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (m.memoryTypes[i].propertyFlags & want) == want) return i;
    fprintf(stderr, "GPU_CLOCK_ERROR no host-visible coherent memory\n"); exit(2);
}

// Instance, device, queue, timestamp queries, command buffer and fence: shared by both modes.
// The clock mode needs VK_KHR_shader_clock; the bandwidth mode does not.
static void setup_device(struct Gpu* g, int wanted, int clock)
{
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "brook-gpu-clock-probe", .apiVersion = VK_API_VERSION_1_1 };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    CHECK(vkCreateInstance(&ici, NULL, &g->instance));
    g->physical = pick(g->instance, wanted);
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(g->physical, &props);
    memcpy(g->name, props.deviceName, sizeof g->name);
    g->vendor = props.vendorID; g->driverVersion = props.driverVersion;
    g->periodNs = props.limits.timestampPeriod;

    if (clock && !has_extension(g->physical, VK_KHR_SHADER_CLOCK_EXTENSION_NAME)) {
        fprintf(stderr, "GPU_CLOCK_ERROR %s lacks VK_KHR_shader_clock\n", g->name); exit(3); }
    if (clock) {
        VkPhysicalDeviceShaderClockFeaturesKHR clockFeatures = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CLOCK_FEATURES_KHR };
        VkPhysicalDeviceFeatures2 features = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &clockFeatures };
        vkGetPhysicalDeviceFeatures2(g->physical, &features);
        printf("GPU_CLOCK_FEATURES subgroup_clock=%u device_clock=%u\n",
               clockFeatures.shaderSubgroupClock, clockFeatures.shaderDeviceClock);
        if (!clockFeatures.shaderSubgroupClock) { fprintf(stderr, "GPU_CLOCK_ERROR no shaderSubgroupClock\n"); exit(3); }
    }

    uint32_t nf = 0; vkGetPhysicalDeviceQueueFamilyProperties(g->physical, &nf, NULL);
    VkQueueFamilyProperties* families = calloc(nf, sizeof *families);
    vkGetPhysicalDeviceQueueFamilyProperties(g->physical, &nf, families);
    uint32_t validBits = 0; g->family = UINT32_MAX;
    for (uint32_t i = 0; i < nf && g->family == UINT32_MAX; ++i)
        if ((families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && families[i].timestampValidBits) {
            g->family = i; validBits = families[i].timestampValidBits; }
    free(families);
    if (g->family == UINT32_MAX) { fprintf(stderr, "GPU_CLOCK_ERROR no compute queue with timestamps\n"); exit(3); }
    g->timestampMask = validBits >= 64 ? ~0ull : (1ull << validBits) - 1;

    const float priority = 0.0f;   // lowest: it must not push the game around
    const VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = g->family, .queueCount = 1, .pQueuePriorities = &priority };
    VkPhysicalDeviceShaderClockFeaturesKHR enable = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CLOCK_FEATURES_KHR,
        .shaderSubgroupClock = VK_TRUE };
    const char* extensions[] = { VK_KHR_SHADER_CLOCK_EXTENSION_NAME };
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = clock ? &enable : NULL,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .enabledExtensionCount = clock ? 1 : 0,
        .ppEnabledExtensionNames = extensions };
    CHECK(vkCreateDevice(g->physical, &dci, NULL, &g->device));
    vkGetDeviceQueue(g->device, g->family, 0, &g->queue);

    const VkQueryPoolCreateInfo qpi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 };
    CHECK(vkCreateQueryPool(g->device, &qpi, NULL, &g->queries));
    const VkCommandPoolCreateInfo cpo = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g->family };
    CHECK(vkCreateCommandPool(g->device, &cpo, NULL, &g->commandPool));
    const VkCommandBufferAllocateInfo cba = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g->commandPool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    CHECK(vkAllocateCommandBuffers(g->device, &cba, &g->commands));
    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    CHECK(vkCreateFence(g->device, &fci, NULL, &g->fence));
}

// The clock mode's result buffer and FMA pipeline.
static void setup_clock(struct Gpu* g)
{

    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizeof(struct Result),
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    CHECK(vkCreateBuffer(g->device, &bci, NULL, &g->buffer));
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(g->device, g->buffer, &req);
    const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = memory_type(g->physical, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    CHECK(vkAllocateMemory(g->device, &mai, NULL, &g->memory));
    CHECK(vkBindBufferMemory(g->device, g->buffer, g->memory, 0));
    CHECK(vkMapMemory(g->device, g->memory, 0, sizeof(struct Result), 0, (void**)&g->mapped));

    const VkDescriptorSetLayoutBinding binding = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    const VkDescriptorSetLayoutCreateInfo sli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &binding };
    CHECK(vkCreateDescriptorSetLayout(g->device, &sli, NULL, &g->setLayout));
    const VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 2 * sizeof(uint32_t) };
    const VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &g->setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
    CHECK(vkCreatePipelineLayout(g->device, &pli, NULL, &g->layout));
    const VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof clock_spv, .pCode = clock_spv };
    VkShaderModule module; CHECK(vkCreateShaderModule(g->device, &smi, NULL, &module));
    const VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = module, .pName = "main" }, .layout = g->layout };
    CHECK(vkCreateComputePipelines(g->device, VK_NULL_HANDLE, 1, &cpi, NULL, &g->pipeline));
    vkDestroyShaderModule(g->device, module, NULL);

    const VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    const VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size };
    CHECK(vkCreateDescriptorPool(g->device, &dpi, NULL, &g->pool));
    const VkDescriptorSetAllocateInfo dsa = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g->pool, .descriptorSetCount = 1, .pSetLayouts = &g->setLayout };
    CHECK(vkAllocateDescriptorSets(g->device, &dsa, &g->set));
    const VkDescriptorBufferInfo dbi = { g->buffer, 0, VK_WHOLE_SIZE };
    const VkWriteDescriptorSet write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->set,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi };
    vkUpdateDescriptorSets(g->device, 1, &write, 0, NULL);
}

static void push(struct Gpu* g, uint32_t iterations, uint32_t record)
{
    const uint32_t constants[2] = { iterations, record };
    vkCmdPushConstants(g->commands, g->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof constants, constants);
}

// One timed run. With warm-up iterations, the whole GPU first runs the same loop; the start
// timestamp is taken at the compute stage, so it is written once that warm-up has finished.
static struct Sample run(struct Gpu* g, uint32_t iterations, uint32_t warmIterations)
{
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CHECK(vkResetCommandBuffer(g->commands, 0));
    CHECK(vkBeginCommandBuffer(g->commands, &begin));
    vkCmdResetQueryPool(g->commands, g->queries, 0, 2);
    vkCmdBindPipeline(g->commands, VK_PIPELINE_BIND_POINT_COMPUTE, g->pipeline);
    vkCmdBindDescriptorSets(g->commands, VK_PIPELINE_BIND_POINT_COMPUTE, g->layout, 0, 1, &g->set, 0, NULL);
    if (warmIterations) {
        push(g, warmIterations, 0);
        vkCmdDispatch(g->commands, WarmGroups, 1, 1);
        const VkMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT };
        vkCmdPipelineBarrier(g->commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &barrier, 0, NULL, 0, NULL);
        vkCmdWriteTimestamp(g->commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, g->queries, 0);
    } else {
        vkCmdWriteTimestamp(g->commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g->queries, 0);
    }
    push(g, iterations, 1);
    vkCmdDispatch(g->commands, 1, 1, 1);
    vkCmdWriteTimestamp(g->commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g->queries, 1);
    CHECK(vkEndCommandBuffer(g->commands));
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g->commands };
    CHECK(vkResetFences(g->device, 1, &g->fence));
    CHECK(vkQueueSubmit(g->queue, 1, &submit, g->fence));
    CHECK(vkWaitForFences(g->device, 1, &g->fence, VK_TRUE, 10ull * 1000 * 1000 * 1000));
    uint64_t stamps[2];
    CHECK(vkGetQueryPoolResults(g->device, g->queries, 0, 2, sizeof stamps, stamps, sizeof stamps[0],
                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    const struct Result* r = g->mapped;
    const uint64_t start = (uint64_t)r->start[1] << 32 | r->start[0];
    const uint64_t end = (uint64_t)r->end[1] << 32 | r->end[0];
    struct Sample s = { iterations, end - start, (double)((stamps[1] - stamps[0]) & g->timestampMask) * g->periodNs };
    return s;
}

static double cpu_ns(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

// One GPU timestamp on its own submit, and the CPU time halfway between submit and fence.
static void timestamp_pair(struct Gpu* g, double* gpuNs, double* cpuNs, double* spanNs)
{
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CHECK(vkResetCommandBuffer(g->commands, 0));
    CHECK(vkBeginCommandBuffer(g->commands, &begin));
    vkCmdResetQueryPool(g->commands, g->queries, 0, 2);
    vkCmdWriteTimestamp(g->commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g->queries, 0);
    CHECK(vkEndCommandBuffer(g->commands));
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g->commands };
    CHECK(vkResetFences(g->device, 1, &g->fence));
    const double before = cpu_ns();
    CHECK(vkQueueSubmit(g->queue, 1, &submit, g->fence));
    CHECK(vkWaitForFences(g->device, 1, &g->fence, VK_TRUE, 10ull * 1000 * 1000 * 1000));
    const double after = cpu_ns();
    uint64_t stamp = 0;
    CHECK(vkGetQueryPoolResults(g->device, g->queries, 0, 1, sizeof stamp, &stamp, sizeof stamp,
                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    *gpuNs = (double)(stamp & g->timestampMask) * g->periodNs;
    *cpuNs = 0.5 * (before + after);
    *spanNs = after - before;
}

// The MHz figure is only as good as the GPU timer: compare it with CLOCK_MONOTONIC over
// --timer-check-ms. The error bound is the two submit-to-fence spans over the interval.
static void timer_check(struct Gpu* g, unsigned ms)
{
    if (!ms) return;
    double g0, c0, s0, g1, c1, s1;
    timestamp_pair(g, &g0, &c0, &s0);
    sleep_ms(ms);
    timestamp_pair(g, &g1, &c1, &s1);
    const double gpu = g1 - g0, cpu = c1 - c0;
    const double ppm = cpu > 0.0 ? (gpu - cpu) / cpu * 1e6 : 0.0;
    const double boundPpm = cpu > 0.0 ? 0.5 * (s0 + s1) / cpu * 1e6 : 0.0;
    printf("GPU_CLOCK_TIMER gpu_ns=%.0f cpu_ns=%.0f gpu_vs_cpu_ppm=%.0f bound_ppm=%.0f timer=%s\n", gpu, cpu, ppm, boundPpm,
           fabs(ppm) <= boundPpm + 1000.0 ? "ok" : "MISMATCH");
}

// ---- --bandwidth mode ----

struct Bandwidth {
    VkBuffer buffer; VkDeviceMemory memory;
    VkDeviceSize half;              // bytes copied per run: source is [0, half), destination [half, 2*half)
    uint32_t elements, groups, mib;
    uint32_t typeIndex, heapIndex; VkMemoryPropertyFlags typeFlags; VkMemoryHeapFlags heapFlags; VkDeviceSize heapSize;
    int fallback;                   // no device-local type without HOST_VISIBLE: the first device-local one is used
    VkDescriptorSetLayout setLayout; VkPipelineLayout layout; VkPipeline pipeline;
    VkDescriptorPool pool; VkDescriptorSet set;
};

// A device-local memory type that is not host-visible (real VRAM, not the BAR window or system
// memory) on a heap big enough; else, for CPU drivers such as lavapipe that have no such type, the
// first device-local type, flagged as a fallback. -1 when neither exists.
static int bandwidth_memory_type(VkPhysicalDevice physical, uint32_t bits, VkDeviceSize size, int* fallback)
{
    VkPhysicalDeviceMemoryProperties m; vkGetPhysicalDeviceMemoryProperties(physical, &m);
    for (int pass = 0; pass < 2; ++pass)
        for (uint32_t i = 0; i < m.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags f = m.memoryTypes[i].propertyFlags;
            if (!(bits & (1u << i)) || !(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
            if (pass == 0 && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
            if (m.memoryHeaps[m.memoryTypes[i].heapIndex].size < 2 * size) continue;
            *fallback = pass;
            return (int)i;
        }
    return -1;
}

// Allocates the buffer, halving the size on VK_ERROR_OUT_OF_DEVICE_MEMORY (a game may hold most
// of VRAM) down to BandwidthMinMiB.
static void bandwidth_alloc(struct Gpu* g, struct Bandwidth* b, unsigned mib)
{
    VkPhysicalDeviceMemoryProperties m; vkGetPhysicalDeviceMemoryProperties(g->physical, &m);
    for (;; mib /= 2) {
        if (mib < BandwidthMinMiB) { fprintf(stderr, "GPU_BANDWIDTH_ERROR no device-local memory for %u MiB\n", BandwidthMinMiB); exit(2); }
        const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)mib << 20,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
        CHECK(vkCreateBuffer(g->device, &bci, NULL, &b->buffer));
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(g->device, b->buffer, &req);
        const int type = bandwidth_memory_type(g->physical, req.memoryTypeBits, req.size / 2, &b->fallback);
        if (type < 0) { fprintf(stderr, "GPU_BANDWIDTH_ERROR no device-local memory type\n"); exit(2); }
        const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
            .memoryTypeIndex = (uint32_t)type };
        const VkResult r = vkAllocateMemory(g->device, &mai, NULL, &b->memory);
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) {
            printf("GPU_BANDWIDTH_RETRY mib=%u result=%d (halving)\n", mib, (int)r);
            vkDestroyBuffer(g->device, b->buffer, NULL);
            continue;
        }
        CHECK(r);
        CHECK(vkBindBufferMemory(g->device, b->buffer, b->memory, 0));
        b->mib = mib; b->half = ((VkDeviceSize)mib << 20) / 2;
        b->typeIndex = (uint32_t)type; b->typeFlags = m.memoryTypes[type].propertyFlags;
        b->heapIndex = m.memoryTypes[type].heapIndex;
        b->heapFlags = m.memoryHeaps[b->heapIndex].flags; b->heapSize = m.memoryHeaps[b->heapIndex].size;
        return;
    }
}

static void bandwidth_setup(struct Gpu* g, struct Bandwidth* b, unsigned mib)
{
    bandwidth_alloc(g, b, mib);
    b->elements = (uint32_t)(b->half / CopyElementBytes);
    const uint32_t needed = (b->elements + CopyGroupSize - 1) / CopyGroupSize;
    b->groups = needed < MaxGroupsX ? needed : MaxGroupsX;

    const VkDescriptorSetLayoutBinding bindings[2] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } };
    const VkDescriptorSetLayoutCreateInfo sli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2, .pBindings = bindings };
    CHECK(vkCreateDescriptorSetLayout(g->device, &sli, NULL, &b->setLayout));
    const VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t) };
    const VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &b->setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
    CHECK(vkCreatePipelineLayout(g->device, &pli, NULL, &b->layout));
    const VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof bandwidth_spv, .pCode = bandwidth_spv };
    VkShaderModule module; CHECK(vkCreateShaderModule(g->device, &smi, NULL, &module));
    const VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = module, .pName = "main" }, .layout = b->layout };
    CHECK(vkCreateComputePipelines(g->device, VK_NULL_HANDLE, 1, &cpi, NULL, &b->pipeline));
    vkDestroyShaderModule(g->device, module, NULL);

    const VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
    const VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size };
    CHECK(vkCreateDescriptorPool(g->device, &dpi, NULL, &b->pool));
    const VkDescriptorSetAllocateInfo dsa = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = b->pool, .descriptorSetCount = 1, .pSetLayouts = &b->setLayout };
    CHECK(vkAllocateDescriptorSets(g->device, &dsa, &b->set));
    // half is a multiple of 512 KiB, so the destination offset meets any minStorageBufferOffsetAlignment.
    const VkDescriptorBufferInfo infos[2] = { { b->buffer, 0, b->half }, { b->buffer, b->half, b->half } };
    const VkWriteDescriptorSet writes[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->set, .dstBinding = 0, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->set, .dstBinding = 1, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[1] } };
    vkUpdateDescriptorSets(g->device, 2, writes, 0, NULL);
}

enum BandwidthKind { FillRun, ComputeCopy, TransferCopy };

// One submit: a timestamp, the copy, a timestamp. Returns the GPU ns between the two. The fence
// wait before the next submit keeps runs from overlapping.
static double bandwidth_run(struct Gpu* g, struct Bandwidth* b, enum BandwidthKind kind)
{
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CHECK(vkResetCommandBuffer(g->commands, 0));
    CHECK(vkBeginCommandBuffer(g->commands, &begin));
    vkCmdResetQueryPool(g->commands, g->queries, 0, 2);
    vkCmdWriteTimestamp(g->commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g->queries, 0);
    if (kind == FillRun) {
        vkCmdFillBuffer(g->commands, b->buffer, 0, VK_WHOLE_SIZE, 0x5a5a5a5au);   // first touch, and defined contents
    } else if (kind == TransferCopy) {
        const VkBufferCopy region = { 0, b->half, b->half };
        vkCmdCopyBuffer(g->commands, b->buffer, b->buffer, 1, &region);
    } else {
        vkCmdBindPipeline(g->commands, VK_PIPELINE_BIND_POINT_COMPUTE, b->pipeline);
        vkCmdBindDescriptorSets(g->commands, VK_PIPELINE_BIND_POINT_COMPUTE, b->layout, 0, 1, &b->set, 0, NULL);
        vkCmdPushConstants(g->commands, b->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof b->elements, &b->elements);
        vkCmdDispatch(g->commands, b->groups, 1, 1);
    }
    vkCmdWriteTimestamp(g->commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g->queries, 1);
    CHECK(vkEndCommandBuffer(g->commands));
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g->commands };
    CHECK(vkResetFences(g->device, 1, &g->fence));
    CHECK(vkQueueSubmit(g->queue, 1, &submit, g->fence));
    CHECK(vkWaitForFences(g->device, 1, &g->fence, VK_TRUE, 10ull * 1000 * 1000 * 1000));
    uint64_t stamps[2];
    CHECK(vkGetQueryPoolResults(g->device, g->queries, 0, 2, sizeof stamps, stamps, sizeof stamps[0],
                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    return (double)((stamps[1] - stamps[0]) & g->timestampMask) * g->periodNs;
}

static double max_of(const double* v, unsigned n)
{
    double m = 0.0;
    for (unsigned i = 0; i < n; ++i) if (v[i] > m) m = v[i];
    return m;
}

static double median_copy(const double* v, unsigned n)
{
    double* t = calloc(n ? n : 1, sizeof *t);
    memcpy(t, v, n * sizeof *t);
    const double m = median(t, n);
    free(t);
    return m;
}

static void json_array(const char* name, const double* v, unsigned n)
{
    printf(",\"%s\":[", name);
    for (unsigned i = 0; i < n; ++i) printf("%s%.2f", i ? "," : "", v[i]);
    printf("]");
}

// Bytes moved per run are read + write (2 x half); bytes / ns is GB/s with GB = 1e9.
static int bandwidth_main(struct Gpu* g, const struct Options* o)
{
    setup_device(g, o->device, 0);
    printf("GPU_BANDWIDTH_PROBE device=\"%s\" vendor=0x%04x driver=0x%08x timestamp_period_ns=%.3f\n",
           g->name, g->vendor, g->driverVersion, g->periodNs);
    timer_check(g, o->timerCheckMs);
    struct Bandwidth b; memset(&b, 0, sizeof b);
    bandwidth_setup(g, &b, o->bandwidthMiB);
    const int hostVisible = !!(b.typeFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    printf("GPU_BANDWIDTH_MEMORY type=%u flags=0x%x device_local=%d host_visible=%d heap=%u heap_mib=%llu "
           "heap_flags=0x%x heap_device_local=%d fallback=%s\n",
           b.typeIndex, (unsigned)b.typeFlags, !!(b.typeFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), hostVisible,
           b.heapIndex, (unsigned long long)(b.heapSize >> 20), (unsigned)b.heapFlags,
           !!(b.heapFlags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT), b.fallback ? "yes(no non-host-visible device-local type)" : "no");

    // Warm-up: fill once, then at least BandwidthWarmRuns of each copy and, with --warm-ms,
    // back-to-back copies for that long so an idle memory clock can ramp first.
    bandwidth_run(g, &b, FillRun);
    unsigned warmRuns = 0;
    const double warmStart = cpu_ns();
    while (warmRuns < BandwidthWarmRuns || (cpu_ns() - warmStart) < o->warmMs * 1e6) {
        bandwidth_run(g, &b, ComputeCopy);
        bandwidth_run(g, &b, TransferCopy);
        ++warmRuns;
    }
    const double bytes = 2.0 * (double)b.half;
    printf("GPU_BANDWIDTH_PLAN buffer_mib=%u copy_mib=%llu bytes_per_run=%.0f groups=%u warm_runs=%u samples=%u interval_ms=%u\n",
           b.mib, (unsigned long long)(b.half >> 20), bytes, b.groups, warmRuns, o->samples, o->intervalMs);

    static double compute[MaxSamples], transfer[MaxSamples];
    double longestMs = 0.0;
    for (unsigned i = 0; i < o->samples; ++i) {
        const double cns = bandwidth_run(g, &b, ComputeCopy);
        const double tns = bandwidth_run(g, &b, TransferCopy);
        compute[i] = cns > 0.0 ? bytes / cns : 0.0;
        transfer[i] = tns > 0.0 ? bytes / tns : 0.0;
        if (cns / 1e6 > longestMs) longestMs = cns / 1e6;
        if (tns / 1e6 > longestMs) longestMs = tns / 1e6;
        printf("GPU_BANDWIDTH_SAMPLE i=%u compute_ns=%.0f copy_ns=%.0f compute_gbps=%.2f copy_gbps=%.2f\n",
               i, cns, tns, compute[i], transfer[i]);
        fflush(stdout);
        if (i + 1 < o->samples) sleep_ms(o->intervalMs);
    }
    const double cP50 = median_copy(compute, o->samples), tP50 = median_copy(transfer, o->samples);
    const double cMax = max_of(compute, o->samples), tMax = max_of(transfer, o->samples);
    const int withinLimit = longestMs < SampleLimitMs;
    printf("GPU_BANDWIDTH_SUMMARY compute_gbps_p50=%.2f compute_gbps_max=%.2f copy_gbps_p50=%.2f copy_gbps_max=%.2f "
           "longest_run_ms=%.3f within_%.0fms=%s\n", cP50, cMax, tP50, tMax, longestMs, SampleLimitMs, withinLimit ? "yes" : "NO");

    // One machine-readable line with everything above.
    printf("GPU_BANDWIDTH_JSON {\"device\":\"");
    for (const char* c = g->name; *c; ++c) { if (*c == '"' || *c == '\\') putchar('\\'); putchar(*c); }
    printf("\",\"vendor\":%u,\"driver\":%u,\"buffer_mib\":%u,\"bytes_per_run\":%.0f,"
           "\"memory\":{\"type\":%u,\"flags\":%u,\"host_visible\":%s,\"heap\":%u,\"heap_mib\":%llu,\"heap_flags\":%u,\"fallback\":%s},"
           "\"samples\":%u,\"interval_ms\":%u,\"warm_runs\":%u,"
           "\"compute_gbps_p50\":%.2f,\"compute_gbps_max\":%.2f,\"copy_gbps_p50\":%.2f,\"copy_gbps_max\":%.2f,"
           "\"longest_run_ms\":%.3f,\"within_limit\":%s",
           g->vendor, g->driverVersion, b.mib, bytes,
           b.typeIndex, (unsigned)b.typeFlags, hostVisible ? "true" : "false", b.heapIndex,
           (unsigned long long)(b.heapSize >> 20), (unsigned)b.heapFlags, b.fallback ? "true" : "false",
           o->samples, o->intervalMs, warmRuns, cP50, cMax, tP50, tMax, longestMs, withinLimit ? "true" : "false");
    json_array("compute_gbps", compute, o->samples);
    json_array("copy_gbps", transfer, o->samples);
    printf("}\n");
    return 0;
}

int main(int argc, char** argv)
{
    const struct Options o = parse(argc, argv);
    struct Gpu g; memset(&g, 0, sizeof g);
    if (o.bandwidthMiB) return bandwidth_main(&g, &o);
    setup_device(&g, o.device, 1);
    setup_clock(&g);
    printf("GPU_CLOCK_PROBE device=\"%s\" vendor=0x%04x driver=0x%08x timestamp_period_ns=%.3f\n",
           g.name, g.vendor, g.driverVersion, g.periodNs);
    timer_check(&g, o.timerCheckMs);

    // Calibrate the loop to about --target-ms on the doubled run.
    uint32_t n = 4096;
    for (int pass = 0; pass < 12; ++pass) {
        const struct Sample s = run(&g, n, 0);
        const double ms = s.ns / 1e6;
        if (ms >= o.targetMs / 4.0) {
            const double scale = (o.targetMs / 2.0) / (ms > 0.0 ? ms : 1e-6);
            const double next = (double)n * (scale < 1.0 ? 1.0 : scale);
            n = next > 1e9 ? 1000000000u : (uint32_t)next;
            break;
        }
        n = n > 250000000u ? 1000000000u : n * 8u;
    }
    // Warm-up: the same loop over WarmGroups workgroups for about --warm-ms.
    uint32_t warm = 0;
    if (o.warmMs > 0.0) {
        const struct Sample s = run(&g, n, n / 64u ? n / 64u : 1u);
        const double perIteration = s.ns > 0 ? s.ns / ((double)n + (double)(n / 64u) * WarmGroups) : 1.0;
        const double want = o.warmMs * 1e6 / (perIteration * WarmGroups);
        warm = want < 1.0 ? 1u : want > 1e9 ? 1000000000u : (uint32_t)want;
    }
    printf("GPU_CLOCK_PLAN iterations=%u,%u warm_iterations=%u warm_groups=%u samples=%u interval_ms=%u\n",
           n, 2 * n, warm, warm ? WarmGroups : 0, o.samples, o.intervalMs);

    static struct Sample one[MaxSamples], two[MaxSamples];
    for (unsigned i = 0; i < o.samples; ++i) {
        one[i] = run(&g, n, warm);
        two[i] = run(&g, 2 * n, warm);
        printf("GPU_CLOCK_SAMPLE i=%u cycles=%llu,%llu ns=%.0f,%.0f mhz=%.1f,%.1f cycles_per_iteration=%.3f,%.3f\n", i,
               (unsigned long long)one[i].cycles, (unsigned long long)two[i].cycles, one[i].ns, two[i].ns,
               clock_mhz(one[i].cycles, one[i].ns), clock_mhz(two[i].cycles, two[i].ns),
               (double)one[i].cycles / n, (double)two[i].cycles / (2.0 * n));
        fflush(stdout);
        if (i + 1 < o.samples) sleep_ms(o.intervalMs);
    }
    struct ClockSummary sum = clock_summarise(one, two, o.samples);
    printf("GPU_CLOCK_SUMMARY ratio_mhz_p50=%.1f ratio_mhz_max=%.1f diff_mhz_p50=%.1f clean=%u/%u "
           "cycles_per_iteration_best=%.3f agreement_pct=%.2f self_check=%s\n",
           sum.ratioP50, sum.ratioMax, sum.diffP50, sum.clean, sum.pairs, sum.bestCyclesPerIteration,
           sum.agreementPct, sum.selfCheckOk ? "ok" : "FAIL");
    return sum.selfCheckOk ? 0 : 4;
}

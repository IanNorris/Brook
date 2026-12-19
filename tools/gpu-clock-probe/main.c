// brook-gpu-clock-probe: measures the GPU's shader (SM) clock from the GPU itself.
//
// One workgroup reads the SM cycle counter (VK_KHR_shader_clock) before and after a dependent FMA
// loop, and GPU timestamps bracket the dispatch. Cycles over nanoseconds is the SM clock. Pairs of
// runs at N and 2N iterations give a second estimate from the differences, which cancels the fixed
// launch and timestamp overhead; the two must agree (the self-check). A sample whose cycles per
// iteration is well above the best seen was disturbed (preempted or migrated) and is not "clean".
// Each sample is a few milliseconds of one workgroup, spaced --interval-ms apart, so it can run
// beside a game. --warm-ms first fills the GPU with the same loop so an idle GPU leaves its idle
// clock before the measurement. See README.md.
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#include "clock_spv.h"
#include "stats.h"

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "GPU_CLOCK_ERROR %s = %d\n", #call, (int)r_); exit(2); } } while (0)

enum { NvidiaVendor = 0x10de, MaxSamples = 4096, WarmGroups = 4096 };

struct Options { int device; unsigned samples, intervalMs, timerCheckMs; double targetMs, warmMs; };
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
                    "                             [--warm-ms MS] [--timer-check-ms MS] [--device INDEX]\n");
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

static void setup(struct Gpu* g, int wanted)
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

    if (!has_extension(g->physical, VK_KHR_SHADER_CLOCK_EXTENSION_NAME)) {
        fprintf(stderr, "GPU_CLOCK_ERROR %s lacks VK_KHR_shader_clock\n", g->name); exit(3); }
    VkPhysicalDeviceShaderClockFeaturesKHR clockFeatures = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CLOCK_FEATURES_KHR };
    VkPhysicalDeviceFeatures2 features = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &clockFeatures };
    vkGetPhysicalDeviceFeatures2(g->physical, &features);
    printf("GPU_CLOCK_FEATURES subgroup_clock=%u device_clock=%u\n",
           clockFeatures.shaderSubgroupClock, clockFeatures.shaderDeviceClock);
    if (!clockFeatures.shaderSubgroupClock) { fprintf(stderr, "GPU_CLOCK_ERROR no shaderSubgroupClock\n"); exit(3); }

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
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &enable,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .enabledExtensionCount = 1, .ppEnabledExtensionNames = extensions };
    CHECK(vkCreateDevice(g->physical, &dci, NULL, &g->device));
    vkGetDeviceQueue(g->device, g->family, 0, &g->queue);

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

int main(int argc, char** argv)
{
    const struct Options o = parse(argc, argv);
    struct Gpu g; memset(&g, 0, sizeof g);
    setup(&g, o.device);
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

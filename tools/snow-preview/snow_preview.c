/* Offline Snow preview (host only, not shipped).
 *
 * Runs the real Snow controller (desktop_snow.h, glass_snow.h) on a
 * simulated clock over a synthetic 3840x2160 desktop, and draws its plan with
 * the real snow pipelines and recording code (quad_pass.c + snow_gpu.inc,
 * snow_draw.vert/.frag) on Mesa lavapipe. Scene layers (wallpaper, windows,
 * taskbar, dock) are premultiplied images drawn by a small preview-only
 * pipeline in the same render pass, interleaved with the snow batches by
 * scene layer exactly as quad_pass.c interleaves them.
 *
 * Writes PPM images (run-snow-preview.sh converts them to PNG) and
 * timing.json. CPU timings are host figures (a rough budget proxy); llvmpipe
 * milliseconds are CPU rasterisation, not GPU cost.
 *
 * Usage: snow-preview --wallpaper FILE.rgb --out DIR [--params FILE]
 *        [--set key=value]... [--seed N] [--only name,name] [--no-timing]
 */
#define _GNU_SOURCE /* syscall() in brook_outputs.h, as desktop_snow_test.c */
#include "quad_pass.c"
#include "desktop_snow.h"
#include "glass_snow_tune.h"
#include "preview_layer_spv.h"
#include <errno.h>
#include <sys/stat.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "SNOW_PREVIEW_FAIL line=%d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define VK(x) CHECK((x) == VK_SUCCESS)

enum { W = 3840, H = 2160, MAX_WINDOWS = 8, MAX_SHELL = 2, MAX_SAMPLES = 40000 };
static const double S = 1.0; /* glass_snow_scale(2160) */

/* ------------------------------------------------------------------ */
/* Options                                                             */

static struct {
    const char *wallpaper, *out, *only;
    uint32_t seed;
    int timing;
    struct GlassSnowTune tune;
} opt = { .seed = 0x325ca3u, .timing = 1 };

static int wanted(const char *name)
{
    if (!opt.only || !*opt.only) return 1;
    const char *p = opt.only;
    while (*p) {
        const char *end = strchr(p, ',');
        const size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n && !strncmp(name, p, n)) return 1;
        if (!end) break;
        p = end + 1;
    }
    return 0;
}

static struct DesktopSnowStyle style_from_tune(const struct GlassSnowTune *tune)
{
    const float *t = tune->v; /* same mapping as desktop_renderer.c snow_tune_poll() */
    return (struct DesktopSnowStyle){t[GLASS_SNOW_TUNE_SPEED], t[GLASS_SNOW_TUNE_WIND], t[GLASS_SNOW_TUNE_SWAY],
        t[GLASS_SNOW_TUNE_DENSITY], t[GLASS_SNOW_TUNE_SIZE], t[GLASS_SNOW_TUNE_NEAR], t[GLASS_SNOW_TUNE_FRONT],
        t[GLASS_SNOW_TUNE_SETTLE_RATE], t[GLASS_SNOW_TUNE_MAX_HEIGHT], t[GLASS_SNOW_TUNE_MELT],
        t[GLASS_SNOW_TUNE_SPARKLE], t[GLASS_SNOW_TUNE_GRIP], t[GLASS_SNOW_TUNE_BURST], t[GLASS_SNOW_TUNE_GRAVITY]};
}

/* ------------------------------------------------------------------ */
/* Vulkan                                                              */

struct Tex { VkImage image; VkDeviceMemory memory; VkImageView view; VkDescriptorSet set; unsigned w, h; };

static struct {
    VkInstance instance;
    BrookVkQuadPass p;
    VkPhysicalDeviceProperties props;
    VkPipeline pipeline; VkPipelineLayout layout; VkDescriptorSetLayout setLayout; VkDescriptorPool pool; VkSampler sampler;
    VkImage target; VkDeviceMemory targetMemory; VkImageView targetView; VkFramebuffer framebuffer;
    VkBuffer readback; VkDeviceMemory readbackMemory; uint8_t *pixels;
    struct Tex wallpaper;
} g;

static uint8_t *g_wallpaper, *g_blurred; /* RGB, W x H */

static uint64_t wall_ns(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void submit_wait(void)
{
    VK(vkEndCommandBuffer(g.p.command));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g.p.command};
    VK(vkQueueSubmit(g.p.queue, 1, &submit, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(g.p.queue));
    VK(vkResetCommandBuffer(g.p.command, 0));
}

static void begin_commands(void)
{
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(g.p.command, &begin));
}

static VkShaderModule shader(const uint32_t *code, size_t bytes)
{
    const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .pCode = code, .codeSize = bytes};
    VkShaderModule m; VK(vkCreateShaderModule(g.p.device, &info, NULL, &m));
    return m;
}

static void vulkan_init(void)
{
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1,
        .pApplicationName = "brook-snow-preview"};
    const VkInstanceCreateInfo instanceInfo = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VK(vkCreateInstance(&instanceInfo, NULL, &g.instance));
    VkPhysicalDevice devices[8]; uint32_t count = 8;
    VK(vkEnumeratePhysicalDevices(g.instance, &count, devices));
    CHECK(count >= 1);
    unsigned pick = count;
    for (unsigned i = 0; i < count; ++i) {
        vkGetPhysicalDeviceProperties(devices[i], &g.props);
        if (g.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) { pick = i; break; }
    }
    CHECK(pick < count); /* lavapipe only: set VK_DRIVER_FILES to lvp_icd */
    BrookVkQuadPass *p = &g.p;
    p->physical = devices[pick]; p->outputPin = -1;
    VkQueueFamilyProperties queues[16]; count = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(p->physical, &count, queues);
    while (p->family < count && !(queues[p->family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++p->family;
    CHECK(p->family < count);
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = p->family, .queueCount = 1, .pQueuePriorities = &priority};
    const VkDeviceCreateInfo device = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue};
    VK(vkCreateDevice(p->physical, &device, NULL, &p->device));
    vkGetDeviceQueue(p->device, p->family, 0, &p->queue);

    const VkAttachmentDescription attachment = {.format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    const VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &color};
    const VkSubpassDependency after = {.srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    const VkRenderPassCreateInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass,
        .dependencyCount = 1, .pDependencies = &after};
    VK(vkCreateRenderPass(p->device, &pass, NULL, &p->renderPass));
    CHECK(brook_vk_quad_pass_enable_snow(p)); /* the real snow pipelines, against this render pass */

    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = p->family,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VK(vkCreateCommandPool(p->device, &pool, NULL, &p->commandPool));
    const VkCommandBufferAllocateInfo command = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = p->commandPool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK(vkAllocateCommandBuffers(p->device, &command, &p->command));

    /* Target and readback. */
    const VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VK(vkCreateImage(p->device, &image, NULL, &g.target));
    VkMemoryRequirements needs;
    vkGetImageMemoryRequirements(p->device, g.target, &needs);
    CHECK(snow_gpu_memory(p, &needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g.targetMemory));
    VK(vkBindImageMemory(p->device, g.target, g.targetMemory, 0));
    const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g.target,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VK(vkCreateImageView(p->device, &view, NULL, &g.targetView));
    const VkFramebufferCreateInfo fb = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = p->renderPass,
        .attachmentCount = 1, .pAttachments = &g.targetView, .width = W, .height = H, .layers = 1};
    VK(vkCreateFramebuffer(p->device, &fb, NULL, &g.framebuffer));
    const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)W * H * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VK(vkCreateBuffer(p->device, &buffer, NULL, &g.readback));
    vkGetBufferMemoryRequirements(p->device, g.readback, &needs);
    CHECK(snow_gpu_memory(p, &needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &g.readbackMemory));
    VK(vkBindBufferMemory(p->device, g.readback, g.readbackMemory, 0));
    void *mapped; VK(vkMapMemory(p->device, g.readbackMemory, 0, VK_WHOLE_SIZE, 0, &mapped));
    g.pixels = mapped;

    /* Preview layer pipeline. */
    const VkSamplerCreateInfo sampler = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VK(vkCreateSampler(p->device, &sampler, NULL, &g.sampler));
    const VkDescriptorSetLayoutBinding binding = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    const VkDescriptorSetLayoutCreateInfo setLayout = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &binding};
    VK(vkCreateDescriptorSetLayout(p->device, &setLayout, NULL, &g.setLayout));
    const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64};
    const VkDescriptorPoolCreateInfo dpool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = 64, .poolSizeCount = 1, .pPoolSizes = &size};
    VK(vkCreateDescriptorPool(p->device, &dpool, NULL, &g.pool));
    const VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 24};
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &g.setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    VK(vkCreatePipelineLayout(p->device, &layout, NULL, &g.layout));
    const VkShaderModule v = shader(previewLayerVertex, sizeof(previewLayerVertex));
    const VkShaderModule f = shader(previewLayerFragment, sizeof(previewLayerFragment));
    const VkPipelineShaderStageCreateInfo stages[] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = v, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = f, .pName = "main"}};
    const VkPipelineVertexInputStateCreateInfo vertexInput = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    const VkPipelineViewportStateCreateInfo viewport = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo samples = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    /* Premultiplied over, the same equation the quad pass applies to
     * premultiplied layers and the snow pipelines use. */
    const VkPipelineColorBlendAttachmentState blendAttachment = {.blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 15};
    const VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &blendAttachment};
    const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = states};
    const VkGraphicsPipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vertexInput, .pInputAssemblyState = &assembly,
        .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &samples, .pColorBlendState = &blend,
        .pDynamicState = &dynamic, .layout = g.layout, .renderPass = p->renderPass};
    VK(vkCreateGraphicsPipelines(p->device, VK_NULL_HANDLE, 1, &pipeline, NULL, &g.pipeline));
    vkDestroyShaderModule(p->device, v, NULL);
    vkDestroyShaderModule(p->device, f, NULL);
}

static void tex_destroy(struct Tex *t)
{
    if (!t->image) return;
    VK(vkDeviceWaitIdle(g.p.device));
    vkFreeDescriptorSets(g.p.device, g.pool, 1, &t->set);
    vkDestroyImageView(g.p.device, t->view, NULL);
    vkDestroyImage(g.p.device, t->image, NULL);
    vkFreeMemory(g.p.device, t->memory, NULL);
    *t = (struct Tex){0};
}

/* Upload premultiplied RGBA8 pixels (w x h) into t, recreating it if needed. */
static void tex_upload(struct Tex *t, const uint8_t *rgba, unsigned w, unsigned h)
{
    VkDevice d = g.p.device;
    if (t->image && (t->w != w || t->h != h)) tex_destroy(t);
    if (!t->image) {
        const VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VK(vkCreateImage(d, &image, NULL, &t->image));
        VkMemoryRequirements needs; vkGetImageMemoryRequirements(d, t->image, &needs);
        CHECK(snow_gpu_memory(&g.p, &needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &t->memory));
        VK(vkBindImageMemory(d, t->image, t->memory, 0));
        const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK(vkCreateImageView(d, &view, NULL, &t->view));
        const VkDescriptorSetAllocateInfo set = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = g.pool, .descriptorSetCount = 1, .pSetLayouts = &g.setLayout};
        VK(vkAllocateDescriptorSets(d, &set, &t->set));
        const VkDescriptorImageInfo info = {g.sampler, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = t->set, .dstBinding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1, .pImageInfo = &info};
        vkUpdateDescriptorSets(d, 1, &write, 0, NULL);
        t->w = w; t->h = h;
    }
    const VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
    const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VkBuffer staging; VkDeviceMemory memory; VkMemoryRequirements needs; void *mapped;
    VK(vkCreateBuffer(d, &info, NULL, &staging));
    vkGetBufferMemoryRequirements(d, staging, &needs);
    CHECK(snow_gpu_memory(&g.p, &needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &memory));
    VK(vkBindBufferMemory(d, staging, memory, 0));
    VK(vkMapMemory(d, memory, 0, bytes, 0, &mapped));
    memcpy(mapped, rgba, bytes);
    begin_commands();
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(g.p.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
    const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyBufferToImage(g.p.command, staging, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(g.p.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
    submit_wait();
    vkUnmapMemory(d, memory);
    vkDestroyBuffer(d, staging, NULL);
    vkFreeMemory(d, memory, NULL);
}

/* ------------------------------------------------------------------ */
/* Synthetic scene (CPU raster, premultiplied RGBA8)                   */

enum Style { STYLE_STEAM, STYLE_LIGHT, STYLE_GLASS, STYLE_TASKBAR, STYLE_DOCK };

struct Win {
    int style;
    int32_t x, y; uint32_t w, h; unsigned radius;
    uint32_t id;
    /* layer image */
    struct Tex tex; int32_t bx, by, bw, bh; int built; int32_t pad;
};

struct World {
    struct Win win[MAX_WINDOWS]; unsigned count;   /* bottom to top */
    struct Win shell[MAX_SHELL]; unsigned shells;  /* taskbar, dock */
};

struct Canvas { int w, h; float *rgb; };

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static float sd_round(float px, float py, float x, float y, float w, float h, float r)
{
    const float qx = fabsf(px - (x + w / 2)) - (w / 2 - r), qy = fabsf(py - (y + h / 2)) - (h / 2 - r);
    const float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    return sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0) - r;
}

static void hex_rgb(uint32_t hex, float out[3])
{
    out[0] = ((hex >> 16) & 255) / 255.f; out[1] = ((hex >> 8) & 255) / 255.f; out[2] = (hex & 255) / 255.f;
}

static void fill(struct Canvas *c, float x, float y, float w, float h, float r, uint32_t hex, float a)
{
    float rgb[3]; hex_rgb(hex, rgb);
    const int x0 = (int)fmaxf(0, floorf(x - 1)), y0 = (int)fmaxf(0, floorf(y - 1));
    const int x1 = (int)fminf(c->w, ceilf(x + w + 1)), y1 = (int)fminf(c->h, ceilf(y + h + 1));
    for (int j = y0; j < y1; ++j) for (int i = x0; i < x1; ++i) {
        const float cov = clampf(0.5f - sd_round(i + 0.5f, j + 0.5f, x, y, w, h, r), 0, 1) * a;
        if (cov <= 0) continue;
        float *d = c->rgb + 3 * ((size_t)j * c->w + i);
        for (int k = 0; k < 3; ++k) d[k] += (rgb[k] - d[k]) * cov;
    }
}

static void text(struct Canvas *c, float x, float y, float w, float size, uint32_t hex, float a)
{
    fill(c, x, y, w, size, size / 2, hex, a);
}

static uint32_t rnd(uint32_t *s) { *s = glass_snow_hash(*s + 0x9e3779b9u); return *s; }

static void paint_steam(struct Canvas *c)
{
    const int w = c->w, h = c->h;
    fill(c, 0, 0, w, h, 0, 0x1b2838, 1);
    fill(c, 0, 0, w, 72, 0, 0x171a21, 1);                    /* client title area */
    for (int i = 0; i < 3; ++i) fill(c, w - 60 - i * 64, 26, 22, 22, 3, 0x8f98a0, 0.55f); /* caption buttons */
    text(c, 28, 28, 120, 16, 0x8f98a0, 0.8f);
    fill(c, 0, 72, w, 84, 0, 0x171d25, 1);                   /* store tabs */
    static const int tabs[] = {150, 170, 190, 130};
    float tx = 40;
    for (int i = 0; i < 4; ++i) { text(c, tx, 104, tabs[i], 22, i == 1 ? 0x66c0f4 : 0xc7d5e0, 0.9f); tx += tabs[i] + 56; }
    fill(c, 0, 156, 380, h - 156, 0, 0x1e2a38, 1);           /* library sidebar */
    uint32_t seed = 11;
    for (int i = 0; i < 18 && 190 + i * 46 < h - 40; ++i) {
        fill(c, 28, 188 + i * 46, 26, 26, 4, 0x2a475e + (rnd(&seed) & 0x0f0f1f), 1);
        text(c, 70, 194 + i * 46, 120 + (rnd(&seed) % 160), 14, 0xb8c6d4, 0.8f);
    }
    /* Hero banner. */
    const float hx = 420, hy = 196, hw = w - 460, hh = 380;
    for (int j = (int)hy; j < hy + hh && j < h; ++j) for (int i = (int)hx; i < hx + hw && i < w; ++i) {
        const float u = (i - hx) / hw, v = (j - hy) / hh;
        float *d = c->rgb + 3 * ((size_t)j * w + i);
        d[0] = 0.09f + 0.10f * u * (1 - v); d[1] = 0.16f + 0.12f * (1 - v); d[2] = 0.25f + 0.18f * u + 0.06f * (1 - v);
    }
    text(c, hx + 48, hy + hh - 130, 520, 40, 0xffffff, 0.95f);
    text(c, hx + 48, hy + hh - 70, 320, 18, 0xc7d5e0, 0.85f);
    fill(c, hx + hw - 300, hy + hh - 92, 240, 56, 4, 0x5c7e10, 1);
    /* Game tiles. */
    const int cols = 5; const float gap = 24, tw = (w - 460 - gap * (cols - 1)) / cols, th = tw * 0.47f;
    for (int r = 0; r < 3; ++r) for (int k = 0; k < cols; ++k) {
        const float x = 420 + k * (tw + gap), y = hy + hh + 40 + r * (th + gap);
        if (y + th > h - 20) continue;
        const uint32_t base = 0x203040 + ((rnd(&seed) & 0x3f) << 16) + ((rnd(&seed) & 0x3f) << 8) + (rnd(&seed) & 0x5f);
        fill(c, x, y, tw, th, 3, base, 1);
        fill(c, x, y + th * 0.65f, tw, th * 0.35f, 0, 0x0e141b, 0.55f);
        text(c, x + 16, y + th * 0.75f, tw * 0.5f, 12, 0xffffff, 0.8f);
    }
}

static void paint_light(struct Canvas *c)
{
    const int w = c->w, h = c->h;
    fill(c, 0, 0, w, h, 0, 0xffffff, 1);
    fill(c, 0, 0, w, 96, 0, 0xf4f6f9, 1);                    /* white title bar */
    fill(c, 30, 34, 28, 28, 5, 0x9aa7b4, 0.9f);
    text(c, 76, 39, 110, 18, 0x3a4655, 0.9f);
    for (int i = 0; i < 3; ++i) fill(c, w - 62 - i * 116, 46, 26, 3, 1, 0x5b6775, 0.9f);
    fill(c, 0, 95, w, 2, 0, 0xe1e6ec, 1);
    fill(c, 0, 97, w, 110, 0, 0xffffff, 1);                  /* toolbar */
    fill(c, 330, 120, w - 470, 64, 12, 0xeef2f6, 1);
    text(c, 380, 144, 260, 16, 0x3a4655, 0.85f);
    fill(c, 0, 207, w, 2, 0, 0xe6ebf0, 1);
    fill(c, 0, 209, 400, h - 209, 0, 0xf3f6f9, 1);           /* sidebar */
    uint32_t seed = 5;
    text(c, 40, 250, 110, 14, 0x6b7785, 0.9f);
    for (int i = 0; i < 6; ++i) {
        if (i == 0) fill(c, 20, 284, 360, 70, 10, 0xdde7f3, 1);
        fill(c, 44, 306 + i * 88, 26, 26, 5, 0x7c8b9b, 0.8f);
        text(c, 92, 312 + i * 88, 120 + rnd(&seed) % 70, 16, 0x2b3440, 0.85f);
    }
    text(c, 450, 250, 90, 14, 0x6b7785, 0.9f);
    for (int i = 0; i < 9 && 300 + i * 86 < h - 40; ++i) {
        const float y = 290 + i * 86;
        if (i == 3) fill(c, 400, y - 6, w - 400, 86, 0, 0xe6eef7, 1);
        fill(c, 450, y + 24, 30, 26, 4, 0xe2a85a, 0.9f);
        text(c, 506, y + 30, 160 + rnd(&seed) % 120, 16, 0x2b3440, 0.85f);
        text(c, w - 640, y + 30, 90, 14, 0x6b7785, 0.8f);
        text(c, w - 360, y + 30, 230, 14, 0x6b7785, 0.8f);
        fill(c, 420, y + 80, w - 440, 1, 0, 0xedf1f5, 1);
    }
}

static void paint_glass(struct Canvas *c, int32_t sx, int32_t sy)
{
    const int w = c->w, h = c->h;
    float tint[3]; hex_rgb(0x15243a, tint);
    for (int j = 0; j < h; ++j) for (int i = 0; i < w; ++i) {
        const int X = sx + i, Y = sy + j;
        float bg[3] = {0, 0, 0};
        if (X >= 0 && Y >= 0 && X < W && Y < H)
            for (int k = 0; k < 3; ++k) bg[k] = g_blurred[3 * ((size_t)Y * W + X) + k] / 255.f;
        const float a = j < 92 ? 0.46f : 0.58f;   /* Glass: lighter title band */
        float *d = c->rgb + 3 * ((size_t)j * w + i);
        for (int k = 0; k < 3; ++k) d[k] = bg[k] * (1 - a) + tint[k] * a + 0.04f * (1 - (float)j / h);
    }
    fill(c, 0, 91, w, 2, 0, 0xffffff, 0.10f);
    fill(c, 32, 34, 26, 26, 6, 0x9cc3ec, 0.9f);
    text(c, 76, 38, 120, 18, 0xe8eef6, 0.9f);
    for (int i = 0; i < 3; ++i) fill(c, w - 62 - i * 110, 46, 24, 3, 1, 0xe8eef6, 0.8f);
    uint32_t seed = 9;
    for (int i = 0; i < 6 && 140 + i * 62 < h - 30; ++i) {
        text(c, 44, 140 + i * 62, 300 + rnd(&seed) % 420, 18, 0xe8eef6, 0.82f);
        text(c, w - 260, 140 + i * 62, 180, 18, 0x9cc3ec, 0.75f);
    }
}

static void paint_taskbar(struct Canvas *c)
{
    const int w = c->w;
    fill(c, 0, 0, w, c->h, 0, 0x101923, 1);
    fill(c, 0, 0, w, 2, 0, 0x5a6d82, 0.5f);
    fill(c, 34, 30, 56, 56, 12, 0x4a8fd8, 1);
    static const uint32_t icons[] = {0xe2a85a, 0x9aa7b4, 0x6aa9e0};
    for (int i = 0; i < 3; ++i) {
        if (i == 2) fill(c, 576 + 380 * i - 24, 12, 330, 92, 12, 0x2a3a4e, 0.9f);
        fill(c, 600 + 380 * i, 36, 44, 44, 8, icons[i], 0.95f);
        text(c, 664 + 380 * i, 48, 160, 20, 0xdbe4ee, 0.9f);
        fill(c, 600 + 380 * i + 10, 98, 24, 5, 2.5f, i == 2 ? 0x6aa9e0 : 0x8796a8, 0.9f);
    }
    text(c, w - 1530, 46, 400, 18, 0x9fb0c2, 0.8f);
    text(c, w - 1000, 46, 300, 18, 0x9fb0c2, 0.8f);
    text(c, w - 260, 28, 120, 22, 0xe8eef6, 0.9f);
    text(c, w - 300, 66, 200, 18, 0xb8c6d4, 0.85f);
}

static void paint_dock(struct Canvas *c)
{
    fill(c, 0, 0, c->w, c->h, 0, 0x16212e, 1);
    static const uint32_t icons[] = {0x3f9be0, 0xd2516b, 0x6b8cc7, 0x3a4a5c, 0x58b37b, 0xe2a85a};
    for (int i = 0; i < 6; ++i) fill(c, 40 + i * 156, 26, 68, 68, 16, icons[i], 1);
    fill(c, c->w - 70, 44, 30, 30, 6, 0x9fb0c2, 0.7f);
}

struct StyleInfo { float alpha, shadowAlpha, shadowSigma, shadowDy; int pad; };
static struct StyleInfo style_info(int style)
{
    switch (style) {
    case STYLE_TASKBAR: return (struct StyleInfo){0.93f, 0, 1, 0, 0};
    case STYLE_DOCK: return (struct StyleInfo){0.92f, 0.32f, 18, 8, 48};
    default: return (struct StyleInfo){1, 0.40f, 26, 14, 80};
    }
}

/* Build the window's premultiplied layer image (outer rect plus shadow pad). */
static void win_build(struct Win *win)
{
    const struct StyleInfo info = style_info(win->style);
    const int pad = info.pad;
    if (win->built && win->bw == (int)win->w + 2 * pad && win->bh == (int)win->h + 2 * pad &&
        (win->style != STYLE_GLASS || (win->bx == win->x - pad && win->by == win->y - pad))) {
        win->bx = win->x - pad; win->by = win->y - pad;
        return;
    }
    struct Canvas c = {(int)win->w, (int)win->h, calloc((size_t)win->w * win->h * 3, sizeof(float))};
    CHECK(c.rgb);
    switch (win->style) {
    case STYLE_STEAM: paint_steam(&c); break;
    case STYLE_LIGHT: paint_light(&c); break;
    case STYLE_GLASS: paint_glass(&c, win->x, win->y); break;
    case STYLE_TASKBAR: paint_taskbar(&c); break;
    default: paint_dock(&c); break;
    }
    const int bw = (int)win->w + 2 * pad, bh = (int)win->h + 2 * pad;
    uint8_t *out = malloc((size_t)bw * bh * 4);
    CHECK(out);
    const float r = (float)win->radius;
    for (int j = 0; j < bh; ++j) for (int i = 0; i < bw; ++i) {
        const float lx = i - pad + 0.5f, ly = j - pad + 0.5f;
        const float cov = clampf(0.5f - sd_round(lx, ly, 0, 0, win->w, win->h, r), 0, 1);
        float sa = 0;
        if (info.shadowAlpha > 0) {
            const float ds = sd_round(lx, ly - info.shadowDy, 6, 0, win->w - 12.f, win->h, r);
            sa = info.shadowAlpha * (ds <= 0 ? 1 : expf(-ds * ds / (2 * info.shadowSigma * info.shadowSigma)));
        }
        float rgb[3] = {0, 0, 0};
        if (cov > 0) {
            const int cx = (int)fminf(win->w - 1, fmaxf(0, lx)), cy = (int)fminf(win->h - 1, fmaxf(0, ly));
            memcpy(rgb, c.rgb + 3 * ((size_t)cy * win->w + cx), sizeof(rgb));
            /* Hairline border on framed windows. */
            const float edge = -sd_round(lx, ly, 0, 0, win->w, win->h, r);
            if (win->style != STYLE_TASKBAR && edge < 1.5f) {
                const float k = win->style == STYLE_LIGHT ? 0.85f : 1.18f;
                for (int q = 0; q < 3; ++q) rgb[q] = fminf(1, rgb[q] * k + (win->style == STYLE_LIGHT ? 0 : 0.04f));
            }
        }
        const float a = cov * info.alpha;
        uint8_t *d = out + 4 * ((size_t)j * bw + i);
        for (int q = 0; q < 3; ++q) d[q] = (uint8_t)lrintf(clampf(rgb[q] * a, 0, 1) * 255);
        d[3] = (uint8_t)lrintf(clampf(a + sa * (1 - a), 0, 1) * 255);
    }
    free(c.rgb);
    tex_upload(&win->tex, out, (unsigned)bw, (unsigned)bh);
    free(out);
    win->bx = win->x - pad; win->by = win->y - pad; win->bw = bw; win->bh = bh; win->built = 1; win->pad = pad;
}

static void load_wallpaper(void)
{
    FILE *f = fopen(opt.wallpaper, "rb");
    CHECK(f);
    g_wallpaper = malloc((size_t)W * H * 3);
    CHECK(g_wallpaper && fread(g_wallpaper, 1, (size_t)W * H * 3, f) == (size_t)W * H * 3);
    fclose(f);
    /* Glass backdrop stand-in: three box passes (about a 40 px Gaussian). */
    g_blurred = malloc((size_t)W * H * 3);
    float *a = malloc((size_t)W * H * 3 * sizeof(float)), *b = malloc((size_t)W * H * 3 * sizeof(float));
    CHECK(g_blurred && a && b);
    for (size_t i = 0; i < (size_t)W * H * 3; ++i) a[i] = g_wallpaper[i];
    const int R = 24;
    for (int pass = 0; pass < 3; ++pass) {
        for (int y = 0; y < H; ++y) for (int k = 0; k < 3; ++k) {
            float sum = 0;
            for (int x = -R; x <= R; ++x) sum += a[3 * ((size_t)y * W + (x < 0 ? 0 : x)) + k];
            for (int x = 0; x < W; ++x) {
                b[3 * ((size_t)y * W + x) + k] = sum / (2 * R + 1);
                const int add = x + R + 1 < W ? x + R + 1 : W - 1, sub = x - R < 0 ? 0 : x - R;
                sum += a[3 * ((size_t)y * W + add) + k] - a[3 * ((size_t)y * W + sub) + k];
            }
        }
        for (int x = 0; x < W; ++x) for (int k = 0; k < 3; ++k) {
            float sum = 0;
            for (int y = -R; y <= R; ++y) sum += b[3 * ((size_t)(y < 0 ? 0 : y) * W + x) + k];
            for (int y = 0; y < H; ++y) {
                a[3 * ((size_t)y * W + x) + k] = sum / (2 * R + 1);
                const int add = y + R + 1 < H ? y + R + 1 : H - 1, sub = y - R < 0 ? 0 : y - R;
                sum += b[3 * ((size_t)add * W + x) + k] - b[3 * ((size_t)sub * W + x) + k];
            }
        }
    }
    for (size_t i = 0; i < (size_t)W * H * 3; ++i) g_blurred[i] = (uint8_t)lrintf(clampf(a[i], 0, 255));
    free(a); free(b);
    uint8_t *rgba = malloc((size_t)W * H * 4);
    CHECK(rgba);
    for (size_t i = 0; i < (size_t)W * H; ++i) {
        memcpy(rgba + 4 * i, g_wallpaper + 3 * i, 3);
        rgba[4 * i + 3] = 255;
    }
    tex_upload(&g.wallpaper, rgba, W, H);
    free(rgba);
}

/* ------------------------------------------------------------------ */
/* Simulation                                                          */

struct Series { double *v; unsigned n; };
static void series_add(struct Series *s, double v)
{
    if (!s->v) { s->v = malloc(MAX_SAMPLES * sizeof(double)); CHECK(s->v); }
    if (s->n < MAX_SAMPLES) s->v[s->n++] = v;
}
static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static double series_q(struct Series *s, double q)
{
    if (!s->n) return 0;
    qsort(s->v, s->n, sizeof(double), cmp_double);
    unsigned i = (unsigned)ceil(q * s->n) - 1;
    if (i >= s->n) i = s->n - 1;
    return s->v[i];
}

struct Sim {
    struct DesktopSnow *s;
    struct SnowPassFrame *frame;
    struct BrookWeatherPreferences prefs;
    struct DesktopSnowStyle style;
    uint64_t now;
    double prefill;
    struct Series prepare, height;
    uint64_t steps;
};

static uint32_t lifecycle_unknown(uint32_t window, uint64_t incarnation)
{
    (void)window; (void)incarnation;
    return BROOK_DESKTOP_SNOW_UNKNOWN;
}

static void sim_start(struct Sim *sim, unsigned amount, enum BrookSnowFall fall)
{
    memset(sim, 0, sizeof(*sim));
    sim->s = calloc(1, sizeof(*sim->s));
    sim->frame = calloc(1, sizeof(*sim->frame));
    CHECK(sim->s && sim->frame);
    sim->s->heads[0].motion.seed = opt.seed;
    sim->s->shower.seed = glass_snow_hash(opt.seed + 0x5eedu);
    sim->prefs = (struct BrookWeatherPreferences){BROOK_WEATHER_SNOW, amount, fall, 1};
    sim->style = style_from_tune(&opt.tune);
    sim->now = 1000000000ull;
    sim->prefill = -1;
}

static void sim_free(struct Sim *sim)
{
    free(sim->s); free(sim->frame); free(sim->prepare.v); free(sim->height.v);
    memset(sim, 0, sizeof(*sim));
}

static struct BrookDesktopSurface surface_of(const struct Win *w)
{
    struct BrookDesktopSurface s = {0};
    s.kind = w->style == STYLE_STEAM ? BROOK_DESKTOP_SURFACE_CAPTION_BLOCK : w->style == STYLE_TASKBAR ?
        BROOK_DESKTOP_SURFACE_TASKBAR : w->style == STYLE_DOCK ? BROOK_DESKTOP_SURFACE_DOCK : BROOK_DESKTOP_SURFACE_FRAME;
    s.window = w->id; s.incarnation = w->id ? 1 : 0;
    s.x = w->x; s.y = w->y; s.width = w->w; s.height = w->h;
    s.clientX = w->x; s.clientY = w->y; s.clientWidth = w->w; s.clientHeight = w->h;
    s.opacity = 255;
    for (int i = 0; i < 4; ++i) s.radii[i] = (uint16_t)w->radius;
    return s;
}

/* Scene layers: 0 wallpaper, 1+i window i, then the shell. Matches the
 * renderer: a window's ledge is drawn before the next scene layer
 * (snowAfter), its cover belongs to its own last layer, shell ledges sit
 * at belowCursor and air before layer 1. */
static unsigned scene_layers(const struct World *w) { return 1 + w->count + w->shells; }

static void sim_step(struct Sim *sim, const struct World *w, uint64_t dt)
{
    struct DesktopSnowLedgeInput ledges[MAX_WINDOWS + MAX_SHELL];
    struct QuadRect covers[MAX_WINDOWS + MAX_SHELL];
    unsigned coverLayer[MAX_WINDOWS + MAX_SHELL], nl = 0, nc = 0;
    const unsigned belowShell = 1 + w->count, belowCursor = belowShell + w->shells;
    for (unsigned i = 0; i < w->count; ++i) {
        const struct Win *win = &w->win[i];
        covers[nc] = (struct QuadRect){win->x, win->y, win->x + (int32_t)win->w, win->y + (int32_t)win->h};
        coverLayer[nc++] = 1 + i;
        ledges[nl++] = (struct DesktopSnowLedgeInput){surface_of(win), 2 + i};
    }
    for (unsigned i = 0; i < w->shells; ++i) {
        const struct Win *win = &w->shell[i];
        covers[nc] = (struct QuadRect){win->x, win->y, win->x + (int32_t)win->w, win->y + (int32_t)win->h};
        coverLayer[nc++] = belowCursor - 1;
        ledges[nl++] = (struct DesktopSnowLedgeInput){surface_of(win), belowCursor};
    }
    sim->now += dt;
    desktop_snow_set_outputs(sim->s, NULL, 0, W, H);
    const uint64_t height0 = sim->s->height_cpu_ns;
    const uint64_t t0 = frame_thread_cpu_ns();
    const uint64_t revision = desktop_snow_prepare(sim->s, sim->frame, &sim->prefs, &sim->style, ledges, nl, covers, coverLayer, nc,
        W, H, belowShell, sim->now, 0, 0, sim->prefill, lifecycle_unknown);
    const uint64_t t1 = frame_thread_cpu_ns();
    series_add(&sim->prepare, (double)(t1 - t0));
    if (sim->s->height_cpu_ns > height0) series_add(&sim->height, (double)(sim->s->height_cpu_ns - height0));
    desktop_snow_submit(sim->s, revision);
    desktop_snow_retire(sim->s, revision, 1);
    ++sim->steps;
}

static void sim_run(struct Sim *sim, const struct World *w, double seconds, double hz)
{
    const uint64_t dt = (uint64_t)llround(1e9 / hz);
    const uint64_t steps = (uint64_t)llround(seconds * hz);
    for (uint64_t i = 0; i < steps; ++i) sim_step(sim, w, dt);
}

static const struct DesktopSnowLedge *ledge_of(const struct Sim *sim, const struct Win *win)
{
    for (unsigned i = 0; i < DESKTOP_SNOW_LEDGES; ++i) {
        const struct DesktopSnowLedge *l = &sim->s->ledges[i];
        if (l->geometry.samples && l->window == win->id && (win->id || l->kind == surface_of(win).kind)) return l;
    }
    return NULL;
}

/* Cap height in physical pixels: max and mean over samples. */
static void cap_height(const struct Sim *sim, const struct Win *win, double *max, double *mean)
{
    *max = *mean = 0;
    const struct DesktopSnowLedge *l = ledge_of(sim, win);
    if (!l) return;
    for (unsigned i = 0; i < l->geometry.samples; ++i) {
        const double h = l->row.height[i] / 256.0;
        if (h > *max) *max = h;
        *mean += h;
    }
    *mean /= l->geometry.samples;
}

/* ------------------------------------------------------------------ */
/* Rendering                                                           */

enum { ONLY_NONE = -2, ONLY_ALL = -1 };
static struct SnowPassFrame g_filtered;

/* A copy of the plan with only one kind of batch (ONLY_ALL keeps all). */
static const struct SnowPassFrame *filter(const struct SnowPassFrame *frame, int kind)
{
    if (kind == ONLY_ALL) return frame;
    g_filtered = *frame;
    g_filtered.batch_count = 0;
    if (kind == ONLY_NONE) return &g_filtered;
    for (unsigned i = 0; i < frame->batch_count; ++i)
        if (frame->batches[i].kind == kind) g_filtered.batches[g_filtered.batch_count++] = frame->batches[i];
    return &g_filtered;
}

/* Returns llvmpipe wall ns for the submission; *record gets the CPU time
 * spent in the snow upload and record calls. Timing runs pass scene=0 and
 * readback=0 so the clear and the snow passes alone are measured. */
static uint64_t draw_ex(struct World *w, const struct SnowPassFrame *frame, uint64_t *record, int scene, int readback)
{
    for (unsigned i = 0; i < w->count; ++i) win_build(&w->win[i]);
    for (unsigned i = 0; i < w->shells; ++i) win_build(&w->shell[i]);
    BrookVkQuadPass *p = &g.p;
    CHECK(brook_vk_quad_pass_set_snow(p, frame));
    const struct SnowPassFrame *snow = p->snow.next;
    begin_commands();
    uint64_t cpu = 0, t = frame_thread_cpu_ns();
    snow_gpu_upload(p, snow);
    cpu += frame_thread_cpu_ns() - t;
    const VkClearValue clear = {.color = {{0, 0, 0, 1}}};
    const VkRenderPassBeginInfo render = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = p->renderPass,
        .framebuffer = g.framebuffer, .renderArea = {{0, 0}, {W, H}}, .clearValueCount = 1, .pClearValues = &clear};
    vkCmdBeginRenderPass(p->command, &render, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport viewport = {0, 0, W, H, 0, 1};
    vkCmdSetViewport(p->command, 0, 1, &viewport);
    const struct QuadPlan plan = {.width = W, .height = H, .regionCount = 1, .regions = {{0, 0, W, H}}, .bounds = {0, 0, W, H}};
    unsigned next = 0;
    const unsigned layers = scene_layers(w);
    for (unsigned layer = 0; layer < layers; ++layer) {
        t = frame_thread_cpu_ns();
        (void)snow_gpu_record(p, &plan, snow, &next, layer);
        cpu += frame_thread_cpu_ns() - t;
        if (!scene) continue;
        const struct Win *win = layer == 0 ? NULL : layer <= w->count ? &w->win[layer - 1] : &w->shell[layer - 1 - w->count];
        const struct Tex *tex = win ? &win->tex : &g.wallpaper;
        const float push[6] = {win ? win->bx : 0, win ? win->by : 0, tex->w, tex->h, W, H};
        const VkRect2D scissor = {{0, 0}, {W, H}};
        vkCmdBindPipeline(p->command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipeline);
        vkCmdBindDescriptorSets(p->command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 1, &tex->set, 0, NULL);
        vkCmdPushConstants(p->command, g.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), push);
        vkCmdSetScissor(p->command, 0, 1, &scissor);
        vkCmdDraw(p->command, 4, 1, 0, 0);
    }
    t = frame_thread_cpu_ns();
    (void)snow_gpu_record(p, &plan, snow, &next, BROOK_VK_MAX_LAYERS);
    cpu += frame_thread_cpu_ns() - t;
    vkCmdEndRenderPass(p->command);
    const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    if (readback) vkCmdCopyImageToBuffer(p->command, g.target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.readback, 1, &copy);
    VkBufferMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = g.readback, .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(p->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &host, 0, NULL);
    const uint64_t start = wall_ns();
    submit_wait();
    const uint64_t elapsed = wall_ns() - start;
    /* As quad_pass.c does after a completed submission. */
    p->snow.imageReady |= p->snow.stagedRows != 0;
    p->snow.validRows |= p->snow.stagedRows;
    CHECK(brook_vk_quad_pass_set_snow(p, NULL));
    if (record) *record = cpu;
    return elapsed;
}

static uint64_t draw(struct World *w, const struct SnowPassFrame *frame, uint64_t *record)
{
    return draw_ex(w, frame, record, 1, 1);
}

static void write_ppm(const char *name, int x, int y, int w, int h, int zoom)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s.ppm", opt.out, name);
    FILE *f = fopen(path, "wb");
    CHECK(f);
    fprintf(f, "P6\n%d %d\n255\n", w * zoom, h * zoom);
    uint8_t *row = malloc((size_t)w * zoom * 3);
    CHECK(row);
    for (int j = 0; j < h; ++j) {
        const uint8_t *src = g.pixels + 4 * ((size_t)(y + j) * W + x);
        for (int i = 0; i < w; ++i) for (int z = 0; z < zoom; ++z) memcpy(row + 3 * (i * zoom + z), src + 4 * i, 3);
        for (int z = 0; z < zoom; ++z) CHECK(fwrite(row, 1, (size_t)w * zoom * 3, f) == (size_t)w * zoom * 3);
    }
    free(row);
    CHECK(!fclose(f));
    printf("SNOW_PREVIEW_IMAGE %s %dx%d\n", name, w * zoom, h * zoom);
}

static void crop(const char *name, int x, int y, int w, int h, int zoom)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    write_ppm(name, x, y, w, h, zoom);
}

/* ------------------------------------------------------------------ */
/* Report                                                              */

static FILE *g_json;
static int g_firstScenario = 1;

static void json_series(const char *key, struct Series *s, double unit)
{
    fprintf(g_json, "\"%s\":{\"samples\":%u,\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f}", key, s->n,
        series_q(s, 0.5) / unit, series_q(s, 0.95) / unit, series_q(s, 0.99) / unit, series_q(s, 1.0) / unit);
}

static struct Series g_allPrepare, g_allHeight;

/* Render one image and record the scenario's figures. extra is a JSON
 * fragment (may be empty) of scenario-specific measurements. */
static void shot(const char *name, struct Sim *sim, struct World *w, int timed, const char *extra)
{
    uint64_t record = 0;
    (void)draw(w, sim->frame, &record);
    write_ppm(name, 0, 0, W, H, 1);
    unsigned kinds[SNOW_PASS_COUNT] = {0};
    for (unsigned i = 0; i < sim->frame->batch_count; ++i) ++kinds[sim->frame->batches[i].kind];
    fprintf(g_json, "%s\n  \"%s\":{\"sim_seconds\":%.3f,\"steps\":%llu,\"flakes\":%u,\"ledges\":%u,\"particles\":%u,"
        "\"shower\":{\"falling\":%d,\"density\":%.4f},\"batches\":{\"air\":%u,\"cap\":%u,\"burst\":%u},\"clips\":%u,",
        g_firstScenario ? "" : ",", name, (sim->now - 1000000000ull) * 1e-9, (unsigned long long)sim->steps,
        sim->s->flakes, sim->s->ledge_count, sim->s->particles, sim->s->shower.falling, sim->s->shower.density,
        kinds[SNOW_AIR], kinds[SNOW_CAP], kinds[SNOW_BURST], sim->frame->clip_count);
    g_firstScenario = 0;
    for (unsigned i = 0; i < sim->prepare.n; ++i) series_add(&g_allPrepare, sim->prepare.v[i]);
    for (unsigned i = 0; i < sim->height.n; ++i) series_add(&g_allHeight, sim->height.v[i]);
    json_series("prepare_cpu_us", &sim->prepare, 1e3); fputc(',', g_json);
    json_series("height_step_cpu_us", &sim->height, 1e3);
    fprintf(g_json, ",\"snow_record_cpu_us\":%.2f", record / 1e3);
    if (timed && opt.timing) {
        static const struct { const char *key; int kind; } variants[] = {
            {"clear_only", ONLY_NONE}, {"air", SNOW_AIR}, {"cap", SNOW_CAP}, {"burst", SNOW_BURST}, {"all", ONLY_ALL}};
        fprintf(g_json, ",\"llvmpipe_snow_only_ms_median9\":{");
        for (unsigned v = 0; v < sizeof(variants) / sizeof(variants[0]); ++v) {
            struct Series s = {0};
            for (int rep = 0; rep < 9; ++rep) series_add(&s, (double)draw_ex(w, filter(sim->frame, variants[v].kind), NULL, 0, 0));
            fprintf(g_json, "%s\"%s\":%.2f", v ? "," : "", variants[v].key, series_q(&s, 0.5) / 1e6);
            free(s.v);
        }
        fputc('}', g_json);
        uint64_t again = 0;
        (void)draw(w, sim->frame, &again);   /* restore the full image for any crops that follow */
    }
    if (extra && *extra) fprintf(g_json, ",%s", extra);
    fputc('}', g_json);
    fflush(g_json);
    /* The figures cover the steps since the previous shot. */
    sim->prepare.n = sim->height.n = 0;
}

/* ------------------------------------------------------------------ */
/* Scenes                                                              */

static struct Win make_win(int style, int32_t x, int32_t y, uint32_t w, uint32_t h, unsigned radius, uint32_t id)
{
    return (struct Win){.style = style, .x = x, .y = y, .w = w, .h = h, .radius = radius, .id = id};
}

static void world_free(struct World *w)
{
    for (unsigned i = 0; i < w->count; ++i) tex_destroy(&w->win[i].tex);
    for (unsigned i = 0; i < w->shells; ++i) tex_destroy(&w->shell[i].tex);
    memset(w, 0, sizeof(*w));
}

static void add_shell(struct World *w)
{
    w->shell[w->shells++] = make_win(STYLE_TASKBAR, 0, H - 115, W, 115, 0, 0);
    w->shell[w->shells++] = make_win(STYLE_DOCK, 120, 1760, 1000, 120, 20, 0);
}

/* The default desktop: dark client-decorated (Steam-like, 1,600 px), a
 * light title-bar window, a Glass window with rounded corners, and the shell. */
enum { STEAM_ID = 101, LIGHT_ID = 102, GLASS_ID = 103 };
static void world_desktop(struct World *w)
{
    memset(w, 0, sizeof(*w));
    w->win[w->count++] = make_win(STYLE_STEAM, 260, 560, 1600, 980, 0, STEAM_ID);
    w->win[w->count++] = make_win(STYLE_LIGHT, 2080, 330, 1480, 860, 14, LIGHT_ID);
    w->win[w->count++] = make_win(STYLE_GLASS, 2240, 1380, 1240, 520, 28, GLASS_ID);
    add_shell(w);
}

/* Warm the air with ledges off, so prefill is the only cap height. */
static void warm_air(struct Sim *sim, struct World *w, double seconds)
{
    sim->prefs.settle = 0;
    sim_run(sim, w, seconds, 30);
    sim->prefs.settle = 1;
}

static void settle_shot(struct Sim *sim, struct World *w, double prefill, const char *name)
{
    sim->prefill = prefill;
    sim_step(sim, w, GLASS_SNOW_FRAME_NS);
    char extra[512];
    double m0, a0, m1, a1, m2, a2;
    cap_height(sim, &w->win[0], &m0, &a0); cap_height(sim, &w->win[1], &m1, &a1); cap_height(sim, &w->win[2], &m2, &a2);
    snprintf(extra, sizeof(extra), "\"settle\":%.2f,\"cap_px\":{\"steam\":[%.2f,%.2f],\"light\":[%.2f,%.2f],\"glass\":[%.2f,%.2f]}",
        prefill, m0, a0, m1, a1, m2, a2);
    shot(name, sim, w, prefill == 1.0, extra);
}

/* A glint pulse on the cap at the moment of the frame, if any: returns its screen x. */
static int glint_x(const struct Sim *sim, const struct Win *win)
{
    for (unsigned i = 0; i < sim->frame->batch_count; ++i) {
        const struct SnowBatch *b = &sim->frame->batches[i];
        if (b->kind != SNOW_CAP || (int32_t)b->push.rect[0] != win->x || (int32_t)b->push.rect[1] != win->y) continue;
        if (!(b->push.motion[0] > 0)) return -1;
        const float s = b->push.scale, width = b->push.rect[2];
        for (int tile = 0; tile * 300 * s < width; ++tile) {
            const float period = 2.0f + fmodf(tile + (float)(b->push.info[2] % 4u), 4.0f);
            const float phase = b->push.time / period - floorf(b->push.time / period);
            const float x = tile * 300 * s + 113 * s;
            if (phase < 0.06f && x > 60 && x < width - 60) return win->x + (int)x;
        }
    }
    return -1;
}

static void scene_air(void)
{
    static const unsigned amounts[] = {100, 25, 200};
    static const char *names[] = {"01-air-100", "02-air-025", "02-air-200"};
    for (unsigned i = 0; i < 3; ++i) {
        if (!wanted(names[i])) continue;
        struct World w = {0};
        struct Sim sim; sim_start(&sim, amounts[i], BROOK_SNOW_STEADY);
        sim_run(&sim, &w, 45, 30);
        shot(names[i], &sim, &w, i == 0, "");
        crop(i == 0 ? "01-air-100-crop-sky" : i == 1 ? "02-air-025-crop-sky" : "02-air-200-crop-sky", 1200, 200, 1200, 700, 1);
        if (i == 0) crop("01-air-100-crop-dark", 60, 1500, 1200, 620, 1);
        sim_free(&sim); world_free(&w);
    }
}

static void scene_settle(void)
{
    if (!wanted("03-desktop") && !wanted("04-") && !wanted("05-") && !wanted("06-") && !wanted("07-")) return;
    static const double levels[] = {0.1, 0.7, 1.0};
    static const char *names[] = {"03-desktop-settle-010", "03-desktop-settle-070", "03-desktop-settle-100"};
    for (unsigned i = 0; i < 3; ++i) {
        struct World w; world_desktop(&w);
        struct Sim sim; sim_start(&sim, 100, BROOK_SNOW_STEADY);
        warm_air(&sim, &w, 45);
        settle_shot(&sim, &w, levels[i], names[i]);
        char name[128];
        snprintf(name, sizeof(name), "03-steam-cap-settle-%03d", (int)lround(levels[i] * 100));
        crop(name, 200, 470, 1720, 200, 1);
        if (i == 2) {
            crop("04-light-cap-full", 2020, 240, 1600, 200, 1);
            crop("05-glass-cap-full", 2180, 1290, 1360, 200, 1);
            crop("06-closeup-glass-end-1x", 2200, 1320, 360, 110, 1);
            crop("06-closeup-glass-end-4x", 2200, 1320, 360, 110, 4);
            crop("06-closeup-light-end-4x", 3380, 270, 220, 100, 4);
            crop("07-taskbar-cap", 0, 1960, 1800, 200, 1);
            crop("07-dock-cap", 60, 1680, 1120, 240, 1);
            /* Find a frame with a glint pulse on the Glass or light cap. */
            int x = -1; const struct Win *win = NULL;
            for (int k = 0; k < 300 && x < 0; ++k) {
                sim_step(&sim, &w, GLASS_SNOW_FRAME_NS);
                if ((x = glint_x(&sim, &w.win[2])) >= 0) win = &w.win[2];
                else if ((x = glint_x(&sim, &w.win[1])) >= 0) win = &w.win[1];
            }
            if (win) {
                shot("06-glint-frame", &sim, &w, 0, "");
                crop("06-closeup-middle-glint-1x", x - 180, win->y - 60, 360, 110, 1);
                crop("06-closeup-middle-glint-4x", x - 180, win->y - 60, 360, 110, 4);
            } else fprintf(stderr, "SNOW_PREVIEW_NOTE no glint pulse found in 10 s\n");
        }
        sim_free(&sim); world_free(&w);
    }
}

static void scene_overlap(void)
{
    if (!wanted("08-")) return;
    struct World w = {0};
    w.win[w.count++] = make_win(STYLE_LIGHT, 600, 760, 1900, 900, 14, LIGHT_ID);
    w.win[w.count++] = make_win(STYLE_STEAM, 1250, 560, 900, 700, 0, STEAM_ID);
    w.shell[w.shells++] = make_win(STYLE_TASKBAR, 0, H - 115, W, 115, 0, 0);
    struct Sim sim; sim_start(&sim, 100, BROOK_SNOW_STEADY);
    sim_run(&sim, &w, 300, 30);
    shot("08-overlap-before", &sim, &w, 0, "");
    crop("08-overlap-before-crop", 540, 460, 2020, 360, 1);
    /* Drag the upper window away (ramped to 900 px/s, under the jolt
     * threshold): the stretch it sheltered is bare. */
    double x = w.win[1].x, y = w.win[1].y;
    for (int k = 1; x < 2650; ++k) {
        const double t = k / 60.0, v = 900 * fmin(1, t / 0.3);
        x = fmin(2650, x + v / 60); y = fmin(1150, y + 0.42 * v / 60);
        w.win[1].x = (int32_t)lround(x); w.win[1].y = (int32_t)lround(y);
        sim_step(&sim, &w, 16666667ull);
    }
    sim_step(&sim, &w, 16666667ull);
    shot("08-overlap-after", &sim, &w, 0, "");
    crop("08-overlap-after-crop", 540, 660, 2020, 160, 1);
    sim_free(&sim); world_free(&w);
}

static double cap_area(const struct Sim *sim, const struct Win *win)
{
    const struct DesktopSnowLedge *l = ledge_of(sim, win);
    double a = 0;
    if (l) for (unsigned i = 0; i < l->geometry.samples; ++i) a += l->row.height[i] / 256.0;
    return l ? a * l->geometry.width / (l->geometry.samples - 1) : 0;
}

static void scene_shake(void)
{
    if (!wanted("09-")) return;
    struct World w; world_desktop(&w);
    struct Sim sim; sim_start(&sim, 100, BROOK_SNOW_STEADY);
    warm_air(&sim, &w, 45);
    sim.prefill = 1;
    sim_run(&sim, &w, 1, 60);
    const double before = cap_area(&sim, &w.win[0]);
    const int32_t x0 = w.win[0].x;
    const uint64_t dt = 16666667ull;
    int detected = -1, shots = 0, jolt = 0;
    for (int k = 0; k < 180 && shots < 3; ++k) {
        const double t = (k + 1) * dt * 1e-9;
        w.win[0].x = x0 + (int32_t)lround(120 * sin(6.283185307179586 * 3.0 * t));
        sim_step(&sim, &w, dt);
        if (!jolt && sim.s->particles) {
            /* The abrupt start already jolts part of the cap off (shed), before the shake is recognised. */
            char extra[256];
            snprintf(extra, sizeof(extra), "\"shake_ms\":%.0f,\"cap_area_before\":%.0f,\"cap_area_now\":%.0f",
                t * 1000, before, cap_area(&sim, &w.win[0]));
            shot("09-shake-jolt", &sim, &w, 0, extra);
            crop("09-shake-jolt-crop", 0, 160, 2300, 1100, 1);
            jolt = 1;
        }
        const struct DesktopSnowLedge *ledge = ledge_of(&sim, &w.win[0]);
        if (detected < 0 && ledge && ledge->shear) detected = k;   /* three reversals: the shake itself */
        if (detected >= 0 && (k - detected) % 6 == 0 && (k - detected) / 6 == shots) {
            char name[64], extra[256];
            snprintf(name, sizeof(name), "09-shake-t%03d", (k - detected) * 100 / 6);
            snprintf(extra, sizeof(extra), "\"shake_ms\":%.0f,\"cap_area_before\":%.0f,\"cap_area_now\":%.0f",
                t * 1000, before, cap_area(&sim, &w.win[0]));
            shot(name, &sim, &w, shots == 0, extra);
            char cname[80]; snprintf(cname, sizeof(cname), "%s-crop", name);
            crop(cname, 0, 160, 2300, 1100, 1);
            ++shots;
        }
    }
    if (detected < 0) fprintf(stderr, "SNOW_PREVIEW_NOTE shake produced no particles\n");
    sim_free(&sim); world_free(&w);
}

static void scene_drag(void)
{
    if (!wanted("10-")) return;
    struct World w; world_desktop(&w);
    struct Sim sim; sim_start(&sim, 100, BROOK_SNOW_STEADY);
    warm_air(&sim, &w, 45);
    sim.prefill = 1;
    sim_run(&sim, &w, 1, 60);
    const double before = cap_area(&sim, &w.win[0]);
    double x = w.win[0].x, y = w.win[0].y;
    const uint64_t dt = 16666667ull;
    unsigned shed = 0;
    for (int k = 1; k <= 30; ++k) {   /* 400 px/s reached over 200 ms, held to 500 ms */
        const double t = k * dt * 1e-9, v = 400 * fmin(1, t / 0.2);
        x += v * dt * 1e-9; y -= 0.25 * v * dt * 1e-9;
        w.win[0].x = (int32_t)lround(x); w.win[0].y = (int32_t)lround(y);
        sim_step(&sim, &w, dt);
        shed += sim.s->particles;
    }
    char extra[256];
    snprintf(extra, sizeof(extra), "\"cap_area_before\":%.0f,\"cap_area_mid_drag\":%.0f,\"particle_frames\":%u",
        before, cap_area(&sim, &w.win[0]), shed);
    shot("10-drag-mid", &sim, &w, 0, extra);
    crop("10-drag-mid-crop", 200, 380, 1900, 300, 1);
    sim_free(&sim); world_free(&w);
}

static void scene_resize(void)
{
    if (!wanted("11-")) return;
    struct World w; world_desktop(&w);
    struct Sim sim; sim_start(&sim, 100, BROOK_SNOW_STEADY);
    warm_air(&sim, &w, 45);
    sim.prefill = 1;
    sim_run(&sim, &w, 1, 60);
    w.win[0].w = 1100;   /* the right 500 px of the cap is dropped */
    const uint64_t dt = 16666667ull;
    static const int at[] = {6, 18, 36};
    int next = 0;
    for (int k = 1; k <= 36; ++k) {
        sim_step(&sim, &w, dt);
        if (k == at[next]) {
            char name[64]; snprintf(name, sizeof(name), "11-resize-t%03d", k * 100 / 6);
            shot(name, &sim, &w, next == 0, "");
            char cname[80]; snprintf(cname, sizeof(cname), "%s-crop", name);
            crop(cname, 900, 300, 1400, 1300, 1);
            ++next;
        }
    }
    sim_free(&sim); world_free(&w);
}

static void scene_growth(void)
{
    if (!wanted("x3-")) return;
    struct World w; world_desktop(&w);
    struct Sim sim; sim_start(&sim, 100, BROOK_SNOW_STEADY);
    static const double at[] = {30, 300};
    double t = 0;
    for (unsigned i = 0; i < 2; ++i) {
        sim_run(&sim, &w, at[i] - t, 30);
        t = at[i];
        char name[64], extra[256];
        double m, a; cap_height(&sim, &w.win[0], &m, &a);
        snprintf(name, sizeof(name), "x3-growth-%03ds", (int)at[i]);
        snprintf(extra, sizeof(extra), "\"steam_1600px_cap_px\":{\"max\":%.2f,\"mean\":%.2f},\"spec\":\"%s\"", m, a,
            i == 0 ? ">=3 px at 30 s" : "18-22 px at 5 min, never above 28");
        shot(name, &sim, &w, 0, extra);
        char cname[80]; snprintf(cname, sizeof(cname), "%s-steam-crop", name);
        crop(cname, 200, 470, 1720, 200, 1);
    }
    sim_free(&sim); world_free(&w);
}

static void scene_shower(void)
{
    if (!wanted("x1-") && !wanted("x2-")) return;
    struct World w; world_desktop(&w);
    struct Sim sim; sim_start(&sim, 100, BROOK_SNOW_SHOWERS);
    sim_run(&sim, &w, 90, 30);
    shot("x1-shower-peak", &sim, &w, 1, "");
    /* Run to the clear spell, then 40 s into it. */
    int k = 0;
    while (sim.s->shower.falling && k++ < 30 * 900) sim_step(&sim, &w, GLASS_SNOW_FRAME_NS);
    const double clear_at = (sim.now - 1000000000ull) * 1e-9;
    sim_run(&sim, &w, 40, 30);
    char extra[128]; snprintf(extra, sizeof(extra), "\"clear_spell_began_s\":%.1f", clear_at);
    shot("x2-shower-idle", &sim, &w, 1, extra);
    sim_free(&sim); world_free(&w);
}

/* ------------------------------------------------------------------ */

static void usage(void)
{
    fprintf(stderr, "usage: snow-preview --wallpaper FILE.rgb --out DIR [--params FILE] [--set key=value]... "
        "[--seed N] [--only prefix,prefix] [--no-timing]\n");
    exit(2);
}

static void set_param(const char *assignment)
{
    const char *eq = strchr(assignment, '=');
    if (!eq) usage();
    const int key = glass_snow_tune_key(assignment, (size_t)(eq - assignment));
    if (key < 0 || !glass_snow_tune_value((unsigned)key, eq + 1, strlen(eq + 1), &opt.tune.v[key], NULL)) {
        fprintf(stderr, "snow-preview: bad tuning assignment '%s'\n", assignment);
        exit(2);
    }
}

int main(int argc, char **argv)
{
    glass_snow_tune_defaults(&opt.tune);
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (!strcmp(a, "--wallpaper") && i + 1 < argc) opt.wallpaper = argv[++i];
        else if (!strcmp(a, "--out") && i + 1 < argc) opt.out = argv[++i];
        else if (!strcmp(a, "--only") && i + 1 < argc) opt.only = argv[++i];
        else if (!strcmp(a, "--seed") && i + 1 < argc) opt.seed = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--no-timing")) opt.timing = 0;
        else if (!strcmp(a, "--set") && i + 1 < argc) set_param(argv[++i]);
        else if (!strcmp(a, "--params") && i + 1 < argc) {
            /* brook-snow-tune's file format; later --set flags still apply on top. */
            FILE *f = fopen(argv[++i], "rb");
            CHECK(f);
            char text[GLASS_SNOW_TUNE_FILE_MAX + 1];
            const size_t n = fread(text, 1, sizeof(text), f);
            fclose(f);
            CHECK(n <= GLASS_SNOW_TUNE_FILE_MAX);
            struct GlassSnowTune file;
            (void)glass_snow_tune_parse(text, n, &file);
            for (unsigned k = 0; k < GLASS_SNOW_TUNE_KEYS; ++k)
                if (file.v[k] != glassSnowTuneKeys[k].initial) opt.tune.v[k] = file.v[k];
        } else usage();
    }
    if (!opt.wallpaper || !opt.out) usage();
    if (getenv("WAYLAND_DISPLAY") || getenv("DISPLAY")) {
        fprintf(stderr, "snow-preview: refusing to run with a display in the environment (headless only)\n");
        return 2;
    }
    vulkan_init();
    load_wallpaper();
    char path[4096];
    snprintf(path, sizeof(path), "%s/timing.json", opt.out);
    g_json = fopen(path, "w");
    CHECK(g_json);
    fprintf(g_json, "{\"tool\":\"snow-preview\",\"device\":\"%s\",\"driver\":%u,\"resolution\":[%d,%d],\"seed\":%u,"
        "\"note\":\"prepare/height/record figures are host CPU thread time (a rough proxy for the renderer CPU budget: "
        "prepare <=200 us, height step <=50 us). llvmpipe_ms are CPU rasterisation wall times, not GPU cost.\",\"params\":{",
        g.props.deviceName, g.props.driverVersion, W, H, opt.seed);
    for (unsigned k = 0; k < GLASS_SNOW_TUNE_KEYS; ++k)
        fprintf(g_json, "%s\"%s\":%.9g", k ? "," : "", glassSnowTuneKeys[k].name, (double)opt.tune.v[k]);
    fprintf(g_json, "},\"scenarios\":{");
    scene_air();
    scene_settle();
    scene_overlap();
    scene_shake();
    scene_drag();
    scene_resize();
    scene_growth();
    scene_shower();
    fprintf(g_json, "\n},");
    json_series("all_prepare_cpu_us", &g_allPrepare, 1e3); fputc(',', g_json);
    json_series("all_height_step_cpu_us", &g_allHeight, 1e3);
    fprintf(g_json, "}\n");
    CHECK(!fclose(g_json));
    printf("SNOW_PREVIEW_DONE device=%s prepare_p95_us=%.2f height_p95_us=%.2f\n", g.props.deviceName,
        series_q(&g_allPrepare, 0.95) / 1e3, series_q(&g_allHeight, 0.95) / 1e3);
    (void)S;
    return 0;
}

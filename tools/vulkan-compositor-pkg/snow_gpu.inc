/* Included by quad_pass.c. Resources belong to one quad submission stream;
 * the renderer may reuse an instance only after its composition fence. */
#include "snow_pass_spv.h"

enum { SNOW_HEIGHT_BYTES = GLASS_SNOW_MAX_LEDGES * GLASS_SNOW_MAX_SAMPLES };
enum { SNOW_STAGING_BYTES = SNOW_HEIGHT_BYTES + SNOW_BURST_MAX * sizeof(struct SnowBurst) };
_Static_assert(sizeof(struct SnowBurst)==24 && offsetof(struct SnowBurst,start)==16,"snow burst ABI");
_Static_assert(sizeof(struct SnowPush)==80 && offsetof(struct SnowPush,info)==64,"snow push ABI");
_Static_assert((int)SNOW_HEAD_MAX==(int)BROOK_VK_SNOW_HEADS,"snow heads timed by the quad pass");

static void snow_gpu_destroy(BrookVkQuadPass *p)
{
    struct SnowGpu *s=&p->snow;
    for (unsigned i=0;i<SNOW_PASS_COUNT;++i)
        if (s->pipeline[i]) vkDestroyPipeline(p->device,s->pipeline[i],NULL);
    if (s->layout) vkDestroyPipelineLayout(p->device,s->layout,NULL);
    if (s->pool) vkDestroyDescriptorPool(p->device,s->pool,NULL);
    if (s->setLayout) vkDestroyDescriptorSetLayout(p->device,s->setLayout,NULL);
    if (s->sampler) vkDestroySampler(p->device,s->sampler,NULL);
    if (s->view) vkDestroyImageView(p->device,s->view,NULL);
    if (s->image) vkDestroyImage(p->device,s->image,NULL);
    if (s->atlasMemory) vkFreeMemory(p->device,s->atlasMemory,NULL);
    if (s->mapped) vkUnmapMemory(p->device,s->stagingMemory);
    if (s->staging) vkDestroyBuffer(p->device,s->staging,NULL);
    if (s->stagingMemory) vkFreeMemory(p->device,s->stagingMemory,NULL);
    *s=(struct SnowGpu){0};
}

static int snow_gpu_memory(BrookVkQuadPass *p,const VkMemoryRequirements *needs,
    VkMemoryPropertyFlags wanted,VkDeviceMemory *out)
{
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(p->physical,&props);
    unsigned best=props.memoryTypeCount;
    for (unsigned i=0;i<props.memoryTypeCount;++i) {
        const VkMemoryPropertyFlags flags=props.memoryTypes[i].propertyFlags;
        if (!(needs->memoryTypeBits & (1u<<i)) || (flags & wanted)!=wanted) continue;
        best=i;
        if (!(wanted & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) break;
    }
    if (best>=props.memoryTypeCount) return 0;
    const VkMemoryAllocateInfo allocation={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=needs->size,.memoryTypeIndex=best};
    return vkAllocateMemory(p->device,&allocation,NULL,out)==VK_SUCCESS;
}

static int snow_gpu_pipeline(BrookVkQuadPass *p,unsigned kind,
    const uint32_t *vertex,size_t vertexBytes,const uint32_t *fragment,size_t fragmentBytes)
{
    VkShaderModule v=VK_NULL_HANDLE,f=VK_NULL_HANDLE;
    VkShaderModuleCreateInfo code={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pCode=vertex,.codeSize=vertexBytes};
    if (vkCreateShaderModule(p->device,&code,NULL,&v)!=VK_SUCCESS) return 0;
    code.pCode=fragment;code.codeSize=fragmentBytes;
    if (vkCreateShaderModule(p->device,&code,NULL,&f)!=VK_SUCCESS) {
        vkDestroyShaderModule(p->device,v,NULL);
        return 0;
    }
    const VkPipelineShaderStageCreateInfo shaders[]={
        {.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_VERTEX_BIT,.module=v,.pName="main"},
        {.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_FRAGMENT_BIT,.module=f,.pName="main"}
    };
    const VkPipelineVertexInputStateCreateInfo vertexInput={.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly={.sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    const VkPipelineViewportStateCreateInfo viewport={.sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount=1,.scissorCount=1};
    const VkPipelineRasterizationStateCreateInfo raster={.sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode=VK_POLYGON_MODE_FILL,.cullMode=VK_CULL_MODE_NONE,.lineWidth=1};
    const VkPipelineMultisampleStateCreateInfo samples={.sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples=VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineColorBlendAttachmentState attachment={.blendEnable=VK_TRUE,
        .srcColorBlendFactor=VK_BLEND_FACTOR_ONE,.dstColorBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp=VK_BLEND_OP_ADD,.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,.alphaBlendOp=VK_BLEND_OP_ADD,.colorWriteMask=15};
    const VkPipelineColorBlendStateCreateInfo blend={.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount=1,.pAttachments=&attachment};
    const VkDynamicState states[]={VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic={.sType=VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount=2,.pDynamicStates=states};
    const VkGraphicsPipelineCreateInfo pipeline={.sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount=2,.pStages=shaders,.pVertexInputState=&vertexInput,.pInputAssemblyState=&assembly,
        .pViewportState=&viewport,.pRasterizationState=&raster,.pMultisampleState=&samples,.pColorBlendState=&blend,
        .pDynamicState=&dynamic,.layout=p->snow.layout,.renderPass=p->renderPass};
    const VkResult result=vkCreateGraphicsPipelines(p->device,VK_NULL_HANDLE,1,&pipeline,NULL,&p->snow.pipeline[kind]);
    vkDestroyShaderModule(p->device,f,NULL);
    vkDestroyShaderModule(p->device,v,NULL);
    return result==VK_SUCCESS;
}

int brook_vk_quad_pass_enable_snow(BrookVkQuadPass *p)
{
    if (!p || p->pending || p->uncertain) return 0;
    struct SnowGpu *s=&p->snow;
    if (s->layout) return 1;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(p->physical,&props);
    VkFormatProperties format;
    vkGetPhysicalDeviceFormatProperties(p->physical,VK_FORMAT_R8_UNORM,&format);
    const VkFormatFeatureFlags requirements=VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if (SNOW_HEIGHT_BYTES % props.limits.minStorageBufferOffsetAlignment ||
        (format.optimalTilingFeatures&requirements)!=requirements) return 0;

#define CREATE(call) do { if ((call)!=VK_SUCCESS) goto fail; } while (0)
    const VkImageCreateInfo image={.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,.imageType=VK_IMAGE_TYPE_2D,
        .format=VK_FORMAT_R8_UNORM,.extent={GLASS_SNOW_MAX_SAMPLES,GLASS_SNOW_MAX_LEDGES,1},
        .mipLevels=1,.arrayLayers=1,.samples=VK_SAMPLE_COUNT_1_BIT,.tiling=VK_IMAGE_TILING_OPTIMAL,
        .usage=VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT};
    CREATE(vkCreateImage(p->device,&image,NULL,&s->image));
    VkMemoryRequirements memory;
    vkGetImageMemoryRequirements(p->device,s->image,&memory);
    if (memory.size>64*1024 || !snow_gpu_memory(p,&memory,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,&s->atlasMemory))
        goto fail;
    CREATE(vkBindImageMemory(p->device,s->image,s->atlasMemory,0));
    const VkImageViewCreateInfo view={.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,.image=s->image,
        .viewType=VK_IMAGE_VIEW_TYPE_2D,.format=VK_FORMAT_R8_UNORM,
        .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    CREATE(vkCreateImageView(p->device,&view,NULL,&s->view));
    const VkSamplerCreateInfo sampler={.sType=VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter=VK_FILTER_LINEAR,.minFilter=VK_FILTER_LINEAR,.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,.addressModeV=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    CREATE(vkCreateSampler(p->device,&sampler,NULL,&s->sampler));
    const VkBufferCreateInfo staging={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=SNOW_STAGING_BYTES,
        .usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    CREATE(vkCreateBuffer(p->device,&staging,NULL,&s->staging));
    vkGetBufferMemoryRequirements(p->device,s->staging,&memory);
    if (memory.size>64*1024 ||
        !snow_gpu_memory(p,&memory,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,&s->stagingMemory))
        goto fail;
    CREATE(vkBindBufferMemory(p->device,s->staging,s->stagingMemory,0));
    void *mapped=NULL;
    CREATE(vkMapMemory(p->device,s->stagingMemory,0,SNOW_STAGING_BYTES,0,&mapped));
    s->mapped=mapped;
    const VkDescriptorSetLayoutBinding bindings[]={
        {.binding=0,.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,.descriptorCount=1,.stageFlags=VK_SHADER_STAGE_FRAGMENT_BIT},
        {.binding=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.descriptorCount=1,.stageFlags=VK_SHADER_STAGE_VERTEX_BIT}};
    const VkDescriptorSetLayoutCreateInfo setLayout={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount=2,.pBindings=bindings};
    CREATE(vkCreateDescriptorSetLayout(p->device,&setLayout,NULL,&s->setLayout));
    const VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1},{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1}};
    const VkDescriptorPoolCreateInfo pool={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets=1,.poolSizeCount=2,.pPoolSizes=sizes};
    CREATE(vkCreateDescriptorPool(p->device,&pool,NULL,&s->pool));
    const VkDescriptorSetAllocateInfo set={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool=s->pool,.descriptorSetCount=1,.pSetLayouts=&s->setLayout};
    CREATE(vkAllocateDescriptorSets(p->device,&set,&s->set));
    const VkDescriptorImageInfo sampled={s->sampler,s->view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo records={s->staging,SNOW_HEIGHT_BYTES,SNOW_BURST_MAX*sizeof(struct SnowBurst)};
    const VkWriteDescriptorSet descriptors[]={
        {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=s->set,.dstBinding=0,.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .descriptorCount=1,.pImageInfo=&sampled},
        {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=s->set,.dstBinding=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount=1,.pBufferInfo=&records}};
    vkUpdateDescriptorSets(p->device,2,descriptors,0,NULL);
    const VkPushConstantRange push={VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(struct SnowPush)};
    const VkPipelineLayoutCreateInfo layout={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount=1,.pSetLayouts=&s->setLayout,.pushConstantRangeCount=1,.pPushConstantRanges=&push};
    CREATE(vkCreatePipelineLayout(p->device,&layout,NULL,&s->layout));
#define BUILD(kind,name) snow_gpu_pipeline(p,kind,snow##name##Vertex,sizeof(snow##name##Vertex),snow##name##Fragment,sizeof(snow##name##Fragment))
    if (!BUILD(SNOW_AIR,AIR) || !BUILD(SNOW_CAP,CAP) || !BUILD(SNOW_BURST,BURST)) goto fail;
#undef BUILD
#undef CREATE
    return 1;
fail:
    snow_gpu_destroy(p);
    return 0;
}

int brook_vk_quad_pass_set_snow(BrookVkQuadPass *p,const struct SnowPassFrame *frame)
{
    if (!p || p->pending || p->uncertain) return 0;
    p->snow.next=NULL;
    if (!frame || !frame->batch_count) return 1;
    if (!p->snow.layout || frame->batch_count>SNOW_BATCH_MAX || frame->clip_count>SNOW_CLIP_MAX) return 0;
    unsigned previous=0;
    for (unsigned i=0;i<frame->batch_count;++i) {
        const struct SnowBatch *b=&frame->batches[i];
        if (b->before_layer<previous || b->before_layer>BROOK_VK_MAX_LAYERS ||
            b->kind>=SNOW_PASS_COUNT || !b->count || b->clip_start+b->clip_count>frame->clip_count) return 0;
        previous=b->before_layer;
        if (b->kind==SNOW_AIR && (b->first+b->count>GLASS_SNOW_MAX_FLAKES)) return 0;
        if (b->kind==SNOW_CAP && (b->first || b->count!=1 || b->push.info[0]>=GLASS_SNOW_MAX_LEDGES ||
            !frame->rows[b->push.info[0]] || b->push.info[1]<2 || b->push.info[1]>GLASS_SNOW_MAX_SAMPLES)) return 0;
        if (b->kind==SNOW_BURST && (!frame->bursts || b->first+b->count>SNOW_BURST_MAX)) return 0;
    }
    p->snow.next=frame;
    return 1;
}

static void snow_gpu_upload(BrookVkQuadPass *p,const struct SnowPassFrame *frame)
{
    struct SnowGpu *s=&p->snow;
    s->stagedRows=0;
    if (!frame) return;
    VkBufferImageCopy regions[GLASS_SNOW_MAX_LEDGES];
    unsigned n=0;
    for (unsigned row=0;row<GLASS_SNOW_MAX_LEDGES;++row) {
        if (!frame->rows[row]) continue;
        unsigned char *target=s->mapped+row*GLASS_SNOW_MAX_SAMPLES;
        const uint64_t bit=UINT64_C(1)<<row;
        if ((s->validRows&bit) && !memcmp(target,frame->rows[row],GLASS_SNOW_MAX_SAMPLES)) continue;
        memcpy(target,frame->rows[row],GLASS_SNOW_MAX_SAMPLES);
        s->validRows &= ~bit;
        s->stagedRows |= bit;
        regions[n++]=(VkBufferImageCopy){.bufferOffset=row*GLASS_SNOW_MAX_SAMPLES,
            .imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageOffset={0,(int32_t)row,0},
            .imageExtent={GLASS_SNOW_MAX_SAMPLES,1,1}};
    }
    if (n) {
        VkImageMemoryBarrier barrier={.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask=s->imageReady?VK_ACCESS_SHADER_READ_BIT:0,.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout=s->imageReady?VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
            .image=s->image,.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
        vkCmdPipelineBarrier(p->command,s->imageReady?VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,0,NULL,1,&barrier);
        vkCmdCopyBufferToImage(p->command,s->staging,s->image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,n,regions);
        barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;barrier.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(p->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,NULL,0,NULL,1,&barrier);
        p->cpuTiming.uploadBytes+=(uint64_t)n*GLASS_SNOW_MAX_SAMPLES;
    }
    if (frame->bursts) {
        struct SnowBurst *dest=(void *)(s->mapped+SNOW_HEIGHT_BYTES);
        for (unsigned i=0;i<frame->batch_count;++i) {
            const struct SnowBatch *b=&frame->batches[i];
            if (b->kind!=SNOW_BURST) continue;
            for (unsigned j=b->first;j<(unsigned)b->first+b->count;++j) {
                const uint64_t bit=UINT64_C(1)<<(j%64);
                if (!(s->validBursts[j/64]&bit) || memcmp(&dest[j],&frame->bursts[j],sizeof(*dest))) {
                    dest[j]=frame->bursts[j];s->validBursts[j/64]|=bit;
                    p->cpuTiming.uploadBytes+=sizeof(*dest);
                }
            }
        }
    }
}

/* Draws one batch's pieces that fall inside area (outside every head when
 * area is NULL), in a timed scope tagged with head (1 + output index). */
static int snow_gpu_record_area(BrookVkQuadPass *p,const struct QuadPlan *plan,const struct SnowPassFrame *frame,
                                const struct SnowBatch *b,const struct QuadRect *area,unsigned head)
{
    struct SnowGpu *s=&p->snow;
    int bound=0,timing=0,changed=0;
    for (unsigned j=0;j<b->clip_count;++j) {
        const struct QuadRect clip=frame->clips[b->clip_start+j];
        for (unsigned i=0;i<plan->regionCount;++i) {
            struct QuadRect pieces[QUAD_PLAN_MAX_PIECES];
            unsigned n=0;
            const struct QuadRect r=quad_rect_intersect(plan->regions[i],clip);
            if (quad_rect_empty(r)) continue;
            if (area) {
                pieces[0]=quad_rect_intersect(r,*area);
                n=!quad_rect_empty(pieces[0]);
            } else {
                pieces[0]=r;n=1;
                /* The remainder is never scanned out; if it fragments past the
                 * piece cap, skip it rather than draw a head's pixels twice. */
                for (unsigned h=0;h<frame->head_count && h<SNOW_HEAD_MAX && n;++h)
                    if (!quad_rect_empty(frame->heads[h]) && !quad_subtract(pieces,&n,frame->heads[h])) n=0;
            }
            for (unsigned k=0;k<n;++k) {
                if (!bound) {
                    timing=quad_chrome_begin_head(p,QUAD_GPU_SNOW,head);
                    vkCmdBindPipeline(p->command,VK_PIPELINE_BIND_POINT_GRAPHICS,s->pipeline[b->kind]);
                    vkCmdBindDescriptorSets(p->command,VK_PIPELINE_BIND_POINT_GRAPHICS,s->layout,0,1,&s->set,0,NULL);
                    vkCmdPushConstants(p->command,s->layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,
                                       0,sizeof(b->push),&b->push);
                    bound=1;
                }
                const struct QuadRect d=pieces[k];
                const VkRect2D scissor={{d.x0,d.y0},{(uint32_t)(d.x1-d.x0),(uint32_t)(d.y1-d.y0)}};
                vkCmdSetScissor(p->command,0,1,&scissor);
                vkCmdDraw(p->command,4,b->count,0,b->first);
                changed=1;
            }
        }
    }
    quad_chrome_end(p,timing);
    return changed;
}

static int snow_gpu_record(BrookVkQuadPass *p,const struct QuadPlan *plan,const struct SnowPassFrame *frame,
                           unsigned *next,unsigned layer)
{
    if (!frame) return 0;
    int changed=0;
    while (*next<frame->batch_count && frame->batches[*next].before_layer<=layer) {
        const struct SnowBatch *b=&frame->batches[(*next)++];
        /* Scissor pieces of one batch are disjoint, so their order is free:
         * draw head by head to time each head's share. */
        for (unsigned h=0;h<frame->head_count && h<SNOW_HEAD_MAX;++h)
            if (!quad_rect_empty(frame->heads[h]))
                changed|=snow_gpu_record_area(p,plan,frame,b,&frame->heads[h],h+1);
        changed|=snow_gpu_record_area(p,plan,frame,b,NULL,0);
    }
    return changed;
}

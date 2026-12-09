/* Included by quad_pass.c: the pointer's nudges for quad.frag (set 3, a
 * uniform block RainNudges; glass_rain.h struct GlassRainNudgeBlock). The
 * glass shader always reads the block, so the glass pipeline binds it on
 * every draw; it holds no events until the renderer sets some. One small
 * host-coherent buffer is enough: an instance owns at most one pending
 * frame, and the block is copied in at submit (rain_nudge_gpu_upload). */
enum { RAIN_NUDGE_BYTES=16+64*16 };

static void rain_nudge_gpu_destroy(BrookVkQuadPass *p)
{
    struct RainNudgeGpu *n=&p->nudge;
    if(n->pool)vkDestroyDescriptorPool(p->device,n->pool,NULL);
    if(n->mapped)vkUnmapMemory(p->device,n->memory);
    if(n->buffer)vkDestroyBuffer(p->device,n->buffer,NULL);
    if(n->memory)vkFreeMemory(p->device,n->memory,NULL);
    if(n->layout)vkDestroyDescriptorSetLayout(p->device,n->layout,NULL);
    *n=(struct RainNudgeGpu){0};
}

/* The set layout first (the pipeline layout needs it), then the block. */
static int rain_nudge_gpu_create(BrookVkQuadPass *p)
{
    struct RainNudgeGpu *n=&p->nudge;
    const VkDescriptorSetLayoutBinding binding={.binding=0,.descriptorType=VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .descriptorCount=1,.stageFlags=VK_SHADER_STAGE_FRAGMENT_BIT};
    const VkDescriptorSetLayoutCreateInfo layout={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount=1,.pBindings=&binding};
    if(vkCreateDescriptorSetLayout(p->device,&layout,NULL,&n->layout)!=VK_SUCCESS){n->layout=VK_NULL_HANDLE;return 0;}
    const VkBufferCreateInfo buffer={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=RAIN_NUDGE_BYTES,
        .usage=VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
    if(vkCreateBuffer(p->device,&buffer,NULL,&n->buffer)!=VK_SUCCESS){n->buffer=VK_NULL_HANDLE;return 0;}
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(p->device,n->buffer,&needs);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(p->physical,&memory);
    const VkMemoryPropertyFlags wanted=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type=UINT32_MAX;
    for(uint32_t i=0;i<memory.memoryTypeCount && type==UINT32_MAX;++i)
        if((needs.memoryTypeBits&(1u<<i)) && (memory.memoryTypes[i].propertyFlags&wanted)==wanted)type=i;
    if(type==UINT32_MAX)return 0;
    const VkMemoryAllocateInfo allocate={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=needs.size,.memoryTypeIndex=type};
    if(vkAllocateMemory(p->device,&allocate,NULL,&n->memory)!=VK_SUCCESS){n->memory=VK_NULL_HANDLE;return 0;}
    void *mapped=NULL;
    if(vkBindBufferMemory(p->device,n->buffer,n->memory,0)!=VK_SUCCESS ||
       vkMapMemory(p->device,n->memory,0,RAIN_NUDGE_BYTES,0,&mapped)!=VK_SUCCESS)return 0;
    n->mapped=mapped;
    memset(n->mapped,0,RAIN_NUDGE_BYTES);
    const VkDescriptorPoolSize size={VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1};
    const VkDescriptorPoolCreateInfo pool={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=1,.poolSizeCount=1,.pPoolSizes=&size};
    if(vkCreateDescriptorPool(p->device,&pool,NULL,&n->pool)!=VK_SUCCESS){n->pool=VK_NULL_HANDLE;return 0;}
    const VkDescriptorSetAllocateInfo set={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool=n->pool,.descriptorSetCount=1,.pSetLayouts=&n->layout};
    if(vkAllocateDescriptorSets(p->device,&set,&n->set)!=VK_SUCCESS){n->set=VK_NULL_HANDLE;return 0;}
    const VkDescriptorBufferInfo block={n->buffer,0,RAIN_NUDGE_BYTES};
    const VkWriteDescriptorSet write={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=n->set,.dstBinding=0,
        .descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,.pBufferInfo=&block};
    vkUpdateDescriptorSets(p->device,1,&write,0,NULL);
    return 1;
}

/* At submit, with no frame pending: the events set for this frame, or none
 * while it does not rain (an old event must not outlive the rain). */
static void rain_nudge_gpu_upload(BrookVkQuadPass *p)
{
    struct RainNudgeGpu *n=&p->nudge;
    if(!n->mapped)return;
    const uint32_t none=0;
    if(p->rainDraw>0.0f)memcpy(n->mapped,n->block,RAIN_NUDGE_BYTES);
    else memcpy(n->mapped,&none,sizeof(none));
}

static void rain_nudge_gpu_bind(BrookVkQuadPass *p)
{
    vkCmdBindDescriptorSets(p->command,VK_PIPELINE_BIND_POINT_GRAPHICS,p->layout,3,1,&p->nudge.set,0,NULL);
}

void brook_vk_quad_pass_set_rain_nudges(BrookVkQuadPass *p,const void *block,size_t bytes)
{
    if(!p)return;
    if(block && bytes==RAIN_NUDGE_BYTES)memcpy(p->nudge.block,block,RAIN_NUDGE_BYTES);
    else memset(p->nudge.block,0,sizeof(p->nudge.block));
}

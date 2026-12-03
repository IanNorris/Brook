#define vkDestroyImage test_vkDestroyImage
#define vkFreeMemory test_vkFreeMemory
#include "quad_pass.c"
#include <assert.h>
#include <errno.h>

static unsigned destroyed,freed;
VKAPI_ATTR void VKAPI_CALL test_vkDestroyImage(VkDevice d,VkImage i,const VkAllocationCallbacks *a){
    (void)d;(void)i;(void)a;++destroyed;
}
VKAPI_ATTR void VKAPI_CALL test_vkFreeMemory(VkDevice d,VkDeviceMemory m,const VkAllocationCallbacks *a){
    (void)d;(void)m;(void)a;++freed;
}

int main(void){
    BrookVkQuadPass p={.optimalOutput=1,.clock=1,.outputPin=-1};
    char path[]="/tmp/brook-shared-cache-XXXXXX";
    int fd=mkstemp(path);assert(fd>=0 && !unlink(path));
    int reader=dup(fd),pin=dup(fd);assert(reader>=0 && pin>=0);
    struct stat id;assert(!fstat(fd,&id));
    const uint64_t modifier=0x300000000606015ull;
    struct BrookVkQuadSource source={{fd,10,32,32,0,32,4096},BROOK_VK_QUAD_SOURCE_SHARED};
    struct QuadImage *entry=&p.cache[0];
    *entry=(struct QuadImage){.dev=id.st_dev,.ino=id.st_ino,.bytes=4096,.width=32,.height=32,
        .strideWords=32,.usage=VK_IMAGE_USAGE_SAMPLED_BIT,.pin=pin,.live=1,.modifier=modifier,
        .image=(VkImage)1,.memory=(VkDeviceMemory)1,.sharedLastUseNs=1};
    p.sharedCacheBytes=entry->bytes;

    assert(image_get(&p,&source,modifier,&id,VK_IMAGE_USAGE_SAMPLED_BIT)==entry);
    assert(!close(fd));
    source.buffer.fd=reader;
    ++p.clock;
    source.buffer.syncFd=42;
    assert(image_get(&p,&source,modifier,&id,VK_IMAGE_USAGE_SAMPLED_BIT)==entry);
    assert(p.stats.sharedHits==2 && p.stats.imports==0 && entry->lastUse==2);
    assert(!image_matches(entry,&source.buffer,modifier+1,&id,VK_IMAGE_USAGE_SAMPLED_BIT,0));
    struct stat other=id;other.st_ino++;
    assert(!image_matches(entry,&source.buffer,modifier,&other,VK_IMAGE_USAGE_SAMPLED_BIT,0));

    brook_vk_quad_pass_trim_shared(&p,entry->sharedLastUseNs+sharedCacheIdleNs-1);
    assert(entry->live && !destroyed);
    p.pending=1;
    brook_vk_quad_pass_trim_shared(&p,UINT64_MAX);
    assert(entry->live && !destroyed);
    p.pending=0;p.uncertain=1;
    brook_vk_quad_pass_trim_shared(&p,UINT64_MAX);
    assert(entry->live && !destroyed);
    p.uncertain=0;
    brook_vk_quad_pass_trim_shared(&p,UINT64_MAX);
    assert(!entry->live && destroyed==1 && freed==1 && !p.sharedCacheBytes);
    assert(fcntl(pin,F_GETFD)==-1 && errno==EBADF);
    assert(fcntl(reader,F_GETFD)!=-1 && !close(reader));
    puts("QUAD_SHARED_IMPORT_LIFETIME_PASS");
}

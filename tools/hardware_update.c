/* Opt-in maintenance uploader. Writes only to fixed legacy files or to
 * managed Dell catalog paths under the guarded ESP. No bootloader writes or
 * automatic reset. Bulk bytes use a separate authenticated connection. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#ifdef BROOK_UPDATE_SYSTEM
#include <sys/statfs.h>
#include <sys/ioctl.h>
#endif
#include <unistd.h>
#include "../src/shared/brook_system_esp.h"
#include "../src/shared/update/payload.h"
#include "../src/shared/update/executable.h"
#include "../src/shared/update/boot_compression_magic.h"
#include "../src/shared/update/dell_slot_route.h"
#include "dell_loader_capacity.h"
#ifdef BROOK_BRIDGE_V3
#include "bridge_v3_posix.h"
static BridgeV3Posix transport;
static uint64_t data_deadline;
#endif
enum { SelectFile=6, RouteFile=9 };
static const char* names[]={"A/KERNEL.ELF","A/INITRD.IMG","B/KERNEL.ELF","B/INITRD.IMG",
    "C/KERNEL.ELF","C/INITRD.IMG","SELECT0.BIN","SELECT1.BIN","SELECT2.BIN","ROUTE0.BIN","ROUTE1.BIN"};
static unsigned selector_count=2;
static int directory=-1;
#ifdef BROOK_UPDATE_SYSTEM
static int system_esp=-1;
#endif
static unsigned mutated;
static int open_existing_capacity(unsigned index, size_t* capacity) {
    int fd=openat(directory,names[index],O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)return -1;
    struct stat st;
    const int kernel=index<SelectFile && !(index%2);
    const size_t want=kernel ? BROOK_UPDATE_KERNEL_MAX : index<SelectFile ? BROOK_UPDATE_INITRD_MAX : 128;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_nlink!=1||
       ((uint64_t)st.st_size!=want && !(kernel && st.st_size==BROOK_UPDATE_LEGACY_KERNEL_MAX))) {
        close(fd);errno=EINVAL;return -1;
    }
    if(capacity)*capacity=(size_t)st.st_size;
    return fd;
}
static int open_existing(unsigned index) {
    return open_existing_capacity(index,NULL);
}
static size_t slot_kernel_capacity(unsigned slot) {
    size_t capacity=0;
    int fd=open_existing_capacity(slot*2,&capacity);
    if(fd<0||close(fd))return 0;
    if(capacity==BROOK_UPDATE_LEGACY_KERNEL_MAX)return capacity;
#if defined(BROOK_UPDATE_SYSTEM) && !defined(BROOK_UPDATE_TEST)
    return dell_loader_kernel_16m(system_esp,1) ? capacity : 0;
#elif defined(BROOK_UPDATE_TEST)
    return dell_loader_kernel_16m(directory,0) ? capacity : 0;
#else
    int root=openat(directory,"..",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(root<0)return 0;
    const int supported=dell_loader_kernel_16m(root,0);
    if(close(root))return 0;
    return supported ? capacity : 0;
#endif
}
static int file_read(int fd,uint8_t* p,size_t n) {
    while(n){ssize_t got=read(fd,p,n);if(got<0&&errno==EINTR)continue;if(got<=0)return -1;p+=got;n-=(size_t)got;}return 0;
}
static int hash_file(unsigned index,size_t length,uint8_t out[32],int* compressed) {
    int fd=open_existing(index);if(fd<0)return -1;
    BrookSha256 hash;BrookShaInit(&hash);uint8_t chunk[4096];int result=0;
    int first=1;
    while(length){
        size_t n=length<sizeof(chunk)?length:sizeof(chunk);
        if(file_read(fd,chunk,n)){result=-1;break;}
        if(first){*compressed=BrookBootCompressed(chunk,n);first=0;}
        BrookShaAdd(&hash,chunk,n);length-=n;
    }
    if(close(fd))result=-1;
    if(!result)BrookShaFinish(&hash,out);
    return result;
}
static int pair_valid(const uint8_t* record,int verified_running) {
    if(!BrookUpdateRecordValid(record))return 0;
    unsigned slot=BrookUpdateGet32(record+16);uint8_t h[32];
    size_t kernel_size=(size_t)BrookUpdateGet64(record+24);
    #ifdef BROOK_UPDATE_TEST
    const char* failure=getenv("BROOK_UPDATE_TEST_FAILURE");
    if(slot==1&&failure&&!strcmp(failure,"alloc")){errno=ENOMEM;return -1;}
#endif
    uint8_t* kernel=malloc(kernel_size);if(!kernel)return -1;
    int fd=open_existing(slot*2);int valid=0;
    if(fd<0){free(kernel);return -1;}
    int io=file_read(fd,kernel,kernel_size);
#ifdef BROOK_UPDATE_TEST
    if(slot==1&&failure&&!strcmp(failure,"read"))io=-1;
#endif
    if(close(fd))io=-1;
    if(io){free(kernel);return -1;}
    valid=BrookUpdateExecutable(kernel,kernel_size) ||
        (verified_running && BrookBootCompressed(kernel,kernel_size));
    if(valid)BrookUpdateHash(kernel,kernel_size,h);
    free(kernel);if(!valid)return 0;
    if(!BrookUpdateEqual(h,record+40,32))return 0;
    int initrd_compressed=0;
    if(hash_file(slot*2+1,(size_t)BrookUpdateGet64(record+32),h,&initrd_compressed))return -1;
    return (verified_running || !initrd_compressed) && BrookUpdateEqual(h,record+72,32);
}
static int read_records(uint8_t record[3][128]) {
    for(unsigned i=0;i<selector_count;i++) {
        int fd=open_existing(SelectFile+i);if(fd<0)return -1;
        int result=file_read(fd,record[i],128);if(close(fd))result=-1;if(result)return -1;
    }
    return 0;
}
static int selectors_unchanged(const uint8_t before[3][128]) {
    uint8_t now[3][128];
    return !read_records(now) && BrookUpdateEqual((const uint8_t*)before,(const uint8_t*)now,selector_count*sizeof(now[0]));
}

#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
static int load_boot_slot(struct BrookSystemEspBootSlot* slot) {
    memset(slot,0,sizeof(*slot));
#ifdef BROOK_UPDATE_TEST
    const char* fixture=getenv("BROOK_UPDATE_TEST_BOOT_SLOT");
    if(!fixture){errno=ENOTTY;return -1;}
    int fd=open(fixture,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)return -1;
    uint8_t extra;
    int ok=!file_read(fd,(uint8_t*)slot,sizeof(*slot))&&read(fd,&extra,1)==0;
    if(close(fd))ok=0;
    if(!ok){errno=EINVAL;return -1;}
    return 0;
#else
    return ioctl(system_esp,BROOK_IOCTL_GET_SYSTEM_ESP_BOOT_SLOT,slot);
#endif
}

static int journal_absent(void) {
    struct stat st;
#ifdef BROOK_UPDATE_TEST
    const int result=fstatat(directory,"BOOTSTAT.BIN",&st,AT_SYMLINK_NOFOLLOW);
#else
    const int result=fstatat(system_esp,"RECOVERY/BOOTSTAT.BIN",&st,AT_SYMLINK_NOFOLLOW);
#endif
    return result<0 && errno==ENOENT;
}
#endif

// 0: verified live A/B selector, 1: a proven non-slot or legacy boot, -1:
// missing/stale data on a tracked installation. Never guess a victim there.
static int running_selector(const uint8_t records[3][128],int* active) {
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    struct BrookSystemEspBootSlot boot;
    if(load_boot_slot(&boot))return errno==ENOTTY && journal_absent()?1:-1;
    uint8_t empty[32]={0};
    int digest_is_zero=BrookUpdateEqual(boot.selector_digest,empty,sizeof(empty));
    if(boot.version!=BROOK_ESP_BOOT_SLOT_VERSION || boot.reserved)return -1;
    if(boot.mode==BROOK_ESP_BOOT_SLOT_UNTRACKED || boot.mode==BROOK_ESP_BOOT_SLOT_RECOVERY) {
        if(boot.generation || boot.slot || !digest_is_zero)return -1;
        return boot.mode==BROOK_ESP_BOOT_SLOT_RECOVERY || journal_absent()?1:-1;
    }
    if(boot.mode!=BROOK_ESP_BOOT_SLOT_VERIFIED || !boot.generation || boot.slot>=selector_count || digest_is_zero)return -1;
    for(unsigned i=0;i<selector_count;++i) {
        const uint8_t* record=records[i];
        if(!BrookUpdateRecordValid(record) || BrookUpdateGet64(record+8)!=boot.generation ||
           BrookUpdateGet32(record+16)!=boot.slot)continue;
        uint8_t hash[32];
        BrookUpdateHash(record,128,hash);
        if(!BrookUpdateEqual(hash,boot.selector_digest,sizeof(hash)))continue;
        // The loader already authenticated and expanded this exact selector.
        // Keep that slot active only if both stored payload hashes still match.
        if(pair_valid(record,1)!=1)return -1;
        *active=(int)i;
        return 0;
    }
    return -1;
#else
    (void)records;
    (void)active;
    return 1; // The USB updater never writes the boot-admitted system ESP.
#endif
}
static int write_file(unsigned index,const uint8_t* bytes,size_t length) {
    size_t capacity=0;
    int fd=open_existing_capacity(index,&capacity);if(fd<0)return -1;
    if(length>capacity){close(fd);return -1;}
    int result=0;mutated=1;
#ifdef BROOK_UPDATE_TEST
    const char* failure=getenv("BROOK_UPDATE_TEST_FAILURE");
    if(index>=SelectFile && failure && !strcmp(failure,"selector-short")){
        if(write(fd,bytes,32)==32)(void)fsync(fd);
        close(fd);return -1;
    }
#endif
    while(length) {
        size_t chunk=length>4096?4096:length;ssize_t n=write(fd,bytes,chunk);
        if(n<0&&errno==EINTR)continue;
        if(n<=0){result=-1;break;}
        bytes+=n;length-=(size_t)n;
    }
    if(!result&&fsync(fd))result=-1;
#ifdef BROOK_UPDATE_TEST
    if(index>=SelectFile && failure && !strcmp(failure,"selector-fsync"))result=-1;
#endif
    if(close(fd))result=-1;
    return result;
}
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
struct ThirdSlots {
    uint8_t route[2][128];
    unsigned order[3], count, preferred;
    int newestRoute, active, pinned;
    uint8_t confirmed[3];
};

static int read_named(unsigned index,uint8_t record[128]) {
    int fd=open_existing(index);if(fd<0)return -1;
    const int status=file_read(fd,record,128);
    return close(fd)?-1:status;
}
static int read_route(uint8_t route[2][128]) {
    return read_named(RouteFile,route[0]) || read_named(RouteFile+1,route[1]);
}

static int read_health(const char* name,uint8_t health[1024]) {
#ifdef BROOK_UPDATE_TEST
    int recovery=directory;
#else
    int recovery=openat(system_esp,"RECOVERY",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(recovery<0)return -1;
    if(ioctl(recovery,BROOK_IOCTL_VERIFY_SYSTEM_ESP_MEMBER,0)) {close(recovery);return -1;}
#endif
    int fd=openat(recovery,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
#ifndef BROOK_UPDATE_TEST
    close(recovery);
#endif
    if(fd<0)return -1;
    struct stat st;
    const int status=fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size!=1024||file_read(fd,health,1024);
    return close(fd)||status?-1:0;
}

/* Decode only the parts used here. The kernel validates this exact A/B or
 * C journal against the boot-admitted disk before control can write. */
static const uint8_t* recent_health(const uint8_t raw[1024],const uint8_t* disk) {
    const uint8_t* best=NULL;
    for(unsigned i=0;i<2;++i) {
        const uint8_t* p=raw+i*512;
        if(memcmp(p,"BRKSLT01",8)||!BrookUpdateGet64(p+8)||
           BrookUpdateGet32(p+508)!=BrookUpdateCrc(p,508))continue;
        if(disk&&!BrookUpdateEqual(disk,p+16,32))return NULL;
        if(best&&BrookUpdateGet64(p+8)==BrookUpdateGet64(best+8))return NULL;
        if(!best||BrookUpdateGet64(p+8)>BrookUpdateGet64(best+8))best=p;
    }
    return best;
}

static int third_slots(const uint8_t records[3][128],struct ThirdSlots* slots) {
    memset(slots,0,sizeof(*slots));
    slots->pinned=-1;slots->active=-1;
    const int count=BrookUpdateOrder(records,3,slots->order);
    if(count<=0||read_route(slots->route))return -1;
    slots->count=(unsigned)count;
    slots->newestRoute=BrookDellRouteNewest(slots->route[0],slots->route[1]);
    if(slots->newestRoute==-2)return -1;
    const uint8_t* route=slots->newestRoute>=0?slots->route[slots->newestRoute]:NULL;
    slots->preferred=(unsigned)BrookDellRoutePreference(records,slots->order,slots->count,route);
    if(route && BrookDellHasDigest(route+56)) {
        slots->pinned=BrookDellRouteIndex(records,slots->order,slots->count,route+56);
        if(slots->pinned<0)return -1;
    }
    if(running_selector(records,&slots->active)!=0)return -1;
    uint8_t h_ab[1024],h_c[1024];
    if(read_health("BOOTSTAT.BIN",h_ab)||read_health("BOOTST3.BIN",h_c))return -1;
    const uint8_t* a=recent_health(h_ab,NULL);
    const uint8_t* c=recent_health(h_c,a?a+16:NULL);
    if(!a)return -1;
#ifndef BROOK_UPDATE_TEST
    if(ioctl(system_esp,BROOK_IOCTL_CHECK_SYSTEM_ESP_GUARD_IDENTITY,a+16)!=BROOK_ESP_GUARD_PINNED_SLOT_HEALTH)
        return -1;
#endif
    if(!c)for(unsigned i=0;i<sizeof(h_c);++i)if(h_c[i])return -1;
    for(unsigned i=0;i<slots->count;++i) {
        const uint8_t* record=records[slots->order[i]];
        const unsigned slot=BrookUpdateGet32(record+16);
        const uint8_t* p=slot==2?c:a;
        if(!p)continue;
        p+=48+(slot==2?0:slot)*48;
        uint8_t digest[32];BrookUpdateHash(record,128,digest);
        slots->confirmed[slot]=BrookUpdateGet64(p)==BrookUpdateGet64(record+8) &&
            BrookUpdateEqual(p+8,digest,32) && !BrookUpdateGet32(p+40) && !BrookUpdateGet32(p+44);
    }
    return 0;
}

static int routes_unchanged(const struct ThirdSlots* slots) {
    uint8_t route[2][128];
    return !read_route(route) && BrookUpdateEqual((const uint8_t*)slots->route,(const uint8_t*)route,sizeof(route));
}

static int third_victim(const uint8_t records[3][128],const struct ThirdSlots* slots,
                        unsigned* victim,unsigned* selector) {
    const unsigned active=BrookUpdateGet32(records[slots->active]+16);
    if(!slots->confirmed[active])return -1;
    const unsigned pin=slots->pinned<0?3:BrookUpdateGet32(records[slots->order[slots->pinned]]+16);
    unsigned alive=0,selected=3;
    for(unsigned i=0;i<slots->count;++i)alive|=1u<<BrookUpdateGet32(records[slots->order[i]]+16);
    for(unsigned i=0;i<3;++i)if(!(alive&(1u<<i))) {selected=i;break;}
    if(selected==3) {
        // Preserve the running and pinned pairs. Evict an unconfirmed
        // candidate before considering the least-recent confirmed pair.
        for(unsigned i=slots->count;i>0;--i) {
            const unsigned slot=BrookUpdateGet32(records[slots->order[i-1]]+16);
            if(slot==active||slot==pin)continue;
            if(selected==3)selected=slot;
            if(!slots->confirmed[slot]) {selected=slot;break;}
        }
    }
    if(selected==3)return -1;
    for(unsigned i=0;i<3;++i) {
        int keep=0;
        for(unsigned j=0;j<slots->count;++j)
            if(slots->order[j]==i&&BrookUpdateGet32(records[i]+16)!=selected)keep=1;
        if(!keep&&(int)i!=slots->active){*victim=selected;*selector=i;return 0;}
    }
    return -1;
}

static int third_control(const char* action,const char* name) {
    uint8_t records[3][128];
    struct ThirdSlots slots;
    if(selector_count!=3||read_records(records)||third_slots(records,&slots))return 31;
    if(!strcmp(action,"list")) {
        struct statvfs space;
        if(fstatvfs(directory,&space)||!space.f_frsize||space.f_bavail>UINT64_MAX/space.f_frsize)return 32;
        printf("{\"free_bytes\":%" PRIu64 ",\"slots\":[",(uint64_t)space.f_bavail*space.f_frsize);
        for(unsigned i=0;i<3;++i) {
            int rank=-1;
            for(unsigned j=0;j<slots.count;++j)
                if(BrookUpdateGet32(records[slots.order[j]]+16)==i)rank=(int)j;
            printf("%s{\"slot\":\"%c\",\"generation\":%" PRIu64 ",\"confirmed\":%s,\"running\":%s,"
                   "\"preferred\":%s,\"pinned\":%s}",i?",":"",(int)('A'+i),
                   rank<0?0:BrookUpdateGet64(records[slots.order[rank]]+8),
                   slots.confirmed[i]?"true":"false",BrookUpdateGet32(records[slots.active]+16)==i?"true":"false",
                   rank==(int)slots.preferred?"true":"false",rank>=0&&rank==slots.pinned?"true":"false");
        }
        puts("]}");return 0;
    }

    const int pin=!strcmp(action,"pin");
    const int unpin=!strcmp(action,"unpin");
    const int rollback=!strcmp(action,"rollback");
    if(!pin&&!unpin&&!rollback&&strcmp(action,"promote"))return 2;
    int rank=-1;
    if(!unpin) {
        if(!rollback&&(!name||name[0]<'A'||name[0]>'C'||name[1]))return 2;
        for(unsigned i=0;i<slots.count;++i) {
            const unsigned slot=BrookUpdateGet32(records[slots.order[i]]+16);
            if(!slots.confirmed[slot]||(!rollback&&slot!=(unsigned)(name[0]-'A')))continue;
            const int valid=pair_valid(records[slots.order[i]],1);
            if(valid<0)return 33; // Ambiguous I/O failure, not a known bad pair.
            if(valid) {rank=(int)i;break;}
        }
        if(rank<0)return 33;
    }
    uint8_t next[128]={0},digest[32]={0};
    const uint8_t* current=slots.newestRoute<0?NULL:slots.route[slots.newestRoute];
    if(current)memcpy(next,current,sizeof(next));
    uint64_t sequence=current?BrookUpdateGet64(current+8):0;
    if(sequence==UINT64_MAX)return 34;
    if(rank>=0)BrookUpdateHash(records[slots.order[rank]],128,digest);
    if(pin||unpin)memcpy(next+56,digest,32);
    else {
        BrookUpdatePut64(next+16,BrookUpdateGet64(records[slots.order[0]]+8));
        memcpy(next+24,digest,32);
    }
    memcpy(next,"BRKDLR01",8);BrookUpdatePut64(next+8,sequence+1);
    BrookUpdatePut32(next+124,BrookUpdateCrc(next,124));
    const unsigned index=RouteFile+(slots.newestRoute==0);
    uint8_t readback[128];
    if(!selectors_unchanged(records)||!routes_unchanged(&slots)||
       write_file(index,next,128)||read_named(index,readback)||!BrookUpdateEqual(next,readback,128))return 35;
    const int reboot=!pin&&!unpin&&(int)slots.order[rank]!=slots.active;
    printf("{\"state\":\"%s\",\"restart_required\":%s}\n",action,reboot?"true":"false");
    return 0;
}
#endif

static int network_bytes(int fd,uint8_t* p,size_t n) {
#ifdef BROOK_BRIDGE_V3
    return fd == transport.fd ? BridgeV3PosixRead(&transport,p,n,data_deadline) : -1;
#else
    while(n) {
        struct pollfd wait={fd,POLLIN,0};int ready;
        do{ready=poll(&wait,1,15000);}while(ready<0&&errno==EINTR);
        if(ready<=0)return -1;
        ssize_t got=recv(fd,p,n,0);if(got<0&&errno==EINTR)continue;
        if(got<=0)return -1;
        p+=got;n-=(size_t)got;
    }
    return 0;
#endif
}
static int reply(int fd,const char* text) {
#ifdef BROOK_BRIDGE_V3
    return fd == transport.fd ? BridgeV3PosixWrite(&transport,text,strlen(text),data_deadline) : -1;
#else
    size_t left=strlen(text);
    while(left){ssize_t n=send(fd,text,left,MSG_NOSIGNAL);if(n<0&&errno==EINTR)continue;if(n<=0)return -1;text+=n;left-=(size_t)n;}return 0;
#endif
}
static int authorize_activation(int fd) {
    uint8_t command[8];
    if(network_bytes(fd,command,sizeof(command))||memcmp(command,"ACTIVATE",8))return 0;
#ifdef BROOK_BRIDGE_V3
    return !BridgeV3PosixRequireEnd(&transport,data_deadline);
#else
    return 1;
#endif
}
static int hex32(const char* p) {
    if(strlen(p)!=32)return 0;
    for(unsigned i=0;i<32;i++)if(!((p[i]>='0'&&p[i]<='9')||(p[i]>='a'&&p[i]<='f')))return 0;
    return 1;
}
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
#include "dell_boot_catalog.h"
#endif

static int serve(int client,const char* key,const char* boot,const char* transaction) {
    uint8_t header[104];
#ifdef BROOK_BRIDGE_V3
    static const uint8_t no_key[32]={0};
    (void)key;
    key=(const char*)no_key;
#endif
    if(network_bytes(client,header,sizeof(header))||
       (memcmp(header,"BRUPLOAD",8)&&memcmp(header,"BRPROMOT",8))||
       !BrookUpdateEqual(header+8,(const uint8_t*)key,32)||
       !BrookUpdateEqual(header+40,(const uint8_t*)boot,32)||
       !BrookUpdateEqual(header+72,(const uint8_t*)transaction,32))return 10;
    int promote=!memcmp(header,"BRPROMOT",8);
#ifdef BROOK_BRIDGE_V3
    if(transport.operation!=(promote?2:1))return 10;
#endif
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    if(dell_catalog_root>=0 && dell_catalog.index>=0)
        return promote ? 31 : catalog_serve(client,transaction);
#endif
    uint8_t records[3][128]={{0}};if(read_records(records))return 11;
    int newest=BrookUpdateNewest(records[0],records[1]);if(newest<0&&selector_count==2)return 12;
    unsigned slot=0,selector=0;
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    struct ThirdSlots online;
    if(selector_count==3) {
        if(promote || third_slots(records,&online) || third_victim(records,&online,&slot,&selector))return 31;
        newest=(int)online.order[0];
    }
#endif
    int active=-1;
    if(selector_count==2)
        for(unsigned i=0;i<2;++i)
            if(BrookUpdateRecordValid(records[i])&&BrookUpdateGet32(records[i]+16)>1)return 12;
    const int running=running_selector(records,&active);
    if(running<0)return 29;
    if(running) {
        for(unsigned attempt=0;attempt<2;attempt++){
            int candidate=attempt?1-newest:newest;
            int eligibility=pair_valid(records[candidate],0);
            if(eligibility<0)return 27; // Ambiguous media/resource failure: never pick a victim slot.
            if(eligibility==1){active=candidate;break;}
        }
        if(active<0)return 13;
    }
    uint64_t generation=BrookUpdateGet64(records[newest]+8);
    if(generation==UINT64_MAX)return 14;
    generation++;
    if(promote){
        /* Promote only a separately recorded, verified older pair. Keep its
         * existing selector untouched until the new selector is durable. */
        unsigned older=1-(unsigned)newest;
        if((running && active!=newest) || pair_valid(records[older],0)!=1 ||
           BrookUpdateGet32(records[older]+16)==BrookUpdateGet32(records[newest]+16))return 28;
        uint8_t expected[128];memcpy(expected,records[older],sizeof(expected));
        BrookUpdatePut64(expected+8,generation);BrookUpdatePut32(expected+124,BrookUpdateCrc(expected,124));
        char plan[160];snprintf(plan,sizeof(plan),"{\"state\":\"promote_ready\",\"generation\":%" PRIu64 ",\"slot\":%u,\"selector\":%u}\n",
                                generation,BrookUpdateGet32(expected+16),(unsigned)newest);
        if(reply(client,plan))return 15;
        uint8_t incoming[128];
        if(network_bytes(client,incoming,sizeof(incoming))||!BrookUpdateEqual(incoming,expected,sizeof(expected)))return 16;
        if(reply(client,"{\"state\":\"staged\",\"storage_modified\":false}\n"))return 21;
        if(!authorize_activation(client))return 22;
        if(!selectors_unchanged(records))return 30;
        if(write_file(SelectFile+(unsigned)newest,expected,sizeof(expected)))return 25;
        if(read_records(records)||!BrookUpdateEqual(records[newest],expected,sizeof(expected))||pair_valid(expected,0)!=1)return 26;
        printf("HWUPDATE_PROMOTED generation=%" PRIu64 " slot=%u transaction=%s reboot_required=1\n",
               generation,BrookUpdateGet32(expected+16),transaction);fflush(stdout);
        snprintf(plan,sizeof(plan),"{\"state\":\"promoted\",\"generation\":%" PRIu64 ",\"slot\":%u,\"reboot_required\":true}\n",
                 generation,BrookUpdateGet32(expected+16));
        (void)reply(client,plan);return 0;
    }
    if(selector_count==2) {
        slot=1-BrookUpdateGet32(records[active]+16);
        selector=1-(unsigned)active;
    }
    const size_t capacity=slot_kernel_capacity(slot);
    if(!capacity)return 32;
    char plan[160];
    if(capacity==BROOK_UPDATE_LEGACY_KERNEL_MAX)
        snprintf(plan,sizeof(plan),"{\"state\":\"ready\",\"generation\":%" PRIu64
                 ",\"slot\":%u,\"selector\":%u}\n",generation,slot,selector);
    else
        snprintf(plan,sizeof(plan),"{\"state\":\"ready\",\"generation\":%" PRIu64
                 ",\"slot\":%u,\"selector\":%u,\"kernel_max\":%zu}\n",generation,slot,selector,capacity);
    if(reply(client,plan))return 15;
    uint8_t incoming[128];
    if(network_bytes(client,incoming,128)||!BrookUpdateRecordValid(incoming)||
       BrookUpdateGet64(incoming+8)!=generation||BrookUpdateGet32(incoming+16)!=slot)return 16;
    size_t kb=(size_t)BrookUpdateGet64(incoming+24),ib=(size_t)BrookUpdateGet64(incoming+32);
    if(kb>capacity)return 16;
    uint8_t* kernel=malloc(kb);uint8_t* initrd=malloc(ib);
    if(!kernel||!initrd){free(kernel);free(initrd);return 17;}
    int result=0;uint8_t h[32];
    if(network_bytes(client,kernel,kb)||network_bytes(client,initrd,ib)){result=18;goto done;}
    BrookUpdateHash(kernel,kb,h);if(!BrookUpdateEqual(h,incoming+40,32)){result=19;goto done;}
    BrookUpdateHash(initrd,ib,h);if(!BrookUpdateEqual(h,incoming+72,32)){result=19;goto done;}
    if(!BrookUpdateExecutable(kernel,kb)||BrookBootCompressed(initrd,ib)||
       initrd[510]!=0x55||initrd[511]!=0xaa){result=20;goto done;}
    if(reply(client,"{\"state\":\"staged\",\"storage_modified\":false}\n")){result=21;goto done;}
    if(!authorize_activation(client)){result=22;goto done;}
    if(!selectors_unchanged(records)){result=30;goto done;}
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    if(selector_count==3&&!routes_unchanged(&online)){result=30;goto done;}
#endif
    // Only the inactive pair is modified, and selection is published last.
    if(write_file(slot*2,kernel,kb)||write_file(slot*2+1,initrd,ib)){result=23;goto done;}
    if(pair_valid(incoming,0)!=1){result=24;goto done;}
    if(write_file(SelectFile+selector,incoming,128)){result=25;goto done;}
    // Reopen O_RDWR obtains a new FIL and bypasses FAT's whole-file RO cache.
    // Firmware independently rehashes both files before the next kernel load.
    if(read_records(records)||!BrookUpdateEqual(records[selector],incoming,128)){result=26;goto done;}
    printf("HWUPDATE_ACTIVATED generation=%" PRIu64 " slot=%u transaction=%s reboot_required=1\n",generation,slot,transaction);fflush(stdout);
    snprintf(plan,sizeof(plan),"{\"state\":\"activated\",\"generation\":%" PRIu64 ",\"slot\":%u,\"reboot_required\":true}\n",generation,slot);
    // The job receipt is authoritative if the connection disappears here.
    (void)reply(client,plan);
done:
    free(kernel);free(initrd);return result;
}
int main(int argc,char** argv) {
#if defined(BROOK_UPDATE_SYSTEM)
    if(argc==2 && !strcmp(argv[1],"--caps")) {
        return puts("HWUPDATE_CAPS slot_aware=1 three_slots=1 boot_catalog=1") < 0 ? 3 : 0;
    }
#endif
    int control=0, require_third=0;
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    control=(argc==3||argc==4)&&!strcmp(argv[1],"--slots");
    const int catalog_command=(argc>=3&&argc<=5)&&!strcmp(argv[1],"--catalog");
    const int catalog_upload=argc==8&&!strcmp(argv[3],"--require-catalog");
    control|=catalog_command;
    if(catalog_upload &&
       (!catalog_copy_text(dell_catalog_metadata.name,sizeof(dell_catalog_metadata.name),argv[4],0) ||
        !catalog_copy_text(dell_catalog_metadata.tag,sizeof(dell_catalog_metadata.tag),argv[5],1) ||
        !catalog_copy_text(dell_catalog_metadata.commit,sizeof(dell_catalog_metadata.commit),argv[6],1) ||
        !catalog_decimal(argv[7],&dell_catalog_metadata.buildTime)))return 2;
#endif
    int arguments=argc==3;
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    // Host workflows pass this last argument for system updates. An older
    // receiver rejects it before listening, even on an older fallback pair.
    require_third=argc==4&&!strcmp(argv[3],"--require-three-slots");
    arguments|=catalog_upload||require_third||(argc==4&&!strcmp(argv[3],"--require-slot-aware"));
#endif
    if(!control&&(!arguments||!hex32(argv[1])||!hex32(argv[2]))){
        fputs("usage: HWUPDATE.ELF BOOT_ID32 TRANSACTION_ID32 [--require-slot-aware]\n",stderr);return 2;
    }
#if defined(BROOK_UPDATE_SYSTEM) && !defined(BROOK_UPDATE_TEST)
    if(geteuid()!=0)return 3;
#endif
    const char* keypath="/etc/hardware-update-key";
#if !defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    const char* root="/media/usb/UPDATES";
#endif
    const char* marker="/etc/hardware-maintenance";const char* lock=BROOK_SYSTEM_UPDATE_LOCK;unsigned port=1235;
#ifdef BROOK_UPDATE_TEST
    root=getenv("BROOK_UPDATE_TEST_ROOT");keypath=getenv("BROOK_UPDATE_TEST_KEY");marker=keypath;lock=getenv("BROOK_UPDATE_TEST_LOCK");port=(unsigned)atoi(getenv("BROOK_UPDATE_TEST_PORT"));
    if(!root||!keypath||!lock||!port)return 2;
#endif
    int check=open(marker,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);if(check<0)return 3;close(check);
    int fd;
    char key[33]={0};
#ifdef BROOK_BRIDGE_V3
    (void)keypath;
#else
    fd=open(keypath,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)return 3;
    int read_error=file_read(fd,(uint8_t*)key,32);char extra;ssize_t tail=read(fd,&extra,1);int close_error=close(fd);
    if(read_error||tail!=0||close_error||!hex32(key))return 3;
#endif
    fd=open(lock,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);if(fd<0)return 4;
    if(close(fd))return 4;
    int listener=-1,client=-1,result=5;
#if defined(BROOK_UPDATE_SYSTEM) && !defined(BROOK_UPDATE_TEST)
    /* Open UPDATES from the verified root whose boot slot the ioctl reports.
     * Refuse a RAM placeholder, foreign mount or over-mounted UPDATES. */
    system_esp=open("/media/system",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(system_esp<0 || ioctl(system_esp,BROOK_IOCTL_VERIFY_SYSTEM_ESP_ROOT,0))goto done;
    directory=openat(system_esp,"UPDATES",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(directory<0 || ioctl(directory,BROOK_IOCTL_VERIFY_SYSTEM_ESP_MEMBER,0))goto done;
    struct stat st,parent,root_stat;struct statfs fs;
    int selector=open("/etc/ahci-boot-volume",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    int target=open("/etc/ahci-write-target",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(selector<0 || target<0 || fstat(directory,&st) || fstat(system_esp,&root_stat) ||
       stat("/media",&parent) || fstatfs(directory,&fs) || st.st_dev!=root_stat.st_dev ||
       st.st_dev==parent.st_dev || (uint64_t)fs.f_type!=0x4d44) {
        if(selector>=0)close(selector);
        if(target>=0)close(target);
        goto done;
    }
    close(selector);close(target);
#else
    directory=open(root,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(directory<0)goto done;
#endif
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    {
#ifdef BROOK_UPDATE_TEST
        const char* fixture_root=getenv("BROOK_UPDATE_TEST_CATALOG_ROOT");
        dell_catalog_root=fixture_root?
            open(fixture_root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC):directory;
        if(dell_catalog_root<0)goto done;
#else
        dell_catalog_root=system_esp;
#endif
        const int catalog_state=BrookBootStoreOpen(dell_catalog_root,BROOK_BOOT_CATALOG_DELL,&dell_catalog);
        if(catalog_state<0){result=45;goto done;}
        if(!catalog_state && !catalog_upload && !catalog_command){result=45;goto done;}
        if(catalog_state && catalog_upload){result=45;goto done;}
        if(catalog_command && strcmp(argv[2],"migrate")) {
            result=catalog_control(argc,argv);
            goto done;
        }
        if(!catalog_state && catalog_upload)goto start_listener;
        struct stat info;
        if(!fstatat(directory,"SELECT2.BIN",&info,AT_SYMLINK_NOFOLLOW)) {
            if(!S_ISREG(info.st_mode)||info.st_size!=128)goto done;
#ifndef BROOK_UPDATE_TEST
            for(unsigned i=0;i<3;++i) {
                char leaf[2]={(char)('A'+i),0};
                const int child=openat(directory,leaf,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
                if(child<0)goto done;
                const int verified=ioctl(child,BROOK_IOCTL_VERIFY_SYSTEM_ESP_MEMBER,0);
                if(close(child)||verified)goto done;
            }
#endif
            selector_count=3;
        } else if(errno!=ENOENT)goto done;
        if(require_third&&selector_count!=3){result=31;goto done;}
        if(catalog_command) {
            result=catalog_control(argc,argv);
            goto done;
        }
        if(control) {
            const int needsName=!strcmp(argv[2],"pin")||!strcmp(argv[2],"promote");
            if(needsName!=(argc==4)){result=2;goto done;}
            result=third_control(argv[2],argc==4?argv[3]:NULL);
            goto done;
        }
    }
start_listener:
#endif
    (void)require_third;
#ifdef BROOK_BRIDGE_V3
    if(BridgeV3PosixClaim(&transport,BrookBridgeV3Update)){result=10;goto done;}
#endif
    listener=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);if(listener<0)goto done;
    int reuse=1;if(setsockopt(listener,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse)))goto done;
    struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons((uint16_t)port),.sin_addr={.s_addr=htonl(INADDR_ANY)}};
    if(bind(listener,(struct sockaddr*)&address,sizeof(address))||listen(listener,1))goto done;
    puts("HWUPDATE_LISTENING port=1235 maintenance_only=1");fflush(stdout);
#ifdef BROOK_BRIDGE_V3_PAIRING_RECEIVER
    client=BridgeV3PosixAwaitConnection(&transport,listener,BridgeV3PosixDeadline(60000));
    if(client<0){result=6;goto done;}
#else
    struct pollfd wait={listener,POLLIN,0};if(poll(&wait,1,60000)<=0){result=6;goto done;}
    client=accept(listener,NULL,NULL);if(client<0){result=7;goto done;}
#endif
#ifdef BROOK_BRIDGE_V3
    if(BridgeV3PosixAccept(&transport,client,BrookBridgeV3Update,(1u<<1)|(1u<<2),argv[1],argv[2])) {
        fputs("HWUPDATE_AUTH_REFUSED version=3\n",stderr);result=10;goto done;
    }
    data_deadline=BridgeV3PosixDeadline(600000);
#endif
    result=serve(client,key,argv[1],argv[2]);
#ifdef BROOK_BRIDGE_V3
    const int staged_only=result==22 && transport.peer_end && !transport.failed;
    if(result && !staged_only){char error[80];snprintf(error,sizeof(error),"{\"state\":\"failed\",\"code\":%d}\n",result);(void)reply(client,error);}
    (void)BridgeV3PosixReplyEnd(&transport,data_deadline);
#else
    if(result){char error[80];snprintf(error,sizeof(error),"{\"state\":\"failed\",\"code\":%d}\n",result);(void)reply(client,error);}
#endif
done:
#ifdef BROOK_BRIDGE_V3
    BridgeV3PosixClear(&transport);
#endif
    if(client>=0)close(client);
    if(listener>=0)close(listener);
#if defined(BROOK_UPDATE_SYSTEM) || defined(BROOK_UPDATE_TEST)
    if(dell_catalog_root>=0)BrookBootStoreClose(&dell_catalog);
#ifdef BROOK_UPDATE_TEST
    if(dell_catalog_root>=0 && dell_catalog_root!=directory)close(dell_catalog_root);
#endif
#endif
    if(directory>=0)close(directory);
#ifdef BROOK_UPDATE_SYSTEM
    if(system_esp>=0)close(system_esp);
#endif
    // A failed write locks out further updates until a fresh maintenance boot.
    if(!result||!mutated)unlink(lock);
    if(result==29)fputs("HWUPDATE: Cannot verify the current system slot; use checked maintenance.\n",stderr);
    if(result==32)fputs("HWUPDATE: Inactive kernel slot does not match the installed loader.\n",stderr);
    if(result==30)fputs("HWUPDATE: Selectors changed before activation; inspect the current selection.\n",stderr);
    if(result)fprintf(stderr,"HWUPDATE_FAILED code=%d storage_modified=%u\n",result,mutated);
    return result;
}

/* One-shot boot-pinned binary transport. Staging files only: this helper never
 * opens USB boot slots, EFI files or caller-selected guest paths. */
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
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
#include <sys/statfs.h>
#endif
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifdef BROOK_BULK_ZLIB
#include <zlib.h>
#endif
#include "../src/shared/update/payload.h"
#include "../src/shared/brook_debug_frame.h"
#include "../src/shared/brook_ahci_export.h"
#ifdef BROOK_BRIDGE_V3
#include "bridge_v3_posix.h"
static BridgeV3Posix transport;
#endif
#if defined(BROOK_BULK_INSTALL_MEDIA) && defined(BROOK_BULK_SYSTEM_SNAPSHOT)
#error incompatible bulk helper profiles
#endif
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
#define BULK_LIMIT (4026531840ULL)
#define BULK_ROOT "/media/system"
#elif defined(BROOK_BULK_INSTALL_MEDIA)
#define BULK_LIMIT (2ULL*1024*1024*1024)
#define BULK_ROOT "/media/usb"
#else
#define BULK_LIMIT (1024ULL*1024*1024)
#define BULK_ROOT "/data/.brook-transfer"
#endif
static uint64_t deadline_ms;
static int sliding_deadline;
static uint64_t now_ms(void){struct timespec ts;if(clock_gettime(CLOCK_MONOTONIC,&ts))return UINT64_MAX;return (uint64_t)ts.tv_sec*1000+(uint64_t)ts.tv_nsec/1000000;}
static int valid_id(const char* p){if(strlen(p)!=32)return 0;for(unsigned i=0;i<32;i++)if(!((p[i]>='0'&&p[i]<='9')||(p[i]>='a'&&p[i]<='f')))return 0;return 1;}
static int io_bytes(int fd,void* data,size_t size,int writing,int network){
#ifdef BROOK_BRIDGE_V3
    if(network) {
        if(fd!=transport.fd)return -1;
        int result=writing?BridgeV3PosixWrite(&transport,data,size,deadline_ms):BridgeV3PosixRead(&transport,data,size,deadline_ms);
        if(!result && sliding_deadline)deadline_ms=BridgeV3PosixDeadline(120000);
        return result;
    }
#endif
    uint8_t* p=data;
    while(size){
        if(network){uint64_t now=now_ms();if(now>=deadline_ms)return -1;uint64_t left=deadline_ms-now;int timeout=left>30000?30000:(int)left;
            struct pollfd wait={fd,writing?POLLOUT:POLLIN,0};int n;do{n=poll(&wait,1,timeout);}while(n<0&&errno==EINTR);if(n<0)return -1;if(n==0)continue;}
        ssize_t n=network?(writing?send(fd,p,size,MSG_NOSIGNAL|MSG_DONTWAIT):recv(fd,p,size,MSG_DONTWAIT)):(writing?write(fd,p,size):read(fd,p,size));
        if(n<0&&(errno==EINTR||(network&&(errno==EAGAIN||errno==EWOULDBLOCK))))continue;
        if(n<=0)return -1;
        if(network && sliding_deadline){uint64_t now=now_ms();if(now==UINT64_MAX || now>UINT64_MAX-120000)return -1;deadline_ms=now+120000;}
        p+=n;size-=(size_t)n;
    }return 0;
}
static int message(int fd,const char* text){return io_bytes(fd,(void*)text,strlen(text),1,1);}
static void hex_hash(const uint8_t hash[32],char text[65]){for(unsigned i=0;i<32;i++)sprintf(text+2*i,"%02x",hash[i]);}
static int hash_fd(int fd,uint64_t bytes,uint8_t hash[32]){
    uint8_t chunk[65536];BrookSha256 context;BrookShaInit(&context);
    if(lseek(fd,0,SEEK_SET)<0)return -1;
    while(bytes){size_t n=bytes>sizeof(chunk)?sizeof(chunk):(size_t)bytes;if(io_bytes(fd,chunk,n,0,0))return -1;BrookShaAdd(&context,chunk,n);bytes-=n;}
    BrookShaFinish(&context,hash);return lseek(fd,0,SEEK_SET)<0?-1:0;
}
static int directory_open(const char* path){
#if !defined(BROOK_BULK_INSTALL_MEDIA) && !defined(BROOK_BULK_SYSTEM_SNAPSHOT)
    if(mkdir(path,0755)&&errno!=EEXIST)return -1;
#endif
    int fd=open(path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);struct stat st;
    if(fd>=0&&(fstat(fd,&st)||st.st_uid!=geteuid()||(st.st_mode&0022))){close(fd);errno=EPERM;return -1;}
#if defined(BROOK_BULK_SYSTEM_SNAPSHOT) && !defined(BROOK_BULK_TEST)
    // Reject the initrd's empty mountpoint or a different filesystem. The
    // SSD system volume must be a distinct FAT mount beneath /media.
    struct statfs fs;struct stat parent;
    if(fd>=0&&(fstatfs(fd,&fs)||stat("/media",&parent)||
               (uint64_t)fs.f_type!=0x4d44 || st.st_dev==parent.st_dev)){
        close(fd);errno=EPERM;return -1;
    }
#endif
    return fd;
}
/* Frame options (argv[4] "o:<flags>:<window_id>:<incarnation>"): requested
 * through debug-frame op 6; provenance read back with op 7 (V4), falling
 * back to op 5/4 on older kernels. */
static struct BrookDebugFrameRequest frame_request;
static int frame_options;
static struct BrookDebugFrameInfoV4 frame_info;
static unsigned frame_info_version;
static int parse_u64(const char** p,uint64_t* out,char end){
    const char* s=*p;uint64_t v=0;if(*s<'0'||*s>'9')return -1;
    for(;*s>='0'&&*s<='9';++s){if(v>(UINT64_MAX-(uint64_t)(*s-'0'))/10)return -1;v=v*10+(uint64_t)(*s-'0');}
    if(*s!=end)return -1;
    *p=end?s+1:s;*out=v;return 0;
}
__attribute__((unused)) static int parse_frame_options(const char* text){
    uint64_t flags,id,incarnation;const char* p=text;
    if(strncmp(p,"o:",2))return -1;
    p+=2;
    if(parse_u64(&p,&flags,':')||parse_u64(&p,&id,':')||parse_u64(&p,&incarnation,0))return -1;
    const uint64_t window_flags = BROOK_DEBUG_FRAME_FLAG_WINDOW_BUFFER | BROOK_DEBUG_FRAME_FLAG_WINDOW_CROP;
    if (flags & BROOK_DEBUG_FRAME_FLAG_HEAD) {
#if !defined(BROOK_BRIDGE_V3)
        return -1;
#else
        if (flags != BROOK_DEBUG_FRAME_FLAG_HEAD || id >= BROOK_DEBUG_FRAME_HEADS || incarnation) return -1;
#endif
    } else {
        if (flags & ~(window_flags | BROOK_DEBUG_FRAME_FLAG_CURSOR) || id > 256) return -1;
        if ((flags & BROOK_DEBUG_FRAME_FLAG_WINDOW_BUFFER) && flags != BROOK_DEBUG_FRAME_FLAG_WINDOW_BUFFER) return -1;
        if ((flags & window_flags) ? (!id || !incarnation) : (id || incarnation)) return -1;
    }
    frame_request.flags=(uint32_t)flags;frame_request.window_id=(uint32_t)id;frame_request.window_incarnation=incarnation;
    frame_options=1;return 0;
}
static int capture(uint8_t** output,uint64_t* bytes,struct BrookDebugFrameInfo* info){
    long token=frame_options?syscall(BROOK_SYS_DEBUG_FRAME,(long)BROOK_DEBUG_FRAME_REQUEST,0L,(long)&frame_request,(long)sizeof(frame_request),0L,0L):
        syscall(BROOK_SYS_DEBUG_FRAME,0L,0L,0L,0L,0L,0L);
    if(token<0)return -1;
    int result=-1;uint8_t* data=NULL;struct timespec pause={0,10000000};
    for(unsigned i=0;i<500;i++){
        if(syscall(BROOK_SYS_DEBUG_FRAME,1L,token,(long)info,(long)sizeof(*info),0L,0L))goto done;
        if(info->state!=1)break;
        nanosleep(&pause,NULL);
    }
    if(info->state!=2||info->format!=BROOK_DEBUG_FRAME_BGRA8||!info->width||!info->height||
       info->width>4096||info->height>2160||info->stride!=info->width||info->bytes!=(uint64_t)info->width*info->height*4)goto done;
    data=malloc((size_t)info->bytes);if(!data)goto done;
    for(uint64_t offset=0;offset<info->bytes;){
        uint64_t n=info->bytes-offset;if(n>BROOK_DEBUG_FRAME_CHUNK)n=BROOK_DEBUG_FRAME_CHUNK;
        if(syscall(BROOK_SYS_DEBUG_FRAME,2L,token,(long)(data+offset),(long)n,(long)offset,0L)!=(long)n)goto done;
        offset+=n;
    }
    struct BrookDebugFrameInfo check;
    if(syscall(BROOK_SYS_DEBUG_FRAME,1L,token,(long)&check,(long)sizeof(check),0L,0L)||memcmp(&check,info,sizeof(check)))goto done;
    memset(&frame_info,0,sizeof(frame_info));frame_info_version=0;
    if(!syscall(BROOK_SYS_DEBUG_FRAME,(long)BROOK_DEBUG_FRAME_INFO_V4,token,(long)&frame_info,(long)sizeof(frame_info),0L,0L))frame_info_version=4;
    else if(!syscall(BROOK_SYS_DEBUG_FRAME,5L,token,(long)&frame_info.v3,(long)sizeof(frame_info.v3),0L,0L))frame_info_version=3;
    else if(!syscall(BROOK_SYS_DEBUG_FRAME,4L,token,(long)&frame_info.v3.v2,(long)sizeof(frame_info.v3.v2),0L,0L))frame_info_version=2;
    if(frame_info_version && memcmp(&frame_info.v3.v2.frame,info,sizeof(*info)))goto done;
    if ((frame_request.flags & BROOK_DEBUG_FRAME_FLAG_HEAD) &&
        (frame_info_version != 4 || !(frame_info.flags & BROOK_DEBUG_FRAME_INFO_HEAD) ||
         frame_info.v3.v2.source != BROOK_DEBUG_FRAME_SOURCE_NV_RETAINED ||
         frame_info.v3.reserved != frame_request.window_id)) goto done;
    *output=data;*bytes=info->bytes;data=NULL;result=0;
done:
    free(data);if(syscall(BROOK_SYS_DEBUG_FRAME,3L,token,0L,0L,0L,0L)&&!result){free(*output);*output=NULL;result=-1;}
    return result;
}
static int serve(int client,int directory,const char* key,const char* boot,const char* tx,const char* action,const char* source){
    int compressed=0;
#ifdef BROOK_BULK_ZLIB
    compressed=!strcmp(action,"getz")||!strcmp(action,"framez");
#endif
    const int getAction=!strcmp(action,"get") || (compressed && !strcmp(action,"getz"));
    const int frameAction=!strcmp(action,"frame") || (compressed && !strcmp(action,"framez"));
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
    (void)source;
#endif
    uint8_t header[104];int fd=-1,result=10,partial=0,published=0,saved_errno=0;uint8_t* frame=NULL;
#ifdef BROOK_BULK_INSTALL_MEDIA
    int file_created=0,cleanup_failed=0;
#endif
    char temporary[48],final[48];snprintf(temporary,sizeof(temporary),"%s.part",tx);snprintf(final,sizeof(final),"%s.bin",tx);
#if defined(BROOK_BULK_INSTALL_MEDIA) && !defined(BROOK_BRIDGE_V3)
    // FAT currently lacks rename-no-replace. Write an exclusive, narrowly
    // named installer file directly; incomplete files are rejected later by
    // the installer's boot-pinned full-package digest before any SSD write.
    snprintf(temporary,sizeof(temporary),"%s",source);
    snprintf(final,sizeof(final),"%s",source);
#endif
#if defined(BROOK_BULK_INSTALL_MEDIA) && defined(BROOK_BRIDGE_V3)
    snprintf(final,sizeof(final),"%s",source);
#endif
#ifdef BROOK_BRIDGE_V3
    static const uint8_t no_key[32]={0};
    (void)key;
    key=(const char*)no_key;
#endif
    if(io_bytes(client,header,sizeof(header),0,1)||memcmp(header,"BRBULK01",8)||
       !BrookUpdateEqual(header+8,(const uint8_t*)key,32)||!BrookUpdateEqual(header+40,(const uint8_t*)boot,32)||
       !BrookUpdateEqual(header+72,(const uint8_t*)tx,32))goto done;
#ifdef BROOK_BRIDGE_V3
    if(strcmp(action,"put") && strcmp(action,"disk") &&
       BridgeV3PosixRequireEnd(&transport,deadline_ms))goto done;
#endif
    if(message(client,"{\"state\":\"ready\",\"bulk_api\":1}\n")){result=11;goto done;}
#ifdef BROOK_BRIDGE_V3
    if(!BridgeV3PosixActive(&transport)){result=10;goto done;}
#endif
    uint8_t hash[32],meta[40];uint64_t bytes=0;struct BrookDebugFrameInfo info={0};
    if(!strcmp(action,"disk")){
        struct BrookAhciExportInfo disk={0};
        if(syscall(BROOK_SYS_AHCI_EXPORT,0L,(long)&disk,(long)sizeof(disk),0L,0L,0L) ||
           disk.version!=BROOK_AHCI_EXPORT_VERSION || disk.logical_sector_bytes!=512 ||
           !disk.sectors || disk.sectors>UINT64_MAX/512 || !memchr(disk.model,0,sizeof(disk.model)) ||
           !memchr(disk.serial,0,sizeof(disk.serial))){result=28;goto done;}
        bytes=disk.sectors*512;uint8_t identity[154]={0};memcpy(identity,"BRDISK01",8);
        BrookUpdatePut64(identity+8,disk.sectors);BrookUpdatePut32(identity+16,disk.logical_sector_bytes);
        BrookUpdatePut32(identity+20,disk.physical_sector_bytes);BrookUpdatePut32(identity+24,disk.port);
        memcpy(identity+28,disk.model,strnlen(disk.model,sizeof(disk.model)));
        memcpy(identity+69,disk.serial,strnlen(disk.serial,sizeof(disk.serial)));
        memcpy(identity+90,boot,32);memcpy(identity+122,tx,32);
        if(io_bytes(client,identity,sizeof(identity),1,1)){result=29;goto done;}
        uint8_t proceed[8];if(io_bytes(client,proceed,sizeof(proceed),0,1)||memcmp(proceed,"READONLY",8)){result=30;goto done;}
#ifdef BROOK_BRIDGE_V3
        if(BridgeV3PosixRequireEnd(&transport,deadline_ms)){result=30;goto done;}
#endif
        uint8_t chunk[65536];uint64_t offset=0;BrookSha256 context;BrookShaInit(&context);
        while(offset<bytes){size_t n=bytes-offset>sizeof(chunk)?sizeof(chunk):(size_t)(bytes-offset);
            if(syscall(BROOK_SYS_AHCI_EXPORT,1L,(long)chunk,(long)n,(long)offset,0L,0L)!=(long)n){result=31;goto done;}
            BrookShaAdd(&context,chunk,n);if(io_bytes(client,chunk,n,1,1)){result=32;goto done;}offset+=n;
        }
        struct BrookAhciExportInfo after={0};
        if(syscall(BROOK_SYS_AHCI_EXPORT,0L,(long)&after,(long)sizeof(after),0L,0L,0L) || memcmp(&disk,&after,sizeof(disk))){result=33;goto done;}
        BrookShaFinish(&context,hash);
    }else if(!strcmp(action,"put")){
        if(io_bytes(client,meta,sizeof(meta),0,1)){result=12;goto done;}
        bytes=BrookUpdateGet64(meta);if(bytes>BULK_LIMIT){result=13;goto done;}
        struct statvfs space;
        if(fstatvfs(directory,&space)){result=27;goto done;}
        if(!space.f_frsize||space.f_bavail>UINT64_MAX/space.f_frsize){errno=EOVERFLOW;result=27;goto done;}
        uint64_t available=(uint64_t)space.f_bavail*space.f_frsize;
#ifdef BROOK_BULK_USB_PROFILE
        const uint64_t reserve=UINT64_C(1)<<30;
        available=available>reserve?available-reserve:0;
#endif
        if(bytes>available){errno=ENOSPC;result=27;goto done;}
        struct stat exists;
        if(!fstatat(directory,final,&exists,AT_SYMLINK_NOFOLLOW)||errno!=ENOENT){result=14;goto done;}
        fd=openat(directory,temporary,O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0644);if(fd<0){result=14;goto done;}partial=1;
#ifdef BROOK_BULK_INSTALL_MEDIA
        file_created=1;
#endif
        uint8_t chunk[65536];uint64_t offset=0;BrookSha256 context;BrookShaInit(&context);
        while(offset<bytes){size_t n=bytes-offset>sizeof(chunk)?sizeof(chunk):(size_t)(bytes-offset);
            if(io_bytes(client,chunk,n,0,1)||io_bytes(fd,chunk,n,1,0)){result=15;goto done;}
            BrookShaAdd(&context,chunk,n);offset+=n;
        }
        BrookShaFinish(&context,hash);
        if(!BrookUpdateEqual(hash,meta+8,32)){result=16;goto done;}
        if(fsync(fd)||hash_fd(fd,bytes,hash)||!BrookUpdateEqual(hash,meta+8,32)){result=17;goto done;}
#ifdef BROOK_BULK_INSTALL_MEDIA
        /* Disk sync/readback may take longer than the network idle timeout. */
        uint64_t checked_at=now_ms();if(checked_at==UINT64_MAX||checked_at>UINT64_MAX-120000){result=17;goto done;}
        deadline_ms=checked_at+120000;
#endif
        if(message(client,"{\"state\":\"staged\",\"published\":false}\n")){result=18;goto done;}
        uint8_t commit[8];if(io_bytes(client,commit,8,0,1)||memcmp(commit,"FINALIZE",8)){result=19;goto done;}
#ifdef BROOK_BRIDGE_V3
        if(BridgeV3PosixRequireEnd(&transport,deadline_ms) ||
           !BridgeV3PosixDispatch(&transport)){result=19;goto done;}
#endif
        /* Atomic no-replace publication; another transaction can never
         * replace an existing completed artifact, even under a race. */
#if !defined(BROOK_BULK_INSTALL_MEDIA) || defined(BROOK_BRIDGE_V3)
        if(syscall(SYS_renameat2,(long)directory,temporary,(long)directory,final,1UL)){result=20;goto done;}
#endif
        partial=0;published=1;
        char published_hash[65];hex_hash(hash,published_hash);
        printf("HWBULK_PUBLISHED {\"transaction_id\":\"%s\",\"published\":true,\"bytes\":%"PRIu64",\"sha256\":\"%s\",\"guest_path\":\"" BULK_ROOT "/%s\"}\n",tx,bytes,published_hash,final);fflush(stdout);
#ifdef BROOK_BULK_TEST
        if(getenv("BROOK_BULK_TEST_PUBLISHED_FAILURE")){result=21;goto done;}
#endif
    }else if(getAction){
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
        const char *name="STORE.IMG";
#else
        char name[48];snprintf(name,sizeof(name),"%s.bin",source);
#endif
        fd=openat(directory,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);struct stat st;
        if(fd<0||fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_nlink!=1||st.st_size<0||(uint64_t)st.st_size>BULK_LIMIT){result=22;goto done;}
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
#ifndef BROOK_BULK_TEST
        if((uint64_t)st.st_size!=BULK_LIMIT){result=22;goto done;}
#endif
#endif
        bytes=(uint64_t)st.st_size;if(hash_fd(fd,bytes,hash)){result=23;goto done;}
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
        uint64_t checked_at=now_ms();if(checked_at==UINT64_MAX||checked_at>UINT64_MAX-120000){result=23;goto done;}
        deadline_ms=checked_at+120000;
#endif
    }else{
        if(capture(&frame,&bytes,&info)){result=24;goto done;}
        BrookUpdateHash(frame,(size_t)bytes,hash);
    }
    char text[1024],digest[65];hex_hash(hash,digest);
    if(strcmp(action,"put") && strcmp(action,"disk")){
        int used=snprintf(text,sizeof(text),"{\"state\":\"payload\",\"bytes\":%"PRIu64",\"sha256\":\"%s\",\"width\":%u,\"height\":%u,\"format\":%u,\"frame_epoch\":%"PRIu64",\"frame_tick_ms\":%"PRIu64"",bytes,digest,info.width,info.height,info.format,info.epoch,info.tick_ms);
        if(frameAction && used>0 && (size_t)used<sizeof(text)){
            const struct BrookDebugFrameInfoV4* v=&frame_info;
            used+=snprintf(text+used,sizeof(text)-(size_t)used,",\"info_version\":%u,\"request_flags\":%u,\"source_kind\":%u,\"presentation_mode\":%u,\"plane\":%u,\"plane_surface\":%u,\"plane_control\":%u,\"plane_stride\":%u,\"info_flags\":%u,\"window_id\":%u,\"window_scale\":%u,\"copy_us\":%u",
                frame_info_version,frame_request.flags,frame_info_version>=2?v->v3.v2.source:0,frame_info_version>=3?v->v3.presentation_mode:0,
                v->plane,v->plane_surface,v->plane_control,v->plane_stride,v->flags,v->window_id,frame_info_version>=4?v->window_scale:1,v->copy_us);
            if ((v->flags & BROOK_DEBUG_FRAME_INFO_HEAD) && used>0 && (size_t)used<sizeof(text))
                used+=snprintf(text+used,sizeof(text)-(size_t)used,",\"head\":%u",v->v3.reserved);
        }
        if(used<=0 || (size_t)used+2>sizeof(text)){result=25;goto done;}
        strcpy(text+used,"}\n");
        if(message(client,text)){result=25;goto done;}
        uint8_t chunk[65536];uint64_t offset=0;
        while(offset<bytes){size_t n=bytes-offset>sizeof(chunk)?sizeof(chunk):(size_t)(bytes-offset);
            void* data=frame?(void*)(frame+offset):(void*)chunk;
            if(!frame&&io_bytes(fd,chunk,n,0,0)){result=26;goto done;}
#ifdef BROOK_BULK_ZLIB
            if(compressed){
                uint8_t encoded[65536+128],head[9];uLongf length=sizeof(encoded);
                if(compress2(encoded,&length,data,n,Z_BEST_SPEED)!=Z_OK){result=26;goto done;}
                int useCompressed=length<n;BrookUpdatePut32(head,(uint32_t)n);
                BrookUpdatePut32(head+4,(uint32_t)(useCompressed?length:n));head[8]=(uint8_t)useCompressed;
                if(io_bytes(client,head,sizeof(head),1,1)||io_bytes(client,useCompressed?encoded:data,useCompressed?(size_t)length:n,1,1)){result=26;goto done;}
            }else
#endif
            if(io_bytes(client,data,n,1,1)){result=26;goto done;}
            offset+=n;
        }
    }
    char path[128];
    if(frameAction || !strcmp(action,"disk"))strcpy(path,"null");
    else if(getAction)
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
        snprintf(path,sizeof(path),"\"" BULK_ROOT "/STORE.IMG\"");
#else
        snprintf(path,sizeof(path),"\"" BULK_ROOT "/%s.bin\"",source);
#endif
    else snprintf(path,sizeof(path),"\"" BULK_ROOT "/%s\"",final);
    snprintf(text,sizeof(text),"{\"state\":\"completed\",\"transaction_id\":\"%s\",\"action\":\"%s\",\"bytes\":%"PRIu64",\"sha256\":\"%s\",\"guest_path\":%s,\"retention\":\"%s\"}\n",tx,action,bytes,digest,path,
#if defined(BROOK_BULK_INSTALL_MEDIA) || defined(BROOK_BULK_SYSTEM_SNAPSHOT)
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
        "system_store_readonly"
#else
        "usb_media"
#endif
#else
#ifdef BROOK_BULK_USB_PROFILE
        "persistent_system"
#else
        !strcmp(action,"disk")?"not_staged":"current_boot_ram"
#endif
#endif
    );
    /* Original job receipt disambiguates a lost final TCP reply. */
    printf("HWBULK_COMPLETED %s",text);fflush(stdout);(void)message(client,text);result=0;
done:
    saved_errno=errno;
    free(frame);if(fd>=0)close(fd);
#ifdef BROOK_BULK_INSTALL_MEDIA
    if(partial && unlinkat(directory,temporary,0))cleanup_failed=1;
    if(result){char error[320];snprintf(error,sizeof(error),"{\"state\":\"failed\",\"code\":%d,\"errno\":%d,\"transaction_id\":\"%s\",\"published\":%s,\"file_created\":%s,\"target_may_exist\":%s}\n",result,saved_errno,tx,published?"true":"false",file_created?"true":"false",(published||file_created||cleanup_failed||result==14)?"true":"false");(void)message(client,error);}
#else
#ifdef BROOK_BRIDGE_V3
    if(partial && unlinkat(directory,temporary,0))fputs("HWBULK_STAGE_CLEANUP_FAILED\n",stderr);
    const int staged_only=result==19 && transport.peer_end && !transport.failed;
    if(result && !staged_only){char error[256];
#else
    if(partial)unlinkat(directory,temporary,0);
    if(result){char error[256];
#endif
        snprintf(error,sizeof(error),"{\"state\":\"failed\",\"code\":%d,\"errno\":%d,\"transaction_id\":\"%s\",\"published\":%s}\n",result,saved_errno,tx,published?"true":"false");(void)message(client,error);}
#endif
    return result;
}
int main(int argc,char** argv){
#ifdef BROOK_BULK_SYSTEM_SNAPSHOT
    if(argc!=5 || !valid_id(argv[1]) || !valid_id(argv[2]) || strcmp(argv[3],"get") || !valid_id(argv[4]))return 2;
#elif defined(BROOK_BULK_INSTALL_MEDIA)
    if(argc!=5 || !valid_id(argv[1]) || !valid_id(argv[2]) || strcmp(argv[3],"put") ||
       (strcmp(argv[4],"INST0000.IMG") && strcmp(argv[4],"INST0001.IMG") &&
        strcmp(argv[4],"INST0002.IMG") && strcmp(argv[4],"INST0003.IMG") &&
        strcmp(argv[4],"INSTHASH.BIN")))return 2;
#else
    if((argc!=4&&argc!=5)||!valid_id(argv[1])||!valid_id(argv[2]))return 2;
    int get=!strcmp(argv[3],"get"),valid=get||!strcmp(argv[3],"put")||!strcmp(argv[3],"frame")||!strcmp(argv[3],"disk");
#ifdef BROOK_BULK_ZLIB
    if(!strcmp(argv[3],"getz")){get=1;valid=1;}
    if(!strcmp(argv[3],"framez"))valid=1;
#endif
    int frame=!strcmp(argv[3],"frame")||!strcmp(argv[3],"framez");
    if(!valid || (get?(argc!=5||!valid_id(argv[4])):frame?(argc==5&&parse_frame_options(argv[4])):argc!=4))return 2;
    if ((frame_request.flags & BROOK_DEBUG_FRAME_FLAG_HEAD) && strcmp(argv[3],"framez")) return 2;
#endif
    const char *root=BULK_ROOT,*keypath="/etc/hardware-update-key";unsigned port=1236;
#if defined(BROOK_BULK_INSTALL_MEDIA) || defined(BROOK_BULK_USB_PROFILE)
    if(strcmp(argv[3],"put"))return 2;
#endif
#ifdef BROOK_BULK_TEST
    root=getenv("BROOK_BULK_TEST_ROOT");keypath=getenv("BROOK_BULK_TEST_KEY");const char* p=getenv("BROOK_BULK_TEST_PORT");
    if(!root||!keypath||!p)return 2;
    port=(unsigned)atoi(p);if(!port||port>65535)return 2;
#else
    if(geteuid()!=0)return 3;
#ifdef BROOK_BULK_USB_PROFILE
    int marker=open("/etc/usb-profile-plan.pub",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
#elif defined(BROOK_BULK_MARKER)
    int marker=open(BROOK_BULK_MARKER,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);   /* RTX desktop sets: /etc/rtx-update-signer */
#else
    int marker=open("/etc/hardware-maintenance",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
#endif
    if(marker<0)return 3;
    close(marker);
#endif
    char key[33]={0};
#ifdef BROOK_BRIDGE_V3
    (void)keypath;
#else
    char extra;int keyfd=open(keypath,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    int good=keyfd>=0&&!io_bytes(keyfd,key,32,0,0)&&read(keyfd,&extra,1)==0;
    if(keyfd>=0)close(keyfd);
    if(!good||!valid_id(key))return 3;
#endif
#ifdef BROOK_BRIDGE_V3
    static const char* operations[]={"put","get","getz","frame","framez","disk"};
    unsigned operation=0;
    for(unsigned i=0;i<sizeof(operations)/sizeof(operations[0]);i++)
        if(!strcmp(argv[3],operations[i]))operation=i+1;
    if(!operation || !BridgeV3PosixPrepare(&transport,BrookBridgeV3Bulk,operation,argv[1],argv[2]))return 10;
#endif
    int directory=directory_open(root);if(directory<0)return 4;
    int listener=-1,client=-1,result=5;
#ifdef BROOK_BRIDGE_V3
    if(BridgeV3PosixClaim(&transport,BrookBridgeV3Bulk)){result=10;goto done;}
#endif
    listener=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);
    if(listener<0)goto done;
    int reuse=1;if(setsockopt(listener,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse)))goto done;
    struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons((uint16_t)port),.sin_addr={.s_addr=htonl(INADDR_ANY)}};
    if(bind(listener,(void*)&address,sizeof(address))||listen(listener,1))goto done;
    puts("HWBULK_LISTENING bulk_api=1");fflush(stdout);
#ifdef BROOK_BRIDGE_V3_PAIRING_RECEIVER
    client=BridgeV3PosixAwaitConnection(&transport,listener,BridgeV3PosixDeadline(60000));
    if(client<0){result=6;goto done;}
#else
#ifdef BROOK_BRIDGE_V3
    if(BridgeV3PosixWaitListener(&transport,listener)<=0){result=6;goto done;}
#else
    struct pollfd wait={listener,POLLIN,0};if(poll(&wait,1,60000)<=0){result=6;goto done;}
#endif
    client=accept(listener,NULL,NULL);if(client<0){result=7;goto done;}
#endif
#ifdef BROOK_BRIDGE_V3_PAIRED_HELPER
    // The launch ticket is for exactly this connection.
    close(listener);
    listener=-1;
#endif
#ifdef BROOK_BRIDGE_V3
    if(BridgeV3PosixAccept(&transport,client,BrookBridgeV3Bulk,1u<<operation,argv[1],argv[2])) {
        fputs("HWBULK_AUTH_REFUSED version=3\n",stderr);result=10;goto done;
    }
#endif
    sliding_deadline=!strcmp(argv[3],"disk");
#if defined(BROOK_BULK_INSTALL_MEDIA) || defined(BROOK_BULK_SYSTEM_SNAPSHOT)
    sliding_deadline=1;
#endif
    uint64_t now=now_ms(),allowance=sliding_deadline?120000:600000;
    if(now==UINT64_MAX || now>UINT64_MAX-allowance){result=8;goto done;}deadline_ms=now+allowance;
    result=serve(client,directory,key,argv[1],argv[2],argv[3],argc==5?argv[4]:NULL);
#ifdef BROOK_BRIDGE_V3
    (void)BridgeV3PosixReplyEnd(&transport,deadline_ms);
#endif
done:
#ifdef BROOK_BRIDGE_V3
    BridgeV3PosixClear(&transport);
#endif
    if(client>=0)close(client);
    if(listener>=0)close(listener);
    close(directory);
    if(result)fprintf(stderr,"HWBULK_FAILED code=%d\n",result);
    return result;
}

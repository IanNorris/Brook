/* Guarded Dell adapter for the shared boot catalog store.
 * Included after the legacy receiver's authentication and file helpers. */
#pragma once

#if defined(BROOK_UPDATE_SYSTEM) && !defined(BROOK_UPDATE_TEST)
#define BROOK_BOOT_STORE_CHECK_DIRECTORY(fd) ioctl((fd), BROOK_IOCTL_VERIFY_SYSTEM_ESP_MEMBER, 0)
#endif
#include "boot_catalog_posix.h"
#include <time.h>

static BrookBootStore dell_catalog;
static int dell_catalog_root=-1;
static BrookBootCatalogEntry dell_catalog_metadata;

static int catalog_decimal(const char* text,uint64_t* out) {
    if(!*text)return 0;
    uint64_t v=0;
    for(;*text;++text) {
        if(*text<'0'||*text>'9')return 0;
        const unsigned digit=(unsigned)(*text-'0');
        if(v>(UINT64_MAX-digit)/10)return 0;
        v=10*v+digit;
    }
    *out=v;
    return 1;
}

static int catalog_copy_text(char* out,size_t size,const char* text,int optional) {
    if(optional && !strcmp(text,"-"))text="";
    const size_t length=strlen(text);
    if(length>=size)return 0;
    memcpy(out,text,length+1);
    return BrookBootCatalogText((const uint8_t*)out,(unsigned)size,optional);
}

static uint64_t catalog_id(const BrookBootCatalogView* view,const char* text) {
    if(strlen(text)==16) {
        uint64_t id=0;
        unsigned i;
        for(i=0;i<16;++i) {
            const char c=text[i];
            if(c>='0'&&c<='9')id=id*16+(unsigned)(c-'0');
            else if(c>='a'&&c<='f')id=id*16+(unsigned)(c-'a'+10);
            else break;
        }
        if(i==16 && BrookBootCatalogFind(view,id,NULL))return id;
    }
    uint64_t id=0;
    for(uint64_t i=0;i<view->count;++i) {
        BrookBootCatalogEntry entry;
        if(!BrookBootCatalogAt(view,i,&entry))return 0;
        if(strcmp(text,entry.name))continue;
        if(id)return 0; // Ambiguous name: use the displayed ID.
        id=entry.id;
    }
    return id;
}

static int catalog_load_current(BrookSystemEspBootCatalog* boot) {
    memset(boot,0,sizeof(*boot));
#ifdef BROOK_UPDATE_TEST
    const char* fixture=getenv("BROOK_UPDATE_TEST_BOOT_CATALOG");
    if(!fixture)return -1;
    int fd=open(fixture,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)return -1;
    uint8_t more;
    const int result=file_read(fd,(uint8_t*)boot,sizeof(*boot)) || read(fd,&more,1)!=0;
    return close(fd)||result?-1:0;
#else
    return ioctl(system_esp,BROOK_IOCTL_GET_SYSTEM_ESP_BOOT_CATALOG,boot);
#endif
}

static uint64_t catalog_running(BrookSystemEspBootCatalog* running) {
    BrookSystemEspBootCatalog boot;
    BrookBootCatalogEntry entry;
    if(catalog_load_current(&boot)||!BrookBootCatalogFind(&dell_catalog.view,boot.id,&entry)||
       boot.kernel_bytes!=entry.kernelBytes || boot.initrd_bytes!=entry.initrdBytes ||
       !BrookUpdateEqual(boot.kernel_sha256,entry.kernelSha,32) ||
       !BrookUpdateEqual(boot.initrd_sha256,entry.initrdSha,32))return 0;
    if(running)*running=boot;
    return boot.id;
}

/* The checked EFI migration is a separate operation. Refuse to publish a
 * table on an ESP whose loader has not been upgraded to this format. */
static int catalog_loader_supported(void) {
    int efi=openat(dell_catalog_root,"EFI",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(efi<0)return 0;
#ifndef BROOK_UPDATE_TEST
    if(ioctl(efi,BROOK_IOCTL_VERIFY_SYSTEM_ESP_MEMBER,0)){close(efi);return 0;}
#endif
    int dir=openat(efi,"BOOT",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    close(efi);
    if(dir<0)return 0;
#ifndef BROOK_UPDATE_TEST
    if(ioctl(dir,BROOK_IOCTL_VERIFY_SYSTEM_ESP_MEMBER,0)){close(dir);return 0;}
#endif
    int fd=openat(dir,"BOOTX64.EFI",O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    close(dir);
    if(fd<0)return 0;
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<64||
       st.st_size>8*1024*1024){close(fd);return 0;}
    const size_t length=(size_t)st.st_size;
    uint8_t* data=malloc(length);
    int result=0;
    if(data && !file_read(fd,data,length)) {
        static const char marker[]="BROOK-BOOT-CATALOG-1";
        for(size_t i=0;i+2*sizeof(marker)<=length;i+=2) {
            if(data[i]!=(uint8_t)marker[0])continue;
            unsigned j=0;
            for(;j<sizeof(marker);++j)
                if(data[i+2*j]!=(uint8_t)marker[j]||data[i+2*j+1])break;
            if(j==sizeof(marker)){result=1;break;}
        }
    }
    if(close(fd))result=0;
    free(data);
    return result;
}

static int catalog_confirmed_legacy(const uint8_t* record,const uint8_t* health) {
    if(!health)return 0;
    uint8_t digest[32];
    BrookUpdateHash(record,128,digest);
    return BrookUpdateGet64(health)==BrookUpdateGet64(record+8) &&
        BrookUpdateEqual(health+8,digest,32) &&
        !BrookUpdateGet32(health+40) && !BrookUpdateGet32(health+44);
}

static int catalog_migrate(void) {
    if(!catalog_loader_supported()) {
        fputs("BOOT_CATALOG_FAIL guarded EFI lacks boot catalog support\n",stderr);
        return 41;
    }
    uint8_t records[3][128]={{0}},healthy[3]={0};
    unsigned order[3];
    int running=-1;
    if(read_records(records)||running_selector(records,&running)!=0)return 42;
    const int count=BrookUpdateOrder(records,selector_count,order);
    if(count<1)return 42;

    int pinned=-1;
    if(selector_count==3) {
        struct ThirdSlots legacy;
        if(third_slots(records,&legacy))return 42;
        memcpy(healthy,legacy.confirmed,sizeof(healthy));
        if(legacy.pinned>=0)pinned=(int)legacy.order[legacy.pinned];
    } else {
        uint8_t raw[1024];
        if(read_health("BOOTSTAT.BIN",raw))return 42;
        const uint8_t* bank=recent_health(raw,NULL);
        if(!bank)return 42;
#ifndef BROOK_UPDATE_TEST
        if(ioctl(system_esp,BROOK_IOCTL_CHECK_SYSTEM_ESP_GUARD_IDENTITY,bank+16)!=
           BROOK_ESP_GUARD_PINNED_SLOT_HEALTH)return 42;
#endif
        for(int i=0;i<count;++i) {
            const uint8_t* record=records[order[i]];
            const unsigned slot=BrookUpdateGet32(record+16);
            if(slot>=selector_count)return 42;
            healthy[slot]=catalog_confirmed_legacy(record,bank+48+slot*48);
        }
    }
    const unsigned running_slot=BrookUpdateGet32(records[running]+16);
    if(!healthy[running_slot]) {
        fputs("BOOT_CATALOG_FAIL wait for legacy guarded boot confirmation before migration\n",stderr);
        return 42;
    }
    struct statvfs space;
    if(fstatvfs(dell_catalog_root,&space)||!space.f_frsize||
       space.f_frsize>UINT64_MAX/32 || space.f_bavail>UINT64_MAX/space.f_frsize)return 43;
    const uint64_t cluster=space.f_frsize;
    uint64_t required=32*cluster;
    BrookBootCatalogEntry entries[3]={{0}};
    int sources[3];
    unsigned used=0;
    for(int i=count-1;i>=0;--i) {
        const unsigned record_index=order[i];
        const uint8_t* record=records[record_index];
        const unsigned slot=BrookUpdateGet32(record+16);
        const int verified=pair_valid(record,0);
        if(verified<0)return 42;
        if(!verified) {
            if(healthy[slot]||(int)record_index==pinned) {
                fputs("BOOT_CATALOG_FAIL a retained pair is compressed or fails its recorded hashes\n",stderr);
                return 42;
            }
            continue;
        }
        BrookBootCatalogEntry* entry=&entries[used];
        entry->kernelBytes=BrookUpdateGet64(record+24);
        entry->initrdBytes=BrookUpdateGet64(record+32);
        const uint64_t pairSpace=((entry->kernelBytes+cluster-1)/cluster)*cluster+
                                 ((entry->initrdBytes+cluster-1)/cluster)*cluster;
        if(required>UINT64_MAX-pairSpace)return 43;
        required+=pairSpace;
        // The old health banks establish eligibility and generation order,
        // but did not retain a confirmation timestamp.
        if(healthy[slot])entry->verifiedOrder=(uint64_t)used+1;
        if((int)record_index==pinned)entry->flags=BROOK_BOOT_CATALOG_PINNED;
        memcpy(entry->kernelSha,record+40,32);
        memcpy(entry->initrdSha,record+72,32);
        snprintf(entry->name,sizeof(entry->name),"legacy-%c-%" PRIu64,(char)('A'+slot),
                 BrookUpdateGet64(record+8));
        memcpy(entry->tag,"legacy",7);
        sources[used++]=(int)record_index;
    }
    if(!used||required>(uint64_t)space.f_bavail*cluster)return 43;
    uint64_t active=0;
    for(unsigned i=0;i<used;++i) {
        const unsigned slot=BrookUpdateGet32(records[sources[i]]+16);
        if(BrookBootStoreNextId(dell_catalog_root,&dell_catalog,&entries[i].id))return 44;
        int kernel=open_existing(slot*2),initrd=open_existing(slot*2+1);
        if(kernel<0||initrd<0) {
            if(kernel>=0)close(kernel);
            if(initrd>=0)close(initrd);
            return 44;
        }
        mutated=1;
        const int copied=BrookBootStoreStageFiles(dell_catalog_root,&entries[i],kernel,initrd);
        const int closed_kernel=close(kernel),closed_initrd=close(initrd);
        if(copied||closed_kernel||closed_initrd)return 44;
        if(sources[i]==running)active=entries[i].id;
    }
    if(!active||!selectors_unchanged(records)||
       BrookBootStoreCreate(dell_catalog_root,BROOK_BOOT_CATALOG_DELL,entries,used,active))return 44;
    printf("BOOT_CATALOG_ACTION {\"action\":\"migrate\",\"id\":\"%016" PRIx64
           "\",\"restart_required\":true}\n",active);
    return 0;
}

static int catalog_control(int argc,char** argv) {
    const char* action=argv[2];
    BrookSystemEspBootCatalog boot;
    const uint64_t running=catalog_running(&boot);
    if(!strcmp(action,"list")) {
        uint64_t offset=0,generation=0;
        if(argc!=5||!catalog_decimal(argv[3],&offset)||!catalog_decimal(argv[4],&generation))return 2;
        return BrookBootStoreList(dell_catalog_root,&dell_catalog,running,offset,generation)?45:0;
    }
    if(!strcmp(action,"migrate"))
        return argc==3 && dell_catalog.index<0 ? catalog_migrate() : 2;
    if(dell_catalog.index<0||!running)return 45;
    const int verify=!strcmp(action,"verify");
    const int named=!strcmp(action,"activate")||!strcmp(action,"remove")||
                    !strcmp(action,"pin")||!strcmp(action,"unpin");
    if((verify&&argc!=3)||(named&&argc!=4)||(!verify&&!named))return 2;
    const uint64_t id=verify?running:catalog_id(&dell_catalog.view,argv[3]);
    if(!id)return 45;
    if(verify) {
        BrookBootCatalogEntry entry;
        if(!BrookBootCatalogFind(&dell_catalog.view,id,&entry))return 45;
        if(!entry.verifiedOrder && (!boot.confirm_ready || boot.trial!=dell_catalog.view.trial)) {
            fputs("BOOT_CATALOG_FAIL wait for guarded desktop confirmation on this trial\n",stderr);
            return 45;
        }
    }
    return BrookBootStoreAction(dell_catalog_root,&dell_catalog,running,action,id)?45:0;
}

static int catalog_serve(int client,const char* transaction) {
    const uint64_t running=catalog_running(NULL);
    BrookBootCatalogEntry current;
    if(!running||!BrookBootCatalogFind(&dell_catalog.view,running,&current)||
       !current.verifiedOrder||BrookBootStoreVerifyPair(dell_catalog_root,&current))return 45;
    uint64_t id=0;
    if(BrookBootStoreNextId(dell_catalog_root,&dell_catalog,&id))return 45;
#ifdef BROOK_UPDATE_TEST
    const int verify_member=0;
#else
    const int verify_member=1;
#endif
    const size_t capacity=dell_loader_kernel_16m(dell_catalog_root,verify_member) ?
        BROOK_UPDATE_KERNEL_MAX : BROOK_UPDATE_LEGACY_KERNEL_MAX;
    char plan[160];
    if(capacity==BROOK_UPDATE_LEGACY_KERNEL_MAX)
        snprintf(plan,sizeof(plan),"{\"state\":\"ready\",\"generation\":%" PRIu64
                 ",\"slot\":0,\"selector\":0}\n",id);
    else
        snprintf(plan,sizeof(plan),"{\"state\":\"ready\",\"generation\":%" PRIu64
                 ",\"slot\":0,\"selector\":0,\"kernel_max\":%zu}\n",id,capacity);
    if(reply(client,plan))return 15;
    uint8_t incoming[128];
    if(network_bytes(client,incoming,sizeof(incoming)) || !BrookUpdateRecordValid(incoming) ||
       BrookUpdateGet64(incoming+8)!=id || BrookUpdateGet32(incoming+16)!=0)return 16;
    const size_t kb=(size_t)BrookUpdateGet64(incoming+24),ib=(size_t)BrookUpdateGet64(incoming+32);
    if(kb>capacity)return 16;
    uint8_t* kernel=malloc(kb);
    uint8_t* initrd=malloc(ib);
    uint8_t digest[32];
    int result=17;
    if(!kernel||!initrd)goto done;
    result=18;
    if(network_bytes(client,kernel,kb)||network_bytes(client,initrd,ib))goto done;
    result=19;
    BrookUpdateHash(kernel,kb,digest);
    if(!BrookUpdateEqual(digest,incoming+40,32))goto done;
    memcpy(dell_catalog_metadata.kernelSha,digest,32);
    BrookUpdateHash(initrd,ib,digest);
    if(!BrookUpdateEqual(digest,incoming+72,32))goto done;
    memcpy(dell_catalog_metadata.initrdSha,digest,32);
    result=20;
    if(!BrookUpdateExecutable(kernel,kb)||BrookBootCompressed(initrd,ib)||
       initrd[510]!=0x55||initrd[511]!=0xaa)goto done;
    result=21;
    if(reply(client,"{\"state\":\"staged\",\"storage_modified\":false}\n"))goto done;
    result=22;
    if(!authorize_activation(client))goto done;
    dell_catalog_metadata.kernelBytes=kb;
    dell_catalog_metadata.initrdBytes=ib;
    dell_catalog_metadata.id=id;
    result=46;
    mutated=1;
    if(BrookBootStoreInstall(dell_catalog_root,&dell_catalog,&dell_catalog_metadata,kernel,initrd)||
       dell_catalog_metadata.id!=id)goto done;
    printf("HWUPDATE_ACTIVATED generation=%" PRIu64 " slot=0 transaction=%s reboot_required=1\n",
           id,transaction);
    fflush(stdout);
    snprintf(plan,sizeof(plan),"{\"state\":\"activated\",\"generation\":%" PRIu64
             ",\"slot\":0,\"reboot_required\":true}\n",id);
    (void)reply(client,plan);
    result=0;
done:
    free(kernel);
    free(initrd);
    return result;
}

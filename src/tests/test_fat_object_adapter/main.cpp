#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
#include "fatfs_object.h"
#include "diskio.h"
static std::vector<unsigned char> disk;
static bool failRead=false;
static bool failWrite=false;
static bool failFlush=false;
static unsigned writeSectors=0;
static unsigned failAtWriteSector=0;
extern "C" DSTATUS disk_initialize(BYTE drive){return drive?STA_NOINIT:0;}
extern "C" DSTATUS disk_status(BYTE drive){return drive?STA_NOINIT:0;}
extern "C" DRESULT disk_read(BYTE drive,BYTE* out,LBA_t sector,UINT count){
    uint64_t offset=uint64_t(sector)*512,bytes=uint64_t(count)*512;
    if(drive || failRead || offset>disk.size() || bytes>disk.size()-offset)return RES_ERROR;
    std::memcpy(out,disk.data()+offset,bytes);return RES_OK;
}
extern "C" DRESULT disk_write(BYTE drive,const BYTE* in,LBA_t sector,UINT count){
    uint64_t offset=uint64_t(sector)*512,bytes=uint64_t(count)*512;
    if(drive || failWrite || (failAtWriteSector && writeSectors+1==failAtWriteSector) ||
       offset>disk.size() || bytes>disk.size()-offset)return RES_ERROR;
    writeSectors+=count;
    std::memcpy(disk.data()+offset,in,bytes);return RES_OK;
}
extern "C" DRESULT disk_ioctl(BYTE drive,BYTE command,void* out){
    if(drive)return RES_PARERR;
    if(command==CTRL_SYNC)return failFlush?RES_ERROR:RES_OK;
    if(command==GET_SECTOR_COUNT){*static_cast<LBA_t*>(out)=disk.size()/512;return RES_OK;}
    if(command==GET_SECTOR_SIZE){*static_cast<WORD*>(out)=512;return RES_OK;}
    if(command==GET_BLOCK_SIZE){*static_cast<DWORD*>(out)=1;return RES_OK;}
    return RES_PARERR;
}
extern "C" DWORD get_fattime(){return (DWORD(46)<<25)|(DWORD(10)<<21)|(DWORD(22)<<16);}
static void makeFile(const char* path,const char* contents){
    FIL file{};assert(f_open(&file,path,FA_WRITE|FA_CREATE_NEW)==FR_OK);
    UINT wrote=0;assert(f_write(&file,contents,std::strlen(contents),&wrote)==FR_OK && wrote==std::strlen(contents));assert(f_close(&file)==FR_OK);
}
static void expectFile(const char* path,const char* contents)
{
    FIL file{};
    assert(f_open(&file,path,FA_READ)==FR_OK);
    char bytes[64]{};
    UINT count=0;
    assert(f_read(&file,bytes,sizeof bytes,&count)==FR_OK);
    assert(count==std::strlen(contents) && !std::memcmp(bytes,contents,count));
    assert(f_close(&file)==FR_OK);
}
static void verifyBootExchange(FATFS& fs)
{
    assert(f_mkdir("0:/BOOT")==FR_OK);
    makeFile("0:/BOOT/BOOTX64.EFI","old default");
    makeFile("0:/BOOT/PROMOTE.TMP","new candidate payload");
    FF_OBJECT root{}, boot{}, current{}, staged{};
    assert(f_object_root(&fs,&root)==FR_OK);
    assert(f_object_lookup(&root,"BOOT",&boot)==FR_OK);
    const auto lookup=[&] {
        assert(f_object_lookup(&boot,"BOOTX64.EFI",&current)==FR_OK);
        assert(f_object_lookup(&boot,"PROMOTE.TMP",&staged)==FR_OK);
    };
    lookup();
    assert(current.entry_sector==staged.entry_sector);
    unsigned before=writeSectors;
    assert(f_object_exchange_file_data(&current,&current)==FR_DENIED);
    assert(writeSectors==before);
    for (unsigned i=0;i<16;++i) {
        char path[32]{};
        std::snprintf(path,sizeof path,"0:/BOOT/FILL%u.TMP",i);
        makeFile(path,"occupy a directory entry");
    }
    FF_OBJECT distant{};
    assert(f_object_lookup(&boot,"FILL15.TMP",&distant)==FR_OK);
    assert(distant.entry_sector!=current.entry_sector);
    before=writeSectors;
    assert(f_object_exchange_file_data(&current,&distant)==FR_DENIED);
    assert(writeSectors==before);

    failWrite=true;
    assert(f_object_exchange_file_data(&current,&staged)==FR_DISK_ERR);
    failWrite=false;
    assert(writeSectors==before);
    expectFile("0:/BOOT/BOOTX64.EFI","old default");
    expectFile("0:/BOOT/PROMOTE.TMP","new candidate payload");

    lookup();
    assert(f_object_exchange_file_data(&current,&staged)==FR_OK);
    assert(writeSectors==before+1);
    expectFile("0:/BOOT/BOOTX64.EFI","new candidate payload");
    expectFile("0:/BOOT/PROMOTE.TMP","old default");
    assert(f_object_exchange_file_data(&current,&staged)==FR_DENIED);
    assert(writeSectors==before+1);

    // A flush failure after the sector write must trigger fresh readback.
    lookup();
    failFlush=true;
    assert(f_object_exchange_file_data(&current,&staged)==FR_DISK_ERR);
    failFlush=false;
    assert(writeSectors==before+2);
    expectFile("0:/BOOT/BOOTX64.EFI","old default");
    expectFile("0:/BOOT/PROMOTE.TMP","new candidate payload");
    assert(f_unlink("0:/BOOT/PROMOTE.TMP")==FR_OK);
    expectFile("0:/BOOT/BOOTX64.EFI","old default");
}
static void verifyCrossSectorBootExchange(FATFS& fs,const char* imagePath)
{
    assert(f_mkdir("0:/FULL")==FR_OK);
    makeFile("0:/FULL/BOOTX64.EFI","old default");
    makeFile("0:/FULL/BACKUP.EFI","old default");
    makeFile("0:/FULL/CANDIDAT.EFI","new candidate payload");
    for (unsigned i=0;i<16;++i) {
        char path[32]{};
        std::snprintf(path,sizeof path,"0:/FULL/FILL%u.TXT",i);
        makeFile(path,"occupy a directory entry");
    }
    makeFile("0:/FULL/PROMOTE.TMP","new candidate payload");
    const auto original=disk;
    for (unsigned cut=0;cut<4;++cut) {
        FF_OBJECT root{},boot{},current{},staged{};
        assert(f_object_root(&fs,&root)==FR_OK);
        assert(f_object_lookup(&root,"FULL",&boot)==FR_OK);
        assert(f_object_lookup(&boot,"BOOTX64.EFI",&current)==FR_OK);
        assert(f_object_lookup(&boot,"PROMOTE.TMP",&staged)==FR_OK);
        assert(current.entry_sector!=staged.entry_sector);
        const unsigned before=writeSectors;
        failAtWriteSector=cut<3?before+cut+1:0;
        assert(f_object_exchange_file_data(&current,&staged)==(cut<3?FR_DISK_ERR:FR_OK));
        failAtWriteSector=0;
        assert(writeSectors==before+cut);
        // Simulate reset and validate on a newly mounted view.
        assert(f_mount(nullptr,"0:",0)==FR_OK);
        assert(f_mount(&fs,"0:",1)==FR_OK);
        expectFile("0:/FULL/BOOTX64.EFI",cut<2?"old default":"new candidate payload");
        expectFile("0:/FULL/BACKUP.EFI","old default");
        expectFile("0:/FULL/CANDIDAT.EFI","new candidate payload");
        if (cut==0) {
            expectFile("0:/FULL/PROMOTE.TMP","new candidate payload");
        } else if (cut<3) {
            assert(f_stat("0:/FULL/PROMOTE.TMP",nullptr)==FR_NO_FILE);
        } else {
            expectFile("0:/FULL/PROMOTE.TMP","old default");
            assert(f_unlink("0:/FULL/PROMOTE.TMP")==FR_OK);
        }
        if (cut==1 || cut==2) {
            char snapshot[4096]{};
            const int length=std::snprintf(snapshot,sizeof snapshot,"%s.cut-%u",imagePath,cut);
            assert(length>0 && static_cast<size_t>(length)<sizeof snapshot);
            std::ofstream image(snapshot,std::ios::binary|std::ios::trunc);
            image.write(reinterpret_cast<const char*>(disk.data()),disk.size());
            assert(image);
        }
        if (cut<3) {
            assert(f_mount(nullptr,"0:",0)==FR_OK);
            disk=original;
            assert(f_mount(&fs,"0:",1)==FR_OK);
        }
    }
}
int main(int argc,char** argv){
    assert(argc==2);std::ifstream input(argv[1],std::ios::binary);assert(input);
    disk.assign(std::istreambuf_iterator<char>(input),{});input.close();
    FATFS fs{};assert(f_mount(&fs,"0:",1)==FR_OK);
    verifyBootExchange(fs);
    verifyCrossSectorBootExchange(fs,argv[1]);
    assert(f_mkdir("0:/dir")==FR_OK);assert(f_mkdir("0:/parent")==FR_OK);
    makeFile("0:/dir/meaningfully-long-name.txt","original");makeFile("0:/dir/empty","");
    FF_OBJECT root{},held{},file{},empty{},after{},parent{};
    assert(f_object_root(&fs,&root)==FR_OK);
    assert(f_object_mkdir(&root,"retained-root-child")==FR_OK);
    FF_OBJECT rootChild{},rootAgain{};
    assert(f_object_lookup(&root,"retained-root-child",&rootChild)==FR_OK);
    assert(f_object_parent(&rootChild,&rootAgain)==FR_OK && rootAgain.object.sclust==root.object.sclust);
    assert(f_object_lookup(&root,"dir",&held)==FR_OK);
    assert(f_object_lookup(&held,"meaningfully-long-name.txt",&file)==FR_OK);
    assert(f_object_lookup(&held,"empty",&empty)==FR_OK && empty.object.sclust==0);
    assert(file.entry_sector!=empty.entry_sector || file.entry_offset!=empty.entry_offset);
    // Rename keeps the original directory cluster authoritative; an adversarial
    // directory at the opening name must not affect direct child lookup.
    assert(f_rename("0:/dir","0:/parent/moved")==FR_OK);assert(f_mkdir("0:/dir")==FR_OK);
    makeFile("0:/dir/meaningfully-long-name.txt","replacement");
    assert(f_object_lookup(&held,"meaningfully-long-name.txt",&after)==FR_OK);
    assert(file.entry_sector==after.entry_sector && file.entry_offset==after.entry_offset);
    assert(f_object_parent(&held,&parent)==FR_OK);
    FF_OBJECT expectedParent{};assert(f_object_lookup(&root,"parent",&expectedParent)==FR_OK);
    assert(parent.object.sclust==expectedParent.object.sclust);
    FIL first{},second{};assert(f_object_open(&file,&first,FA_READ|FA_WRITE)==FR_OK);
    assert(f_object_open(&file,&second,FA_READ)==FR_OK);
    char bytes[32]{};UINT count=0;
    assert(f_read(&first,bytes,8,&count)==FR_OK && count==8 && !std::memcmp(bytes,"original",8));
    assert(f_read(&second,bytes,8,&count)==FR_OK && count==8 && !std::memcmp(bytes,"original",8));
    assert(f_write(&first,"-tail",5,&count)==FR_OK && count==5);assert(f_sync(&first)==FR_OK);
    assert(f_object_info(&file,&after)==FR_OK && after.object.objsize==13);
    assert(f_close(&second)==FR_OK && f_close(&first)==FR_OK);
    assert(f_object_open(&file,&first,FA_READ)==FR_OK);
    assert(f_read(&first,bytes,13,&count)==FR_OK && count==13 && !std::memcmp(bytes,"original-tail",13));
    FF_OBJECT fromFile{};assert(f_object_from_file(&first,&fromFile)==FR_OK && fromFile.entry_sector==file.entry_sector && fromFile.entry_offset==file.entry_offset);
    assert(f_close(&first)==FR_OK);
    DIR directoryA{},directoryB{};assert(f_object_opendir(&held,&directoryA)==FR_OK && f_object_opendir(&held,&directoryB)==FR_OK);
    FILINFO a{},b{};assert(f_readdir(&directoryA,&a)==FR_OK && f_readdir(&directoryB,&b)==FR_OK && !std::strcmp(a.fname,b.fname));
    assert(f_closedir(&directoryA)==FR_OK && f_closedir(&directoryB)==FR_OK);
    FIL created{};assert(f_object_create(&held,"Fresh retained child.txt",&created,FA_READ|FA_WRITE)==FR_OK);
    assert(f_write(&created,"created",7,&count)==FR_OK && count==7);assert(f_sync(&created)==FR_OK);
    assert(f_close(&created)==FR_OK);
    assert(f_object_create(&held,"fresh RETAINED child.TXT",&created,FA_WRITE)==FR_EXIST && !created.obj.fs);
    assert(f_object_lookup(&held,"Fresh retained child.txt",&after)==FR_OK);
    assert(f_object_open(&after,&created,FA_READ)==FR_OK);
    assert(f_read(&created,bytes,7,&count)==FR_OK && count==7 && !std::memcmp(bytes,"created",7));
    assert(f_close(&created)==FR_OK);
    assert(f_stat("0:/parent/moved/Fresh retained child.txt",nullptr)==FR_OK);
    assert(f_stat("0:/dir/Fresh retained child.txt",nullptr)==FR_NO_FILE);
    assert(f_object_create(&held,"bad/name",&created,FA_WRITE)==FR_INVALID_NAME && !created.obj.fs);
    assert(f_object_create(&held,"empty",&created,FA_WRITE)==FR_EXIST && !created.obj.fs);
    assert(f_object_mkdir(&held,"New retained directory")==FR_OK);
    assert(f_stat("0:/parent/moved/New retained directory",nullptr)==FR_OK);
    assert(f_stat("0:/dir/New retained directory",nullptr)==FR_NO_FILE);
    assert(f_object_mkdir(&held,"new RETAINED directory")==FR_EXIST);
    assert(f_object_mkdir(&held,"bad/name")==FR_INVALID_NAME);
    assert(f_object_mkdir(&file,"child")==FR_NO_PATH);
    FF_OBJECT made{};assert(f_object_lookup(&held,"New retained directory",&made)==FR_OK);
    assert(f_object_parent(&made,&after)==FR_OK && after.object.sclust==held.object.sclust);
    assert(f_object_rename(&held,"Fresh retained child.txt",&rootChild,"A renamed child.txt")==FR_OK);
    assert(f_stat("0:/retained-root-child/A renamed child.txt",nullptr)==FR_OK);
    assert(f_object_rename(&rootChild,"A renamed child.txt",&held,"empty")==FR_EXIST);
    assert(f_object_rename(&rootChild,"A renamed child.txt",&held,"Fresh retained child.txt")==FR_OK);
    assert(f_object_unlink(&held,"FRESH retained CHILD.TXT")==FR_OK);
    assert(f_stat("0:/parent/moved/Fresh retained child.txt",nullptr)==FR_NO_FILE);
    assert(f_object_unlink(&root,"parent")==FR_DENIED); // nonempty directory
    assert(f_object_unlink(&held,"New retained directory")==FR_OK);
    assert(f_object_mkdir(&held,"move directory")==FR_OK);
    assert(f_object_rename(&held,"move directory",&rootChild,"moved directory")==FR_OK);
    assert(f_object_lookup(&rootChild,"moved directory",&made)==FR_OK);
    assert(f_object_parent(&made,&after)==FR_OK && after.object.sclust==rootChild.object.sclust);
    assert(f_object_unlink(&rootChild,"moved directory")==FR_OK);
    assert(f_object_unlink(&held,"bad/name")==FR_INVALID_NAME);
    assert(f_object_unlink(&file,"child")==FR_NO_PATH);
    assert(f_object_lookup(&file,"child",&after)==FR_NO_PATH && !after.object.fs);
    for(const char* invalid: {".","..","child/name","child\\name","0:name","name\nrest"})assert(f_object_lookup(&held,invalid,&after)==FR_INVALID_NAME && !after.object.fs);
    FF_OBJECT stale=file;--stale.object.id;
    assert(f_object_open(&stale,&first,FA_READ)==FR_INVALID_OBJECT && !first.obj.fs);
    assert(f_object_open(&file,&first,FA_CREATE_ALWAYS|FA_WRITE)==FR_INVALID_PARAMETER && !first.obj.fs);
    fs.winsect=LBA_t(-1);failRead=true;
    assert(f_object_lookup(&held,"empty",&after)==FR_DISK_ERR && !after.object.fs);
    assert(f_object_open(&file,&first,FA_READ)==FR_DISK_ERR && !first.obj.fs);
    failRead=false;
    assert(f_mount(nullptr,"0:",0)==FR_OK);
    std::ofstream output(argv[1],std::ios::binary|std::ios::trunc);output.write(reinterpret_cast<char*>(disk.data()),disk.size());assert(output);output.close();
    std::puts("FAT_OBJECT_ADAPTER_PASS component-identity/rename/LFN/parent/exact-open/offsets/fsync/errors");
}

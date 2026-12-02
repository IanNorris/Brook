/* Brook object adapter, included after the unmodified FatFs translation unit.
 * It uses the same configuration and LFN workspace as that implementation.
 * No process-global cdir changes and no reconstruction of an opening path.
 */
#include "fatfs_object.h"
#include <stdint.h>

/* These are Brook's current configurations. Changing them requires adapting
 * share-lock/volume-lock/exFAT allocation handling, never silently omitting it.
 */
#if FF_FS_EXFAT || FF_FS_LOCK || FF_FS_REENTRANT || FF_FS_READONLY
#error "Adapt Brook's retained-object adapter before changing FatFs lifetime/configuration"
#endif

static FRESULT object_validate (const FF_OBJECT* object, FATFS** fs)
{
    FFOBJID validation;
    if (!object) return FR_INVALID_OBJECT;
    validation = object->object;
    return validate(&validation, fs);
}

FRESULT f_object_root (FATFS* fs, FF_OBJECT* out)
{
    if (!out) return FR_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    if (!fs || !fs->fs_type) return FR_INVALID_OBJECT;
    out->object.fs = fs;
    out->object.id = fs->id;
    out->object.attr = AM_DIR;
    return FR_OK;
}

FRESULT f_object_boot_feature_target (FATFS* fs, const TCHAR* path, int approval_only)
{
    DIR candidate;
    FRESULT res;
    DEF_NAMEBUFF
    while (IsSeparator(*path)) ++path;
    if (IsTerminator(*path)) return FR_OK;
    memset(&candidate, 0, sizeof candidate);
    candidate.obj.fs = fs;
    INIT_NAMEBUFF(fs);
    res = create_name(&candidate, &path);
    if (res == FR_OK && (candidate.fn[NSFLAG] & NS_LAST)) {
        static const char* const reserved[] = {
            "FEATL0  CFG", "FEATL1  CFG", "FEATR0  CFG",
            "FEATR1  CFG", "FEATJ0  BIN", "FEATJ1  BIN", "FEATHISTBIN"
        };
        if (!memcmp(candidate.fn, "BOOTAPRVBIN", 11)) res = FR_DENIED;
        for (unsigned i = 0; !approval_only && res == FR_OK && i < sizeof reserved / sizeof reserved[0]; ++i) {
            if (!memcmp(candidate.fn, reserved[i], 11)) {
                res = FR_DENIED;
                break;
            }
        }
    }
    FREE_NAMEBUFF();
    return res;
}

FRESULT f_object_lookup (const FF_OBJECT* parent, const TCHAR* name, FF_OBJECT* out)
{
    FATFS* fs;
    FRESULT res;
    DIR directory;
    const TCHAR* cursor = name;
    unsigned length = 0;
    DEF_NAMEBUFF
    if (!out) return FR_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    if (!name || !name[0]) return FR_INVALID_NAME;
    for (; name[length]; ++length) {
        if (IsSeparator(name[length]) || name[length] == ':' ||
            (unsigned)name[length] < 0x20 || length >= 255) return FR_INVALID_NAME;
    }
    if ((name[0] == '.' && !name[1]) ||
        (name[0] == '.' && name[1] == '.' && !name[2])) return FR_INVALID_NAME;
    res = object_validate(parent, &fs);
    if (res != FR_OK) return res;
    if (!(parent->object.attr & AM_DIR)) return FR_NO_PATH;
    memset(&directory, 0, sizeof directory);
    directory.obj.fs = fs;
    directory.obj.sclust = parent->object.sclust;
    INIT_NAMEBUFF(fs);
    res = create_name(&directory, &cursor);
    if (res == FR_OK && !(directory.fn[NSFLAG] & NS_LAST)) res = FR_INVALID_NAME;
    if (res == FR_OK) res = dir_find(&directory);
    if (res == FR_OK) {
        out->object.fs = fs;
        out->object.id = fs->id;
        out->object.attr = directory.obj.attr;
        out->object.sclust = ld_clust(fs, directory.dir);
        out->object.objsize = ld_32(directory.dir + DIR_FileSize);
        out->parent_cluster = parent->object.sclust;
        out->directory_offset = directory.dptr;
        out->entry_sector = directory.sect;
        out->entry_offset = (WORD)(directory.dptr % SS(fs));
    }
    FREE_NAMEBUFF();
    return res;
}

FRESULT f_object_from_directory (const DIR* directory, FF_OBJECT* out)
{
    FATFS* fs;
    FRESULT res;
    FFOBJID validation;
    if (!out) return FR_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    if (!directory) return FR_INVALID_OBJECT;
    validation = directory->obj;
    res = validate(&validation, &fs);
    if (res != FR_OK) return res;
    out->object.fs = fs;
    out->object.id = fs->id;
    out->object.sclust = directory->obj.sclust;
    out->object.attr = AM_DIR;
    return FR_OK;
}

FRESULT f_object_from_file (const FIL* file, FF_OBJECT* out)
{
    FATFS* fs;
    FRESULT res;
    uintptr_t offset;
    FFOBJID validation;
    if (!out) return FR_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    if (!file) return FR_INVALID_OBJECT;
    validation = file->obj;
    res = validate(&validation, &fs);
    if (res != FR_OK) return res;
    offset = (uintptr_t)file->dir_ptr - (uintptr_t)fs->win;
    if (!file->dir_sect || offset >= SS(fs) || offset % SZDIRE) return FR_INVALID_OBJECT;
    out->object = file->obj;
    out->entry_sector = file->dir_sect;
    out->entry_offset = (WORD)offset;
    return FR_OK;
}

FRESULT f_object_info (const FF_OBJECT* object, FF_OBJECT* out)
{
    FATFS* fs;
    FRESULT res;
    BYTE* entry;
    FF_OBJECT result;
    if (!out) return FR_INVALID_PARAMETER;
    /* Permit in-place refresh without clearing the borrowed input first. */
    if (!object) { memset(out, 0, sizeof *out); return FR_INVALID_OBJECT; }
    result = *object;
    res = object_validate(object, &fs);
    if (res != FR_OK) { memset(out, 0, sizeof *out); return res; }
    if (object->object.attr & AM_DIR) { *out = result; return FR_OK; }
    if (!object->entry_sector || object->entry_offset > SS(fs) - SZDIRE ||
        object->entry_offset % SZDIRE) { memset(out, 0, sizeof *out); return FR_INVALID_OBJECT; }
    res = move_window(fs, object->entry_sector);
    if (res != FR_OK) { memset(out, 0, sizeof *out); return res; }
    entry = fs->win + object->entry_offset;
    if (!entry[DIR_Name] || entry[DIR_Name] == DDEM || (entry[DIR_Attr] & (AM_DIR | AM_VOL))) {
        memset(out, 0, sizeof *out); return FR_INVALID_OBJECT;
    }
    result.object.attr = entry[DIR_Attr];
    result.object.sclust = ld_clust(fs, entry);
    result.object.objsize = ld_32(entry + DIR_FileSize);
    *out = result;
    return FR_OK;
}

FRESULT f_object_parent (const FF_OBJECT* object, FF_OBJECT* out)
{
    FATFS* fs;
    FRESULT res;
    DIR directory;
    DWORD cluster;
    if (!out) return FR_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    res = object_validate(object, &fs);
    if (res != FR_OK) return res;
    if (!(object->object.attr & AM_DIR)) return FR_NO_PATH;
    if (!object->object.sclust) return f_object_root(fs, out);
    memset(&directory, 0, sizeof directory);
    directory.obj.fs = fs;
    directory.obj.sclust = object->object.sclust;
    res = dir_sdi(&directory, SZDIRE);
    if (res == FR_OK) res = move_window(fs, directory.sect);
    if (res != FR_OK) return res;
    if (memcmp(directory.dir, "..         ", 11) || !(directory.dir[DIR_Attr] & AM_DIR)) return FR_INT_ERR;
    cluster = ld_clust(fs, directory.dir);
    if (fs->fs_type == FS_FAT32 && cluster == (DWORD)fs->dirbase) cluster = 0;
    if (cluster && (cluster < 2 || cluster >= fs->n_fatent)) return FR_INT_ERR;
    out->object.fs = fs;
    out->object.id = fs->id;
    out->object.attr = AM_DIR;
    out->object.sclust = cluster;
    return FR_OK;
}

FRESULT f_object_opendir (const FF_OBJECT* object, DIR* out)
{
    FATFS* fs;
    FRESULT res;
    if (!out) return FR_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    res = object_validate(object, &fs);
    if (res != FR_OK) return res;
    if (!(object->object.attr & AM_DIR)) return FR_NO_PATH;
    out->obj = object->object;
    res = dir_sdi(out, 0);
    if (res != FR_OK) out->obj.fs = 0;
    return res;
}

FRESULT f_object_open (const FF_OBJECT* object, FIL* out, BYTE mode)
{
    FF_OBJECT current;
    FRESULT res;
    if (!out) return FR_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    if (!(mode & (FA_READ | FA_WRITE)) || (mode & ~(FA_READ | FA_WRITE))) return FR_INVALID_PARAMETER;
    res = f_object_info(object, &current);
    if (res != FR_OK) return res;
    if (current.object.attr & AM_DIR) return FR_DENIED;
    if ((current.object.attr & AM_RDO) && (mode & FA_WRITE)) return FR_DENIED;
    out->obj = current.object;
    out->dir_sect = current.entry_sector;
    out->dir_ptr = current.object.fs->win + current.entry_offset;
    out->flag = mode;
    /* fptr, sect, err, sector buffer and configured fast-seek state are zeroed
       just as on an ordinary existing-file f_open. No create/truncate/append
       flags or share locks are acquired here. */
    return FR_OK;
}

/* g_fatLock and the outer VFS namespace transaction are held by the caller.
 * Register only an absent child of this retained directory; do not resolve an
 * absolute or remembered pathname. Bookkeeping must be allocated beforehand. */
FRESULT f_object_create (const FF_OBJECT* parent, const TCHAR* name, FIL* out, BYTE mode)
{
    FATFS* fs; FRESULT res; DIR directory; const TCHAR* cursor=name; unsigned length=0;
    DEF_NAMEBUFF
    if (!out) return FR_INVALID_PARAMETER;
    memset(out,0,sizeof *out);
    if (!(mode & (FA_READ|FA_WRITE)) || (mode & ~(FA_READ|FA_WRITE))) return FR_INVALID_PARAMETER;
    if (!name || !name[0]) return FR_INVALID_NAME;
    for (;name[length];++length)
        if (IsSeparator(name[length]) || name[length]==':' || (unsigned)name[length]<0x20 || length>=255) return FR_INVALID_NAME;
    if ((name[0]=='.'&&!name[1]) || (name[0]=='.'&&name[1]=='.'&&!name[2])) return FR_INVALID_NAME;
    res=object_validate(parent,&fs);if(res!=FR_OK)return res;
    if (!(parent->object.attr&AM_DIR))return FR_NO_PATH;
    memset(&directory,0,sizeof directory);directory.obj.fs=fs;directory.obj.sclust=parent->object.sclust;
    INIT_NAMEBUFF(fs);
    res=create_name(&directory,&cursor);
    if(res==FR_OK && !(directory.fn[NSFLAG]&NS_LAST))res=FR_INVALID_NAME;
    if(res==FR_OK)res=dir_find(&directory);
    if(res==FR_OK)res=FR_EXIST;
    else if(res==FR_NO_FILE)res=dir_register(&directory);
    if(res==FR_OK){
        DWORD time=GET_FATTIME();
        st_32(directory.dir+DIR_CrtTime,time);st_32(directory.dir+DIR_ModTime,time);
        directory.dir[DIR_Attr]=AM_ARC;st_clust(fs,directory.dir,0);
        st_32(directory.dir+DIR_FileSize,0);fs->wflag=1;
        out->obj.fs=fs;out->obj.id=fs->id;out->obj.attr=AM_ARC;
        out->dir_sect=fs->winsect;out->dir_ptr=directory.dir;out->flag=mode|FA_MODIFIED;
    }
    FREE_NAMEBUFF();
    return res;
}

/* Create only beneath the retained parent, under the FAT and namespace locks.
 * FAT12/16/32 use dot entries; unsupported filesystem formats fail closed. */
FRESULT f_object_mkdir (const FF_OBJECT* parent, const TCHAR* name)
{
    FATFS* fs; FRESULT res; DIR directory; FFOBJID object;
    const TCHAR* cursor=name; unsigned length=0; DWORD cluster=0, tm;
    DEF_NAMEBUFF
    if(!name || !name[0])return FR_INVALID_NAME;
    for(;name[length];++length)
        if(IsSeparator(name[length]) || name[length]==':' || (unsigned)name[length]<0x20 || length>=255)return FR_INVALID_NAME;
    if((name[0]=='.'&&!name[1]) || (name[0]=='.'&&name[1]=='.'&&!name[2]))return FR_INVALID_NAME;
    res=object_validate(parent,&fs);if(res!=FR_OK)return res;
    if(!(parent->object.attr&AM_DIR))return FR_NO_PATH;
    if(fs->fs_type!=FS_FAT12 && fs->fs_type!=FS_FAT16 && fs->fs_type!=FS_FAT32)return FR_DENIED;
    memset(&directory,0,sizeof directory);directory.obj.fs=fs;directory.obj.sclust=parent->object.sclust;
    INIT_NAMEBUFF(fs);
    res=create_name(&directory,&cursor);
    if(res==FR_OK && !(directory.fn[NSFLAG]&NS_LAST))res=FR_INVALID_NAME;
    if(res==FR_OK)res=dir_find(&directory);
    if(res==FR_OK)res=FR_EXIST;
    else if(res==FR_NO_FILE) {
        memset(&object,0,sizeof object);object.fs=fs;
        cluster=create_chain(&object,0);
        if(cluster==0)res=FR_DENIED;
        else if(cluster==1)res=FR_INT_ERR;
        else if(cluster==0xffffffff)res=FR_DISK_ERR;
        else {
            res=dir_clear(fs,cluster);tm=GET_FATTIME();
            if(res==FR_OK) {
                memset(fs->win+DIR_Name,' ',11);fs->win[DIR_Name]='.';fs->win[DIR_Attr]=AM_DIR;
                st_32(fs->win+DIR_ModTime,tm);st_clust(fs,fs->win,cluster);
                memcpy(fs->win+SZDIRE,fs->win,SZDIRE);fs->win[SZDIRE+1]='.';
                st_clust(fs,fs->win+SZDIRE,directory.obj.sclust);fs->wflag=1;
                res=dir_register(&directory);
            }
            if(res==FR_OK) {
                st_32(directory.dir+DIR_CrtTime,tm);st_32(directory.dir+DIR_ModTime,tm);
                st_clust(fs,directory.dir,cluster);directory.dir[DIR_Attr]=AM_DIR;fs->wflag=1;
                res=sync_fs(fs);
            } else {
                FRESULT cleanup=remove_chain(&object,cluster,0);
                if(res!=FR_DISK_ERR && cleanup!=FR_OK)res=cleanup;
            }
        }
    }
    FREE_NAMEBUFF();return res;
}

/* Remove by retained parent, never by a reconstructed absolute path. The VFS
 * owns alias and type checks; FatFs still validates the entry and emptiness. */
FRESULT f_object_unlink (const FF_OBJECT* parent, const TCHAR* name)
{
    FATFS* fs; FRESULT res; DIR directory, child; DWORD cluster;
    const TCHAR* cursor=name; unsigned length=0;
    DEF_NAMEBUFF
    if(!name || !name[0])return FR_INVALID_NAME;
    for(;name[length];++length)
        if(IsSeparator(name[length]) || name[length]==':' || (unsigned)name[length]<0x20 || length>=255)return FR_INVALID_NAME;
    if((name[0]=='.'&&!name[1]) || (name[0]=='.'&&name[1]=='.'&&!name[2]))return FR_INVALID_NAME;
    res=object_validate(parent,&fs);if(res!=FR_OK)return res;
    if(!(parent->object.attr&AM_DIR))return FR_NO_PATH;
    if(fs->fs_type!=FS_FAT12 && fs->fs_type!=FS_FAT16 && fs->fs_type!=FS_FAT32)return FR_DENIED;
    memset(&directory,0,sizeof directory);directory.obj.fs=fs;directory.obj.sclust=parent->object.sclust;
    INIT_NAMEBUFF(fs);
    res=create_name(&directory,&cursor);
    if(res==FR_OK && !(directory.fn[NSFLAG]&NS_LAST))res=FR_INVALID_NAME;
    if(res==FR_OK)res=dir_find(&directory);
    if(res==FR_OK && (directory.obj.attr&AM_RDO))res=FR_DENIED;
    if(res==FR_OK) {
        cluster=ld_clust(fs,directory.dir);
        if(directory.obj.attr&AM_DIR) {
            memset(&child,0,sizeof child);child.obj.fs=fs;child.obj.sclust=cluster;
            res=dir_sdi(&child,0);
            if(res==FR_OK) {
                res=DIR_READ_FILE(&child);
                if(res==FR_OK)res=FR_DENIED;
                else if(res==FR_NO_FILE)res=FR_OK;
            }
        }
        if(res==FR_OK)res=dir_remove(&directory);
        if(res==FR_OK && cluster)res=remove_chain(&directory.obj,cluster,0);
        if(res==FR_OK)res=sync_fs(fs);
    }
    FREE_NAMEBUFF();return res;
}

/* Same-volume move to an absent name, using FatFs' ordinary FAT rename order.
 * This is not power-fail atomic; the checker must run after an unclean boot. */
FRESULT f_object_rename (const FF_OBJECT* old_parent, const TCHAR* old_name,
                         const FF_OBJECT* new_parent, const TCHAR* new_name)
{
    FATFS *fs, *new_fs; FRESULT res; DIR source, destination;
    const TCHAR *cursor; unsigned length; BYTE entry[SZDIRE], *dir;
    DEF_NAMEBUFF
    if(!old_name || !new_name || !old_name[0] || !new_name[0])return FR_INVALID_NAME;
    for(unsigned which=0;which<2;++which) {
        const TCHAR* name=which?new_name:old_name;
        for(length=0;name[length];++length)
            if(IsSeparator(name[length]) || name[length]==':' || (unsigned)name[length]<0x20 || length>=255)return FR_INVALID_NAME;
        if((name[0]=='.'&&!name[1]) || (name[0]=='.'&&name[1]=='.'&&!name[2]))return FR_INVALID_NAME;
    }
    res=object_validate(old_parent,&fs);if(res!=FR_OK)return res;
    res=object_validate(new_parent,&new_fs);if(res!=FR_OK)return res;
    if(fs!=new_fs)return FR_INVALID_DRIVE;
    if(!(old_parent->object.attr&AM_DIR) || !(new_parent->object.attr&AM_DIR))return FR_NO_PATH;
    if(fs->fs_type!=FS_FAT12 && fs->fs_type!=FS_FAT16 && fs->fs_type!=FS_FAT32)return FR_DENIED;
    memset(&source,0,sizeof source);source.obj.fs=fs;source.obj.sclust=old_parent->object.sclust;
    memset(&destination,0,sizeof destination);destination.obj.fs=fs;destination.obj.sclust=new_parent->object.sclust;
    INIT_NAMEBUFF(fs);
    cursor=old_name;res=create_name(&source,&cursor);
    if(res==FR_OK && !(source.fn[NSFLAG]&NS_LAST))res=FR_INVALID_NAME;
    if(res==FR_OK)res=dir_find(&source);
    if(res==FR_OK)memcpy(entry,source.dir,SZDIRE);
    /* Reject a damaged dot-dot entry before publishing another name. */
    if(res==FR_OK && (entry[DIR_Attr]&AM_DIR) && old_parent->object.sclust!=new_parent->object.sclust) {
        LBA_t sector=clst2sect(fs,ld_clust(fs,entry));
        if(!sector)res=FR_INT_ERR;
        else {
            res=move_window(fs,sector);dir=fs->win+SZDIRE;
            if(res==FR_OK && (dir[0]!='.' || dir[1]!='.' || !(dir[DIR_Attr]&AM_DIR)))res=FR_INT_ERR;
        }
    }
    if(res==FR_OK) {
        cursor=new_name;res=create_name(&destination,&cursor);
        if(res==FR_OK && !(destination.fn[NSFLAG]&NS_LAST))res=FR_INVALID_NAME;
        if(res==FR_OK)res=dir_find(&destination);
        if(res==FR_OK)res=FR_EXIST;
        else if(res==FR_NO_FILE)res=dir_register(&destination);
    }
    if(res==FR_OK) {
        dir=destination.dir;memcpy(dir+13,entry+13,SZDIRE-13);
        dir[DIR_Attr]=entry[DIR_Attr];if(!(dir[DIR_Attr]&AM_DIR))dir[DIR_Attr]|=AM_ARC;
        fs->wflag=1;
        if((dir[DIR_Attr]&AM_DIR) && source.obj.sclust!=destination.obj.sclust) {
            LBA_t sector=clst2sect(fs,ld_clust(fs,dir));
            if(!sector)res=FR_INT_ERR;
            else {
                res=move_window(fs,sector);dir=fs->win+SZDIRE;
                if(res==FR_OK && (dir[0]!='.' || dir[1]!='.' || !(dir[DIR_Attr]&AM_DIR)))res=FR_INT_ERR;
                if(res==FR_OK){st_clust(fs,dir,destination.obj.sclust);fs->wflag=1;}
            }
        }
        if(res==FR_OK)res=dir_remove(&source);
        if(res==FR_OK)res=sync_fs(fs);
    }
    FREE_NAMEBUFF();return res;
}

static FRESULT object_read_exchange_entry (FATFS* fs, const FF_OBJECT* file, BYTE* entry)
{
    if (!file->entry_sector || file->entry_offset % SZDIRE ||
        file->entry_offset > SS(fs) - SZDIRE)
        return FR_DENIED;
    FRESULT result = move_window(fs, file->entry_sector);
    if (result != FR_OK) return result;
    memcpy(entry, fs->win + file->entry_offset, SZDIRE);
    if (!entry[DIR_Name] || entry[DIR_Name] == DDEM || (entry[DIR_Attr] & (AM_VOL | AM_DIR | AM_RDO)) ||
        !clst2sect(fs, file->object.sclust) || ld_clust(fs, entry) != file->object.sclust ||
        !file->object.objsize || ld_32(entry + DIR_FileSize) != file->object.objsize)
        return FR_DENIED;
    return FR_OK;
}

static FRESULT object_write_exchange_sector (FATFS* fs, LBA_t sector)
{
    /* A write or flush failure has an unknown durable outcome. Drop the
     * window so subsequent readback comes from the device. */
    fs->winsect = (LBA_t)-1;
    if (disk_write(fs->pdrv, fs->win, sector, 1) != RES_OK ||
        disk_ioctl(fs->pdrv, CTRL_SYNC, 0) != RES_OK)
        return FR_DISK_ERR;
    return FR_OK;
}

/* Publish a fully flushed replacement of the default by switching one
 * directory sector. The caller owns the private volume, a fresh short-name
 * PROMOTE.TMP entry, and a separately verified boot backup. */
FRESULT f_object_exchange_file_data (const FF_OBJECT* first, const FF_OBJECT* second)
{
    FATFS *fs, *other;
    FRESULT result = object_validate(first, &fs);
    if (result != FR_OK) return result;
    result = object_validate(second, &other);
    if (result != FR_OK) return result;
    if (fs != other) return FR_INVALID_DRIVE;
    if (first->parent_cluster != second->parent_cluster ||
        first->object.sclust == second->object.sclust)
        return FR_DENIED;
    result = sync_window(fs);
    if (result != FR_OK) return result;

    BYTE first_entry[SZDIRE], second_entry[SZDIRE];
    result = object_read_exchange_entry(fs, first, first_entry);
    if (result != FR_OK) return result;
    result = object_read_exchange_entry(fs, second, second_entry);
    if (result != FR_OK) return result;
    if (memcmp(first_entry, "BOOTX64 EFI", 11) || memcmp(second_entry, "PROMOTE TMP", 11))
        return FR_DENIED;

    const UINT data_size = SZDIRE - DIR_CrtTime10;
    if (first->entry_sector == second->entry_sector) {
        memcpy(fs->win + first->entry_offset + DIR_CrtTime10, second_entry + DIR_CrtTime10, data_size);
        memcpy(fs->win + second->entry_offset + DIR_CrtTime10, first_entry + DIR_CrtTime10, data_size);
        return object_write_exchange_sector(fs, first->entry_sector);
    }

    /* Detach the temporary before publishing it to ensure no allocation
     * chain is referenced by two live directory entries. A cut after
     * detachment can leave an orphan chain, but the default remains either
     * the complete old file or the complete new file. Do not attempt a
     * second mutation after an I/O error. */
    fs->win[second->entry_offset] = DDEM;
    result = object_write_exchange_sector(fs, second->entry_sector);
    if (result != FR_OK) return result;
    result = move_window(fs, first->entry_sector);
    if (result != FR_OK) return result;
    memcpy(fs->win + first->entry_offset + DIR_CrtTime10, second_entry + DIR_CrtTime10, data_size);
    result = object_write_exchange_sector(fs, first->entry_sector);
    if (result != FR_OK) return result;
    result = move_window(fs, second->entry_sector);
    if (result != FR_OK) return result;
    memcpy(fs->win + second->entry_offset, second_entry, SZDIRE);
    memcpy(fs->win + second->entry_offset + DIR_CrtTime10, first_entry + DIR_CrtTime10, data_size);
    return object_write_exchange_sector(fs, second->entry_sector);
}

FRESULT f_object_image_map (FIL* fp, DWORD* table, UINT entries)
{
#if FF_USE_FASTSEEK
    FATFS* fs;
    FRESULT result;
    DWORD cluster, previous = 0, run_start = 0, run_length = 0, steps, needed;
    UINT at = 1;
    if (!fp || !table || entries < 4 || fp->cltbl) return FR_INVALID_PARAMETER;
    result = validate(&fp->obj, &fs);
    if (result != FR_OK) return result;
    if (fp->err) return (FRESULT)fp->err;
    if ((fs->fs_type != FS_FAT16 && fs->fs_type != FS_FAT32) ||
        !fs->csize || !fp->obj.objsize) return FR_INVALID_PARAMETER;
    needed = (DWORD)((fp->obj.objsize - 1) / ((FSIZE_t)fs->csize * SS(fs)) + 1);
    if (needed > fs->n_fatent - 2) return FR_INT_ERR;
    cluster = fp->obj.sclust;
    for (steps = 0; steps < needed; ++steps) {
        DWORD next;
        const DWORD reserved = fs->fs_type == FS_FAT16 ? 0xfff0 : 0x0ffffff0;
        const DWORD eoc = fs->fs_type == FS_FAT16 ? 0xfff8 : 0x0ffffff8;
        if (cluster < 2 || cluster >= fs->n_fatent || cluster >= reserved) return FR_INT_ERR;
        if (!run_length) {
            if (at + 2 >= entries) return FR_NOT_ENOUGH_CORE;
            run_start = cluster; run_length = 1;
        } else if (cluster == previous + 1) {
            ++run_length;
        } else {
            table[at++] = run_length; table[at++] = run_start;
            if (at + 2 >= entries) return FR_NOT_ENOUGH_CORE;
            run_start = cluster; run_length = 1;
        }
        next = get_fat(&fp->obj, cluster);
        if (next == 0xffffffff) return FR_DISK_ERR;
        if (steps + 1 == needed) {
            if (next < eoc) return FR_INT_ERR; /* no hidden allocation tail */
        } else {
            if (next < 2 || next >= fs->n_fatent || next >= reserved ||
                next == cluster || (steps && next == previous)) return FR_INT_ERR;
        }
        previous = cluster; cluster = next;
    }
    table[at++] = run_length; table[at++] = run_start; table[at++] = 0;
    table[0] = at; fp->cltbl = table;
    return FR_OK;
#else
    (void)fp; (void)table; (void)entries;
    return FR_INVALID_PARAMETER;
#endif
}

/* Snapshot at most one panic journal's sectors. The retained CLMT has already
 * been constructed under the FAT mutex; never traverse FAT chains at panic
 * time. The caller must hold the file lease for the lifetime of the map. */
FRESULT f_object_image_sectors (FIL* fp, UINT map_entries, uint64_t* out, UINT sectors)
{
#if FF_USE_FASTSEEK
    FATFS* fs; FRESULT result; LBA_t disk_sectors=0; uint64_t mapped[258];
    UINT i, n=0, at; DWORD clusters=0, needed, entries;
    if (!out || !sectors || sectors>258) return FR_INVALID_PARAMETER;
    for (i=0;i<sectors;++i) out[i]=0;
    if (!fp || !fp->cltbl || map_entries<4 || fp->obj.objsize!=(FSIZE_t)sectors*512)
        return FR_INVALID_PARAMETER;
    result=validate(&fp->obj,&fs);if(result!=FR_OK)return result;
    if(fp->err)return (FRESULT)fp->err;
    if((fs->fs_type!=FS_FAT16 && fs->fs_type!=FS_FAT32) || SS(fs)!=512 ||
       !fs->csize || (fs->csize & (fs->csize-1)) || fs->n_fatent<3)
        return FR_INVALID_PARAMETER;
    if(disk_ioctl(fs->pdrv,GET_SECTOR_COUNT,&disk_sectors)!=RES_OK || !disk_sectors)
        return FR_DISK_ERR;
    needed=(DWORD)(((uint64_t)sectors+fs->csize-1)/fs->csize);
    entries=fp->cltbl[0];
    if(entries<4 || entries>map_entries || (entries&1) || fp->cltbl[entries-1]!=0)
        return FR_INT_ERR;
    for(at=1;at+1<entries-1;at+=2) {
        const DWORD length=fp->cltbl[at],first=fp->cltbl[at+1];
        const DWORD reserved=fs->fs_type==FS_FAT16?0xfff0:0x0ffffff0;
        DWORD k;
        if(!length || length>needed-clusters || first<2 || first>=reserved || first>=fs->n_fatent ||
           length>fs->n_fatent-first || length>reserved-first)return FR_INT_ERR;
        for(k=0;k<length;++k) {
            const DWORD cluster=first+k;
            const uint64_t base=(uint64_t)fs->database+(uint64_t)fs->csize*(cluster-2);
            LBA_t actual=clst2sect(fs,cluster);UINT j;
            if(!actual || (uint64_t)actual!=base || base>=disk_sectors || fs->csize>disk_sectors-base)
                return FR_INT_ERR;
            for(j=0;j<fs->csize && n<sectors;++j) {
                UINT previous;const uint64_t sector=base+j;
                for(previous=0;previous<n;++previous)if(mapped[previous]==sector)return FR_INT_ERR;
                mapped[n++]=sector;
            }
        }
        clusters+=length;
    }
    if(at!=entries-1 || clusters!=needed || n!=sectors)return FR_INT_ERR;
    for(i=0;i<sectors;++i)out[i]=mapped[i];
    return FR_OK;
#else
    (void)fp;(void)map_entries;(void)out;(void)sectors;
    return FR_INVALID_PARAMETER;
#endif
}

FRESULT f_object_guard_sector (FIL* fp, LBA_t* out)
{
    FATFS* fs;
    if (!fp || !out || !fp->cltbl || fp->obj.objsize != 128) return FR_INVALID_PARAMETER;
    *out = 0;
    FRESULT result = validate(&fp->obj, &fs);
    if (result != FR_OK) return result;
    if (fp->err) return (FRESULT)fp->err;
    if ((fs->fs_type != FS_FAT16 && fs->fs_type != FS_FAT32) || SS(fs) != 512 ||
        !fs->csize || fp->obj.sclust < 2 || fp->obj.sclust >= fs->n_fatent ||
        fp->cltbl[0] != 4 || fp->cltbl[1] != 1 ||
        fp->cltbl[2] != fp->obj.sclust || fp->cltbl[3] != 0) return FR_INVALID_PARAMETER;
    uint64_t expected = (uint64_t)fs->database + (uint64_t)fs->csize * (fp->obj.sclust - 2);
    if (expected > (uint64_t)((LBA_t)-1)) return FR_INT_ERR;
    LBA_t sector = clst2sect(fs, fp->obj.sclust);
    if (!sector || sector < fs->database || sector != expected) return FR_INT_ERR;
    *out = sector;
    return FR_OK;
}

FRESULT f_object_guard_readback (FIL* fp, BYTE out[128])
{
    if (!fp || !out || (fp->flag & FA_MODIFIED)) return FR_INVALID_PARAMETER;
    LBA_t sector;
    FRESULT result = f_object_guard_sector(fp, &sector);
    if (result != FR_OK) return result;
    BYTE scratch[512];
    if (disk_read(fp->obj.fs->pdrv, scratch, sector, 1) != RES_OK) return FR_DISK_ERR;
    memcpy(out, scratch, 128);
    return FR_OK;
}

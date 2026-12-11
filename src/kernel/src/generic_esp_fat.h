#pragma once
#include "../../shared/update/generic_esp_publish.h"
extern "C" {
#include "ff.h"
}

namespace brook::install_boot::esp_update {

// Called while the private FatFs transaction holds the filesystem lock.
class FatBackend {
public:
    using SyncDevice = bool (*)(void*);
    FatBackend(const char* drive, SyncDevice sync, void* context)
        : drive_(drive[0]), sync_(sync), context_(context) {}

    bool Sync() { return sync_ && sync_(context_); }

    ReadStatus ReadSmall(File id, uint8_t* output, size_t capacity, size_t& size) {
        Path path(drive_, id);
        FIL file{};
        size = 0;
        const auto opened = f_open(&file, path.bytes, FA_READ);
        if (opened == FR_NO_FILE) return ReadStatus::Missing;
        if (opened != FR_OK) return ReadStatus::IoError;
        const auto bytes = f_size(&file);
        const bool bounded = bytes <= capacity;
        UINT count = 0;
        const bool read = bounded && f_read(&file, output, static_cast<UINT>(bytes), &count) == FR_OK &&
            count == bytes;
        if (f_close(&file) != FR_OK) return ReadStatus::IoError;
        if (!bounded) return ReadStatus::Invalid;
        if (!read) return ReadStatus::IoError;
        size = count;
        return ReadStatus::Ok;
    }

    bool ReadBank(unsigned bank, uint8_t* output) {
        if (bank >= GuardSlotCount) return false;
        Path path(drive_, File::Journal);
        FIL file{};
        if (f_open(&file, path.bytes, FA_READ) != FR_OK) return false;
        UINT count = 0;
        const bool read = f_size(&file) == GuardSlotCount * GuardSlotSectorBytes &&
            f_lseek(&file, bank * GuardSlotSectorBytes) == FR_OK &&
            f_read(&file, output, GuardSlotSectorBytes, &count) == FR_OK && count == GuardSlotSectorBytes;
        const bool closed = f_close(&file) == FR_OK;
        return read && closed;
    }

    bool Hash(File id, uint64_t expected, uint8_t* scratch, size_t capacity, FileDigest& result) {
        if (!capacity || expected > PairInitrdMax) return false;
        Path path(drive_, id);
        FIL file{};
        if (f_open(&file, path.bytes, FA_READ) != FR_OK) return false;
        const auto bytes = f_size(&file);
        bool read = bytes == expected;
        BrookSha256 hash{};
        BrookShaInit(&hash);
        for (uint64_t offset = 0; read && offset < bytes;) {
            const auto n = static_cast<UINT>(bytes - offset < capacity ? bytes - offset : capacity);
            UINT count = 0;
            read = f_read(&file, scratch, n, &count) == FR_OK && count == n;
            if (read) BrookShaAdd(&hash, scratch, n);
            offset += n;
        }
        const bool closed = f_close(&file) == FR_OK;
        if (!read || !closed) return false;
        result.bytes = bytes;
        BrookShaFinish(&hash, result.hash.bytes);
        return true;
    }

    bool Write(File id, Buffer bytes) {
        if (!bytes.bytes || !bytes.size || bytes.size > PairInitrdMax ||
            id == File::Config || id == File::BackupConfig || id == File::Journal) return false;
        Path path(drive_, id);
        FIL file{};
        if (f_open(&file, path.bytes, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) return false;
        UINT count = 0;
        const auto n = static_cast<UINT>(bytes.size);
        const bool wrote = f_write(&file, bytes.bytes, n, &count) == FR_OK && count == n;
        const bool closed = f_close(&file) == FR_OK;
        return wrote && closed;
    }

    bool RemoveIfPresent(File id) {
        if (id != File::BackupConfig) return false;
        Path path(drive_, id);
        FILINFO info{};
        const auto status = f_stat(path.bytes, &info);
        return status == FR_NO_FILE || (status == FR_OK && !(info.fattrib & AM_DIR) && f_unlink(path.bytes) == FR_OK);
    }

    bool Move(File from, File to) {
        if (!(from == File::Config && to == File::BackupConfig) &&
            !(from == File::NewConfig && to == File::Config)) return false;
        Path source(drive_, from), destination(drive_, to);
        return f_rename(source.bytes, destination.bytes) == FR_OK;
    }

    bool RoomConfig(size_t size) {
        Space available{};
        return Free(available) && Fit(File::NewConfig, size, available);
    }

    bool Room(SiteFiles files, size_t kernel, size_t capsule, size_t config) {
        Space available{};
        return Free(available) && Fit(files.manifest, PairManifestBytes, available) &&
            Fit(files.kernel, kernel, available) && Fit(files.initrd, capsule, available) &&
            Fit(File::NewConfig, config, available);
    }

private:
    struct Path {
        char bytes[38]{};
        Path(char drive, File id) {
            static constexpr const char* files[] = {
                "/BROOK.CFG", "/BROOK.NEW", "/BROOK.BAK", "/BROOK/STATE/TRIAL.BIN",
                "/BROOK/SLOTS/A/KERNEL.ELF", "/BROOK/SLOTS/A/INITRD.IMG", "/BROOK/SLOTS/A/PAIR.SIG",
                "/BROOK/SLOTS/B/KERNEL.ELF", "/BROOK/SLOTS/B/INITRD.IMG", "/BROOK/SLOTS/B/PAIR.SIG",
            };
            bytes[0] = drive;
            bytes[1] = ':';
            const auto* path = files[static_cast<unsigned>(id)];
            for (size_t i = 0; path[i]; ++i) bytes[i + 2] = path[i];
        }
    };
    struct Space { uint64_t clusters = 0, clusterBytes = 0; };
    bool Free(Space& out) {
        char volume[]{drive_, ':', 0};
        DWORD clusters = 0;
        FATFS* fs = nullptr;
        if (f_getfree(volume, &clusters, &fs) != FR_OK || !fs || !fs->csize) return false;
        out = {clusters, uint64_t(fs->csize) * 512};
        return true;
    }
    bool Fit(File id, uint64_t replacement, Space& space) {
        Path path(drive_, id);
        FILINFO old{};
        const auto status = f_stat(path.bytes, &old);
        if (status != FR_NO_FILE && (status != FR_OK || (old.fattrib & AM_DIR))) return false;
        const auto clusters = [&](uint64_t bytes) {
            return bytes / space.clusterBytes + (bytes % space.clusterBytes != 0);
        };
        // CREATE_ALWAYS reclaims this file. Future truncation cannot cover
        // space needed by an earlier step.
        const auto available = space.clusters + clusters(old.fsize);
        const auto required = clusters(replacement);
        if (required > available) return false;
        space.clusters = available - required;
        return true;
    }

    char drive_;
    SyncDevice sync_;
    void* context_;
};

} // namespace brook::install_boot::esp_update

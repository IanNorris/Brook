#include "debug_pairing_store.h"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace brook::debug_pairing {
namespace {

constexpr char StateFile[] = "state";
constexpr char PendingFile[] = "state.new";

class Descriptor {
    int fd_;

public:
    explicit Descriptor(int fd) : fd_(fd) {}
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    ~Descriptor() { if (fd_ >= 0) close(fd_); }
    int Get() const { return fd_; }
    int Release() { const int fd = fd_; fd_ = -1; return fd; }
};

struct RecordBytes {
    uint8_t raw[StoreStateBytes]{};

    ~RecordBytes() {
        volatile uint8_t* bytes = raw;
        for (size_t i = 0; i < sizeof(raw); ++i) bytes[i] = 0;
    }
};

bool DirectoryValid(const struct stat& metadata, uid_t owner, gid_t group, bool privateDirectory)
{
    return S_ISDIR(metadata.st_mode) && metadata.st_uid == owner && metadata.st_gid == group &&
        !(metadata.st_mode & (S_ISUID | S_ISGID | S_ISVTX | S_IWGRP | S_IWOTH)) &&
        (!privateDirectory || (metadata.st_mode & 0777) == 0700);
}

bool FileValid(const struct stat& metadata, const struct stat& directory, uid_t owner, gid_t group)
{
    return S_ISREG(metadata.st_mode) && (metadata.st_mode & 07777) == 0600 && metadata.st_nlink == 1 &&
        metadata.st_uid == owner && metadata.st_gid == group && metadata.st_dev == directory.st_dev;
}

int OpenDirectory(int parent, const char* name, const struct stat& parentMeta, bool create,
                  uid_t owner, gid_t group, bool privateDirectory)
{
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int fd = openat(parent, name, flags);
    bool created = false;
    if (fd < 0 && errno == ENOENT && create) {
        if (mkdirat(parent, name, 0700) < 0) return -errno;
        created = true;
        fd = openat(parent, name, flags);
    }
    if (fd < 0) return -errno;
    Descriptor local(fd);
    struct stat metadata{};
    if (fstat(fd, &metadata) < 0) return -errno;
    if (!DirectoryValid(metadata, owner, group, privateDirectory) || metadata.st_dev != parentMeta.st_dev)
        return -EPERM;
    if (created && fsync(parent) < 0) return -errno;
    return local.Release();
}

int ExactWrite(int fd, const uint8_t* bytes, size_t count)
{
    while (count) {
        const ssize_t size = write(fd, bytes, count);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) return size < 0 ? -errno : -EIO;
        bytes += size;
        count -= size;
    }
    return 0;
}

bool ExactRead(int fd, uint8_t* bytes, size_t count)
{
    while (count) {
        const ssize_t size = read(fd, bytes, count);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) return false;
        bytes += size;
        count -= size;
    }
    uint8_t excess = 0;
    ssize_t end;
    do end = read(fd, &excess, 1); while (end < 0 && errno == EINTR);
    return end == 0;
}

int RemoveStalePending(int directory, const struct stat& dir, uid_t owner, gid_t group)
{
    struct stat stale{};
    if (fstatat(directory, PendingFile, &stale, AT_SYMLINK_NOFOLLOW) < 0)
        return errno == ENOENT ? 0 : -errno;
    if (!FileValid(stale, dir, owner, group)) return -EPERM;
    return unlinkat(directory, PendingFile, 0) < 0 ? -errno : 0;
}

} // namespace

int OpenPairingStore(int checkedRoot, bool create, uid_t owner, gid_t group)
{
    struct stat root{}, parent{};
    if (fstat(checkedRoot, &root) < 0) return -errno;
    if (!DirectoryValid(root, owner, group, false)) return -EPERM;
    const int fd = OpenDirectory(checkedRoot, "brook", root, create, owner, group, false);
    if (fd < 0) return fd;
    Descriptor local(fd);
    if (fstat(fd, &parent) < 0) return -errno;
    return OpenDirectory(fd, "debug-pairing", parent, create, owner, group, true);
}

PolicyRead ReadPairingStore(int directory, StoreState& record, uid_t owner, gid_t group)
{
    record = {};
    struct stat dir{}, entry{};
    if (fstat(directory, &dir) < 0 || !DirectoryValid(dir, owner, group, true))
        return PolicyRead::Invalid;
    Descriptor file(openat(directory, StateFile, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (file.Get() < 0) return errno == ENOENT ? PolicyRead::Missing : PolicyRead::Invalid;
    if (fstat(file.Get(), &entry) < 0 || !FileValid(entry, dir, owner, group) ||
        entry.st_size != StoreStateBytes) return PolicyRead::Invalid;
    RecordBytes bytes;
    if (!ExactRead(file.Get(), bytes.raw, sizeof(bytes.raw)) || !DecodeStoreState(bytes.raw, record))
        return PolicyRead::Invalid;
    return PolicyRead::Valid;
}

int WritePairingStore(int directory, const StoreState& record, uid_t owner, gid_t group)
{
    struct stat dir{}, entry{};
    RecordBytes bytes;
    if (!EncodeStoreState(bytes.raw, record)) return -EINVAL;
    if (fstat(directory, &dir) < 0) return -errno;
    if (!DirectoryValid(dir, owner, group, true)) return -EPERM;
    if (const int error = RemoveStalePending(directory, dir, owner, group)) return error;
    Descriptor file(openat(directory, PendingFile, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (file.Get() < 0) return -errno;

    // One trusted worker serializes operations. No record is acknowledged
    // before the new inode and its final name are synced and read back.
    int error = 0;
    if (fstat(file.Get(), &entry) < 0) error = -errno;
    else if (!FileValid(entry, dir, owner, group)) error = -EPERM;
    else error = ExactWrite(file.Get(), bytes.raw, sizeof(bytes.raw));
    if (!error && fsync(file.Get()) < 0) error = -errno;
    if (!error && renameat(directory, PendingFile, directory, StateFile) < 0) error = -errno;
    if (error) {
        (void)unlinkat(directory, PendingFile, 0);
        return error;
    }
    if (fsync(directory) < 0) return -errno;

    RecordBytes observed;
    Descriptor readback(openat(directory, StateFile, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat committed{};
    if (readback.Get() < 0 || fstat(readback.Get(), &committed) < 0 ||
        !FileValid(committed, dir, owner, group) || committed.st_ino != entry.st_ino ||
        !ExactRead(readback.Get(), observed.raw, sizeof(observed.raw)) ||
        !BrookUpdateEqual(observed.raw, bytes.raw, sizeof(bytes.raw))) return -EIO;
    return 0;
}

} // namespace brook::debug_pairing

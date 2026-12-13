// Guest side of scripts/test_ntfs_readonly_qemu.py.
//
// Finds the automounted NTFS volumes, proves every mutation fails with EROFS,
// mounts the GPT partition a second time through mount(2), hashes every file
// and copies the tree to the ext2 disk at /copy/tree for the host to compare.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <unistd.h>

static int failures;
static int logfd = -1;

// Everything goes to /copy/ntfs-guest.log (read by the host with debugfs);
// the serial console only gets non-per-file lines and the first failures,
// because a burst of thousands of lines overruns the console.
static void out(bool console, const char* format, ...)
{
    va_list args;
    if (logfd >= 0) { va_start(args, format); vdprintf(logfd, format, args); va_end(args); }
    if (console || logfd < 0) { va_start(args, format); vprintf(format, args); va_end(args); }
}
static unsigned long long files, bytes, refused;

static void fail(const char* what, const char* path, int error)
{
    out(failures < 20, "NTFS_FAIL %s %s errno=%d\n", what, path ? path : "-", error);
    ++failures;
}

// ---------------------------------------------------------------- SHA-256
typedef struct { uint32_t h[8]; uint64_t length; uint8_t block[64]; uint32_t used; } Sha256;
static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,
    0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,
    0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
    0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,
    0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
static uint32_t Ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static void ShaBlock(Sha256* s, const uint8_t* p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 64; ++i)
        w[i] = w[i-16] + (Ror(w[i-15],7) ^ Ror(w[i-15],18) ^ (w[i-15] >> 3)) + w[i-7] +
               (Ror(w[i-2],17) ^ Ror(w[i-2],19) ^ (w[i-2] >> 10));
    uint32_t a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = h + (Ror(e,6) ^ Ror(e,11) ^ Ror(e,25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (Ror(a,2) ^ Ror(a,13) ^ Ror(a,22)) + ((a & b) ^ (a & c) ^ (b & c));
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d; s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}
static void ShaInit(Sha256* s)
{
    static const uint32_t init[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memcpy(s->h, init, sizeof(init)); s->length = 0; s->used = 0;
}
static void ShaAdd(Sha256* s, const uint8_t* p, size_t n)
{
    s->length += n;
    while (n) {
        uint32_t take = 64 - s->used; if (take > n) take = (uint32_t)n;
        memcpy(s->block + s->used, p, take); s->used += take; p += take; n -= take;
        if (s->used == 64) { ShaBlock(s, s->block); s->used = 0; }
    }
}
static void ShaHex(Sha256* s, char out[65])
{
    uint64_t bits = s->length * 8;
    uint8_t pad = 0x80; ShaAdd(s, &pad, 1); pad = 0;
    while (s->used != 56) ShaAdd(s, &pad, 1);
    uint8_t len[8]; for (int i = 0; i < 8; ++i) len[i] = (uint8_t)(bits >> (56 - 8*i));
    ShaAdd(s, len, 8);
    for (int i = 0; i < 8; ++i) sprintf(out + 8*i, "%08x", s->h[i]);
}

// ---------------------------------------------------------------- checks

static void expect_erofs(const char* what, const char* path, int result)
{
    if (result == 0) { fail(what, path, 0); return; }
    if (errno != EROFS) { fail(what, path, errno); return; }
    out(true, "NTFS_RO_OK %s\n", what);
}

static void mutation_checks(const char* root)
{
    char file[512], dir[512], fresh[512], other[512];
    snprintf(file, sizeof(file), "%s/small/odd.bin", root);
    snprintf(dir, sizeof(dir), "%s/deep", root);
    snprintf(fresh, sizeof(fresh), "%s/new-file", root);
    snprintf(other, sizeof(other), "%s/renamed", root);
    int fd;
    errno = 0; fd = open(file, O_WRONLY); expect_erofs("open-wronly", file, fd >= 0 ? (close(fd), 0) : -1);
    errno = 0; fd = open(file, O_RDWR); expect_erofs("open-rdwr", file, fd >= 0 ? (close(fd), 0) : -1);
    errno = 0; fd = open(file, O_RDONLY | O_TRUNC); expect_erofs("open-trunc", file, fd >= 0 ? (close(fd), 0) : -1);
    errno = 0; fd = open(fresh, O_CREAT | O_WRONLY, 0644); expect_erofs("create", fresh, fd >= 0 ? (close(fd), 0) : -1);
    errno = 0; expect_erofs("mkdir", fresh, mkdir(fresh, 0755));
    errno = 0; expect_erofs("unlink", file, unlink(file));
    errno = 0; expect_erofs("rmdir", dir, rmdir(dir));
    errno = 0; expect_erofs("rename", file, rename(file, other));
    errno = 0; expect_erofs("link", file, link(file, other));
    errno = 0; expect_erofs("symlink", other, symlink("x", other));
    errno = 0; expect_erofs("chmod", file, chmod(file, 0600));
    errno = 0; expect_erofs("chown", file, chown(file, 1, 1));
    errno = 0; expect_erofs("truncate", file, truncate(file, 1));
    struct timeval times[2] = {{1, 0}, {1, 0}};
    errno = 0; expect_erofs("utimes", file, utimes(file, times));
    errno = 0; expect_erofs("mknod-fifo", fresh, mkfifo(fresh, 0644));
    // Reading must not need write access and must leave the file intact.
    fd = open(file, O_RDONLY);
    if (fd < 0) fail("open-rdonly", file, errno);
    else {
        char c; errno = 0;
        if (write(fd, "x", 1) >= 0) fail("write-on-rdonly-fd", file, 0);
        if (read(fd, &c, 1) != 1) fail("read", file, errno);
        close(fd);
    }
    struct statfs fs;
    if (statfs(root, &fs) != 0) fail("statfs", root, errno);
    else {
        out(true, "NTFS_STATFS %s type=%#lx bsize=%ld blocks=%llu free=%llu flags=%#lx\n", root, (unsigned long)fs.f_type,
               (long)fs.f_bsize, (unsigned long long)fs.f_blocks, (unsigned long long)fs.f_bfree, (unsigned long)fs.f_flags);
        if ((unsigned long)fs.f_type != 0x5346544eul || !(fs.f_flags & ST_RDONLY)) fail("statfs-type-or-rdonly", root, 0);
    }
}

// ---------------------------------------------------------------- copy

static void copy_tree(const char* source, const char* target, const char* rel, bool hash)
{
    DIR* dir = opendir(source);
    if (!dir) { fail("opendir", source, errno); return; }
    struct dirent* entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char from[4096], to[4096], name[4096];
        snprintf(from, sizeof(from), "%s/%s", source, entry->d_name);
        // An empty target means "read and hash only" all the way down.
        if (target[0]) snprintf(to, sizeof(to), "%s/%s", target, entry->d_name);
        else to[0] = 0;
        snprintf(name, sizeof(name), "%s%s%s", rel, *rel ? "/" : "", entry->d_name);
        struct stat st;
        if (lstat(from, &st) != 0) { fail("lstat", from, errno); continue; }
        if (S_ISDIR(st.st_mode)) {
            if (to[0] && mkdir(to, 0755) != 0) { fail("mkdir-copy", to, errno); continue; }
            copy_tree(from, to, name, hash);
            continue;
        }
        int in = open(from, O_RDONLY);
        if (in < 0) {
            if (errno == EOPNOTSUPP) { out(true, "NTFS_REFUSED %s errno=%d\n", name, errno); ++refused; }
            else fail("open-source", from, errno);
            continue;
        }
        int target_fd = target[0] ? open(to, O_CREAT | O_EXCL | O_WRONLY, 0644) : -1;
        if (target[0] && target_fd < 0) { fail("open-target", to, errno); close(in); continue; }
        static char buffer[1 << 20];
        Sha256 sha; ShaInit(&sha);
        unsigned long long size = 0;
        for (;;) {
            ssize_t n = read(in, buffer, sizeof(buffer));
            if (n < 0) { fail("read-source", from, errno); break; }
            if (!n) break;
            ShaAdd(&sha, (uint8_t*)buffer, (size_t)n);
            size += (unsigned long long)n;
            for (ssize_t done = 0; target_fd >= 0 && done < n;) {
                ssize_t w = write(target_fd, buffer + done, (size_t)(n - done));
                if (w <= 0) { fail("write-target", to, errno); break; }
                done += w;
            }
        }
        close(in);
        if (target_fd >= 0) {
            struct timespec times[2] = {st.st_atim, st.st_mtim};
            if (futimens(target_fd, times) != 0) fail("futimens", to, errno);
            if (close(target_fd) != 0) fail("close-target", to, errno);
        }
        if (size != (unsigned long long)st.st_size) fail("size-mismatch", from, 0);
        char hex[65]; ShaHex(&sha, hex);
        if (hash) out(false, "NTFS_FILE %s %llu %lld.%09ld %s\n", hex, size, (long long)st.st_mtim.tv_sec,
                         st.st_mtim.tv_nsec, name);
        ++files; bytes += size;
    }
    closedir(dir);
}

// The automounter publishes /media/<label> (the device name without a
// label); /proc/brook_volumes maps the device to its path.
static bool volume_path(const char* device, char* out, size_t capacity)
{
    FILE* table = fopen("/proc/brook_volumes", "r");
    if (!table) return false;
    char line[512];
    bool found = false;
    while (!found && fgets(line, sizeof(line), table)) {
        char* fields[11] = {0};
        int count = 0;
        for (char* p = line; count < 11; ) {
            fields[count++] = p;
            char* tab = strchr(p, '\t');
            if (!tab) break;
            *tab = 0;
            p = tab + 1;
        }
        if (count >= 9 && !strcmp(fields[0], device) && !strcmp(fields[7], "mounted")) {
            snprintf(out, capacity, "%s", fields[8]);
            found = true;
        }
    }
    fclose(table);
    return found;
}

static bool find_ntfs_mount(const char* device, char* out, size_t capacity)
{
    if (!volume_path(device, out, capacity)) snprintf(out, capacity, "/media/%s", device);
    struct statfs fs;
    return statfs(out, &fs) == 0 && (unsigned long)fs.f_type == 0x5346544eul;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    logfd = open("/copy/ntfs-guest.log", O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (logfd < 0) printf("NTFS_LOG_OPEN_FAILED errno=%d\n", errno);
    char gpt[256], dirty[256];
    out(true, "NTFS_GUEST_START\n");
    FILE* mounts = fopen("/proc/mounts", "r");
    if (mounts) {
        char line[512];
        while (fgets(line, sizeof(line), mounts)) {
            if (!strstr(line, "ntfs")) continue;
            out(true, "NTFS_PROC_MOUNTS %s", line);
            if (!strstr(line, " ro ")) fail("proc-mounts-not-ro", line, 0);
        }
        fclose(mounts);
    }
    if (!find_ntfs_mount("virtio0p1", gpt, sizeof(gpt))) { fail("automount-gpt", gpt, errno); }
    if (!find_ntfs_mount("virtio2", dirty, sizeof(dirty))) { fail("automount-dirty", dirty, errno); }
    char bitlocker[256];
    if (volume_path("virtio3", bitlocker, sizeof(bitlocker))) fail("bitlocker-mounted", bitlocker, 0);
    else out(true, "NTFS_BITLOCKER_NOT_MOUNTED\n");

    mutation_checks(gpt);

    // Second, explicit mount of the same partition through mount(2).
    const char* second = "/tmp/ntfs-second";
    if (mkdir(second, 0755) != 0) fail("mkdir-second", second, errno);
    errno = 0;
    if (mount("/dev/virtio0p1", second, "ntfs", 0, NULL) == 0) fail("mount-rw-accepted", second, 0);
    else if (errno != EROFS) fail("mount-rw-errno", second, errno);
    else out(true, "NTFS_RO_OK mount-rw\n");
    if (mount("/dev/virtio0p1", second, "ntfs", MS_RDONLY, NULL) != 0) fail("mount-ro", second, errno);
    else {
        out(true, "NTFS_MOUNT_SYSCALL_OK %s\n", second);
        mutation_checks(second);
        copy_tree(second, "", "", false); // read everything through the second mount too
        if (umount2(second, MNT_DETACH) != 0) fail("umount", second, errno);
    }

    // Dirty volume with an EFS-flagged file.
    char efs[300];
    snprintf(efs, sizeof(efs), "%s/special/efs.txt", dirty);
    errno = 0;
    int fd = open(efs, O_RDONLY);
    if (fd >= 0 || errno != EOPNOTSUPP) fail("efs-open", efs, errno);
    else out(true, "NTFS_EFS_REFUSED errno=%d\n", errno);
    if (fd >= 0) close(fd);

    files = bytes = refused = 0;
    if (mkdir("/copy/tree", 0755) != 0) fail("mkdir-tree", "/copy/tree", errno);
    copy_tree(gpt, "/copy/tree", "", true);
    sync();
    out(true, "NTFS_COPY_DONE files=%llu bytes=%llu refused=%llu\n", files, bytes, refused);
    if (logfd >= 0) { fsync(logfd); close(logfd); logfd = -1; }
    sync();
    printf(failures ? "NTFS_QEMU_FAIL failures=%d\n" : "NTFS_QEMU_PASS failures=%d\n", failures);
    return failures ? 1 : 0;
}

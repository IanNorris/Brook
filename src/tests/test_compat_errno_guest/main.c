// Guest probe: the Linux errnos Wine/Proton rely on for the gaps Witcher 3
// hit on the RTX (5 Dec census). Prints TLP_RESULT lines and a TLP_DONE line
// for scripts/test_thread_limit_qemu.py --source ... --mode compat.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#define FS_IOC_GETFLAGS 0x80086601ul
#define VFAT_IOCTL_READDIR_BOTH 0x82307201ul

static int failures;

static void expect(const char* name, long result, int want)
{
    const int got = result == -1 ? errno : 0;
    const int ok = result == -1 && got == want;
    if (!ok) ++failures;
    printf("TLP_RESULT compat %s %s want=%d got=%d result=%ld\n", name, ok ? "ok" : "FAIL", want, got, result);
    fflush(stdout);
}

static void expect2(const char* name, long result, int want, int alt)
{
    if (result == -1 && errno == alt) errno = want;
    expect(name, result, want);
}

int main(int argc, char** argv)
{
    (void)argc;
    char buffer[0x230];
    const int file = open(argv[0], O_RDONLY | O_CLOEXEC);
    const int dir = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int pipes[2] = {-1, -1};
    if (file < 0 || dir < 0 || pipe(pipes)) {
        printf("TLP_RESULT compat setup FAIL errno=%d\n", errno);
        printf("TLP_DONE mode=compat rc=1\n");
        return 1;
    }

    // Unclaimed ioctls: ENOTTY, never ENOSYS.
    expect("ioctl-getflags-file", syscall(SYS_ioctl, file, FS_IOC_GETFLAGS, buffer), ENOTTY);
    expect("ioctl-getflags-dir", syscall(SYS_ioctl, dir, FS_IOC_GETFLAGS, buffer), ENOTTY);
    expect("ioctl-vfat-readdir-dir", syscall(SYS_ioctl, dir, VFAT_IOCTL_READDIR_BOTH, buffer), ENOTTY);
    expect("ioctl-unknown-pipe", syscall(SYS_ioctl, pipes[0], 0x12345678ul, 0), ENOTTY);

    // ptrace: Yama scope 3 semantics.
    const long self = getpid();
    expect("ptrace-traceme", syscall(SYS_ptrace, 0, 0, 0, 0), EPERM);
    expect("ptrace-attach-live", syscall(SYS_ptrace, 16, self, 0, 0), EPERM);
    expect("ptrace-seize-live", syscall(SYS_ptrace, 0x4206, self, 0, 0), EPERM);
    expect("ptrace-attach-missing", syscall(SYS_ptrace, 16, 999999, 0, 0), ESRCH);
    expect("ptrace-peek-nontracee", syscall(SYS_ptrace, 2, self, 0, 0), ESRCH);

    // userfaultfd: absent feature.
    expect("userfaultfd", syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK), ENOSYS);

    // MAP_FIXED_NOREPLACE.
    const long page = 4096;
    char* base = mmap(0, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) { ++failures; printf("TLP_RESULT compat mmap-setup FAIL errno=%d\n", errno); }
    else {
        base[page] = 7;
        munmap(base + 2 * page, 2 * page);
        void* clash = mmap(base + page, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        expect("noreplace-overlap", clash == MAP_FAILED ? -1 : (long)(uintptr_t)clash, EEXIST);
        if (base[page] != 7) { ++failures; printf("TLP_RESULT compat noreplace-preserved FAIL\n"); }
        else printf("TLP_RESULT compat noreplace-preserved ok\n");
        void* fresh = mmap(base + 2 * page, 2 * page, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        const int exact = fresh == base + 2 * page;
        if (!exact) ++failures;
        printf("TLP_RESULT compat noreplace-free %s got=%p want=%p\n", exact ? "ok" : "FAIL", fresh, (void*)(base + 2 * page));
        void* odd = mmap(base + 2 * page + 8, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        expect("noreplace-unaligned", odd == MAP_FAILED ? -1 : (long)(uintptr_t)odd, EINVAL);
    }

    // xattr: no backend -> ENOTSUP (EOPNOTSUPP); a set on a read-only mount may be EROFS.
    expect("fgetxattr", syscall(SYS_fgetxattr, file, "user.DOSATTRIB", buffer, sizeof(buffer)), EOPNOTSUPP);
    expect("listxattr", syscall(SYS_listxattr, argv[0], buffer, sizeof(buffer)), EOPNOTSUPP);
    expect2("fsetxattr", syscall(SYS_fsetxattr, file, "user.DOSATTRIB", "0x20", 4, 0), EOPNOTSUPP, EROFS);
    expect2("fremovexattr", syscall(SYS_fremovexattr, file, "user.DOSATTRIB"), EOPNOTSUPP, EROFS);

    printf("TLP_DONE mode=compat rc=%d\n", failures ? 1 : 0);
    fflush(stdout);
    return failures ? 1 : 0;
}

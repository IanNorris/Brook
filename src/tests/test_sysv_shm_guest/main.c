/* SysV shared memory semantics that MIT-SHM clients and X servers rely on.
 * Passes on Linux; runs inside Brook as a guest workload. Prints
 * SYSV_SHM_GUEST_PASS or the first failing check.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(cond) do { if (!(cond)) { printf("SYSV_SHM_GUEST_FAIL line %d: %s (errno %d)\n", __LINE__, #cond, errno); return 1; } } while (0)

static unsigned long attached(int id) {
    struct shmid_ds ds;
    if (shmctl(id, IPC_STAT, &ds) < 0) return ~0ul;
    return ds.shm_nattch;
}

/* Brook tears a reaped child's address space down asynchronously, and a
 * forked child shares its parent's attachment, so shm_nattch reaches the
 * Linux value a little after waitpid/shmdt rather than at once. */
static unsigned long settle(int id, unsigned long want) {
    unsigned long n = attached(id);
    for (int i = 0; i < 200 && n != want; ++i) { usleep(10000); n = attached(id); }
    if (n != want) printf("nattch %lu, wanted %lu\n", n, want);
    return n;
}

int main(void) {
    /* Private segment: create, attach twice, shared contents, IPC_STAT. */
    int id = shmget(IPC_PRIVATE, 10000, IPC_CREAT | 0600);
    CHECK(id >= 0);
    unsigned char *a = shmat(id, NULL, 0);
    CHECK(a != (void *)-1);
    for (int i = 0; i < 10000; ++i) a[i] = (unsigned char)(i * 7);
    unsigned char *b = shmat(id, NULL, 0);
    CHECK(b != (void *)-1 && b != a);
    CHECK(b[9999] == (unsigned char)(9999 * 7) && b[4096] == (unsigned char)(4096 * 7));
    struct shmid_ds ds;
    CHECK(shmctl(id, IPC_STAT, &ds) == 0);
    CHECK(ds.shm_segsz == 10000 && ds.shm_nattch == 2 && ds.shm_cpid == getpid());
    CHECK((ds.shm_perm.mode & 0777) == 0600 && ds.shm_perm.uid == geteuid());

    /* Mesa/Xlib order: attach, IPC_RMID, then a second party attaches by id. */
    CHECK(shmctl(id, IPC_RMID, NULL) == 0);
    unsigned char *c = shmat(id, NULL, SHM_RDONLY);
    CHECK(c != (void *)-1);
    CHECK(c[1234] == (unsigned char)(1234 * 7));
    CHECK(shmctl(id, IPC_STAT, &ds) == 0);
    CHECK(ds.shm_nattch == 3 && (ds.shm_perm.mode & 01000) && ds.shm_perm.__key == IPC_PRIVATE);

    /* fork shares the attachment; the child's write is visible. */
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) { a[5000] = 0x5a; _exit(0); }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(b[5000] == 0x5a && c[5000] == 0x5a);

    /* shmdt takes the whole attachment, even after an mprotect split. */
    CHECK(settle(id, 3) == 3);
    CHECK(mprotect(b, 4096, PROT_READ) == 0);
    CHECK(shmdt(b) == 0);
    CHECK(settle(id, 2) == 2);
    CHECK(shmdt(b) == -1 && errno == EINVAL);
    CHECK(shmdt(a + 4096) == -1 && errno == EINVAL);
    CHECK(shmdt(a) == 0 && settle(id, 1) == 1);
    CHECK(shmdt(c) == 0);
    /* Removed and unattached: the identifier is gone. */
    CHECK(settle(id, ~0ul) == ~0ul && errno == EINVAL);
    CHECK(shmat(id, NULL, 0) == (void *)-1 && errno == EINVAL);

    /* Keyed segments: EXCL, lookup, size limit, removal. */
    const key_t key = 0x42524f4b;
    int k = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    if (k < 0 && errno == EEXIST) { /* left by an earlier failed run */
        shmctl(shmget(key, 0, 0), IPC_RMID, NULL);
        k = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    }
    CHECK(k >= 0);
    CHECK(shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600) == -1 && errno == EEXIST);
    CHECK(shmget(key, 100, 0) == k);
    CHECK(shmget(key, 8192, 0) == -1 && errno == EINVAL);
    CHECK(shmctl(k, IPC_RMID, NULL) == 0);
    CHECK(shmget(key, 4096, 0) == -1 && errno == ENOENT);
    CHECK(shmget(IPC_PRIVATE, 0, 0600) == -1 && errno == EINVAL);

    /* An exiting process detaches; a removed segment then disappears. */
    id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    CHECK(id >= 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        void *p = shmat(id, NULL, 0);
        _exit(p == (void *)-1 ? 2 : 0);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(settle(id, 0) == 0);
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 0 && ds.shm_lpid != 0);
    CHECK(shmctl(id, IPC_RMID, NULL) == 0);
    CHECK(shmctl(id, IPC_STAT, &ds) == -1 && errno == EINVAL);

    /* Fixed address attach; SHM_RND rounding. */
    id = shmget(IPC_PRIVATE, 8192, IPC_CREAT | 0600);
    CHECK(id >= 0);
    unsigned char *probe = mmap(NULL, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(probe != MAP_FAILED);
    CHECK(munmap(probe, 16384) == 0);
    unsigned char *fixed = shmat(id, probe + 4096 + 17, SHM_RND);
    CHECK(fixed == probe + 4096);
    CHECK(shmat(id, probe + 4096, 0) == (void *)-1 && errno == EINVAL);
    CHECK(shmdt(fixed) == 0);
    CHECK(shmctl(id, IPC_RMID, NULL) == 0);
    /* A read-only attachment faults on write. Last: Brook's automatic core
     * dump keeps the crashed child's address space (and every attachment it
     * inherited) alive for a while. */
    id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    CHECK(id >= 0);
    volatile unsigned char *ro = shmat(id, NULL, SHM_RDONLY);
    CHECK(ro != (void *)-1);
    CHECK(shmctl(id, IPC_RMID, NULL) == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) { ro[0] = 1; _exit(0); }
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    CHECK(shmdt((const void *)ro) == 0);
    printf("SYSV_SHM_GUEST_PASS\n");
    return 0;
}

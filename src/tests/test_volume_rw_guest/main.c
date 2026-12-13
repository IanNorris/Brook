// Guest half of the stick phase in scripts/test_ntfs_usb_system_qemu.py: a
// USB-system (RTX layout) boot, where the xHCI driver refuses USB writes
// outside its windows. Runs as root from INIT.RC and prints VOLRW_* lines.
// The host hot-plugs RWSTICK (FAT16, takes a write, then uid-1000 eject) and
// READSTICK (FAT32, read-write but only read) at VOLRW_INSERT_NOW and removes
// both at VOLRW_REMOVE_NOW.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void fail(const char* what, const char* detail, int error)
{
    printf("VOLRW_FAIL %s %s errno=%d\n", what, detail ? detail : "-", error);
    ++failures;
}

static char* slurp(const char* path, size_t* size)
{
    FILE* file = fopen(path, "r");
    if (!file) return NULL;
    size_t capacity = 65536, used = 0, got;
    char* data = malloc(capacity + 1);
    while (data && (got = fread(data + used, 1, capacity - used, file)) > 0) used += got;
    fclose(file);
    if (data) data[used] = 0;
    if (size) *size = used;
    return data;
}

static void dump(const char* path)
{
    char* text = slurp(path, NULL);
    if (!text) { fail("open", path, errno); return; }
    char* save = NULL;
    for (char* line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        printf("VOLRW_DUMP %s: %s\n", path, line);
    free(text);
}

struct Row { char device[32], mode[8], state[16], path[96], reason[128]; };
// A /proc/brook_volumes row by label (any state) or by device.
static bool find_row(const char* device, const char* label, bool mountedOnly, struct Row* out)
{
    char* table = slurp("/proc/brook_volumes", NULL);
    if (!table) return false;
    bool found = false;
    char* save = NULL;
    for (char* line = strtok_r(table, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save)) {
        char* fields[11] = {0};
        int count = 0;
        for (char* p = line; count < 11;) {
            fields[count++] = p;
            char* tab = strchr(p, '\t');
            if (!tab) break;
            *tab = 0;
            p = tab + 1;
        }
        if (count < 11) continue;
        char quoted[80];
        snprintf(quoted, sizeof(quoted), "\"%s\"", label ? label : "");
        const bool match = device ? !strcmp(fields[0], device) : !strcmp(fields[3], quoted);
        if (!match || (mountedOnly && strcmp(fields[7], "mounted"))) continue;
        snprintf(out->device, sizeof(out->device), "%s", fields[0]);
        snprintf(out->mode, sizeof(out->mode), "%s", fields[6]);
        snprintf(out->state, sizeof(out->state), "%s", fields[7]);
        snprintf(out->path, sizeof(out->path), "%s", fields[8]);
        snprintf(out->reason, sizeof(out->reason), "%s", fields[10]);
        found = true;
    }
    free(table);
    return found;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static bool wait_mounted(const char* a, const char* b, bool mounted, double seconds)
{
    const double end = now() + seconds;
    while (now() < end) {
        struct Row row;
        if (find_row(NULL, a, true, &row) == mounted && find_row(NULL, b, true, &row) == mounted) return true;
        usleep(200 * 1000);
    }
    return false;
}

static void expect_file(const char* dir, const char* name, const char* content)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    size_t size;
    char* data = slurp(path, &size);
    if (!data) { fail("read", path, errno); return; }
    if (size != strlen(content) || memcmp(data, content, size)) fail("content", path, 0);
    else printf("VOLRW_FILE_OK %s\n", path);
    free(data);
}

static int user_umount(const char* path)
{
    pid_t child = fork();
    if (child == 0) {
        if (setgid(1000) || setuid(1000)) _exit(200);
        _exit(umount2(path, 0) == 0 ? 0 : errno);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 255;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("VOLRW_START\n");
    dump("/proc/brook_volumes");
    printf("VOLRW_INSERT_NOW\n");
    const double inserted = now();
    if (!wait_mounted("RWSTICK", "READSTICK", true, 60)) fail("hotplug-mount", "RWSTICK/READSTICK", 0);
    printf("VOLRW_MOUNTED after %.2fs\n", now() - inserted);
    dump("/proc/brook_volumes");
    struct Row rw = {0}, rd = {0}, lexar = {0};
    find_row(NULL, "RWSTICK", true, &rw);
    find_row(NULL, "READSTICK", true, &rd);
    if (strcmp(rw.mode, "rw") || strcmp(rd.mode, "rw")) fail("mode", rw.reason, 0);
    expect_file(rd.path, "read.txt", "read only please\n");
    expect_file(rw.path, "stick.txt", "rtx stick\n");
    char path[256];
    snprintf(path, sizeof(path), "%s/rtx-proof.txt", rw.path);
    const char proof[] = "written on a usb-system boot\n";
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) fail("create", path, errno);
    else {
        if (write(fd, proof, sizeof(proof) - 1) != (ssize_t)(sizeof(proof) - 1)) fail("write", path, errno);
        if (fsync(fd)) fail("fsync", path, errno);
        close(fd);
        expect_file(rw.path, "rtx-proof.txt", proof);
    }
    // The boot disk's NTFS (usb-system origin) is not the desktop user's to unmount.
    if (find_row("usb0p3", NULL, true, &lexar)) {
        const int error = user_umount(lexar.path);
        if (error != EPERM) fail("user-umount-lexar", lexar.path, error);
        else printf("VOLRW_LEXAR_UMOUNT_EPERM %s\n", lexar.path);
    } else fail("lexar-ntfs-row", "usb0p3", 0);
    // Files' eject as uid 1000 closes RWSTICK's write window.
    const int error = user_umount(rw.path);
    if (error) fail("eject", rw.path, error);
    else printf("VOLRW_EJECT_OK %s\n", rw.path);
    struct Row after = {0};
    if (!find_row(rw.device, NULL, false, &after) || strcmp(after.state, "unmounted")) fail("eject-state", after.state, 0);
    printf("VOLRW_REMOVE_NOW\n");
    if (!wait_mounted("RWSTICK", "READSTICK", false, 60)) fail("hotplug-remove", "READSTICK", 0);
    dump("/proc/brook_volumes");
    sync();
    printf(failures ? "VOLRW_QEMU_FAIL %d\n" : "VOLRW_QEMU_PASS\n", failures);
    return failures ? 1 : 0;
}

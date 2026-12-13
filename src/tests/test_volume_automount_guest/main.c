// Guest half of scripts/test_volume_automount_qemu.py. Runs as root from
// INIT.RC; prints VOLQA_* lines on the serial console. The host hot-plugs USB
// sticks when it sees VOLQA_INSERT_NOW and removes them at VOLQA_REMOVE_NOW.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void fail(const char* what, const char* detail, int error)
{
    printf("VOLQA_FAIL %s %s errno=%d\n", what, detail ? detail : "-", error);
    ++failures;
}

static void dump(const char* path)
{
    FILE* file = fopen(path, "r");
    if (!file) { fail("open", path, errno); return; }
    char line[512];
    while (fgets(line, sizeof(line), file)) printf("VOLQA_DUMP %s: %s", path, line);
    fclose(file);
}

static char* slurp(const char* path, size_t* size)
{
    FILE* file = fopen(path, "r");
    if (!file) return NULL;
    size_t capacity = 65536, used = 0;
    char* data = malloc(capacity + 1);
    size_t got;
    while (data && (got = fread(data + used, 1, capacity - used, file)) > 0) used += got;
    fclose(file);
    if (data) data[used] = 0;
    if (size) *size = used;
    return data;
}

// One /proc/brook_volumes row, by device name or by label.
struct Row { char device[32], fs[16], label[64], mode[8], state[16], path[96], reason[128]; };
static bool find_row(const char* device, const char* label, struct Row* out)
{
    size_t size;
    char* table = slurp("/proc/brook_volumes", &size);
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
        if ((device && !strcmp(fields[0], device)) ||
            (label && !strcmp(fields[3], quoted) && !strcmp(fields[7], "mounted"))) {
            snprintf(out->device, sizeof(out->device), "%s", fields[0]);
            snprintf(out->fs, sizeof(out->fs), "%s", fields[2]);
            snprintf(out->label, sizeof(out->label), "%s", fields[3]);
            snprintf(out->mode, sizeof(out->mode), "%s", fields[6]);
            snprintf(out->state, sizeof(out->state), "%s", fields[7]);
            snprintf(out->path, sizeof(out->path), "%s", fields[8]);
            snprintf(out->reason, sizeof(out->reason), "%s", fields[10]);
            found = true;
        }
    }
    free(table);
    return found;
}

static void expect_mount(const char* device, const char* path, const char* mode)
{
    struct Row row;
    if (!find_row(device, NULL, &row)) { fail("row-missing", device, 0); return; }
    if (strcmp(row.state, "mounted") || strcmp(row.path, path) || strcmp(row.mode, mode)) {
        printf("VOLQA_ROW %s state=%s path=%s mode=%s reason=%s\n", device, row.state, row.path, row.mode, row.reason);
        fail("row-mismatch", device, 0);
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) fail("mount-dir", path, errno);
    else printf("VOLQA_MOUNT_OK %s %s %s\n", device, path, mode);
}

static void expect_skipped(const char* device, const char* reasonPart)
{
    struct Row row;
    if (!find_row(device, NULL, &row)) { fail("row-missing", device, 0); return; }
    if (!strcmp(row.state, "mounted") || !strstr(row.reason, reasonPart)) {
        printf("VOLQA_ROW %s state=%s reason=%s\n", device, row.state, row.reason);
        fail("skip-mismatch", device, 0);
    } else printf("VOLQA_SKIP_OK %s %s\n", device, row.reason);
}

static void expect_file(const char* dir, const char* name, const char* content)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    size_t size;
    char* data = slurp(path, &size);
    if (!data) { fail("read", path, errno); return; }
    if (size != strlen(content) || memcmp(data, content, size)) fail("content", path, 0);
    else printf("VOLQA_FILE_OK %s\n", path);
    free(data);
}

static void expect_read_only(const char* dir)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/brook-should-not-exist", dir);
    int fd = open(path, O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) { close(fd); fail("ro-create-accepted", path, 0); }
    else if (errno != EROFS) fail("ro-create-errno", path, errno);
    if (mkdir(path, 0755) == 0) fail("ro-mkdir-accepted", path, 0);
    // An existing file opened for writing must be refused too.
    DIR* d = opendir(dir);
    struct dirent* e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) || !S_ISREG(st.st_mode)) continue;
        fd = open(path, O_WRONLY | O_APPEND);
        if (fd >= 0) { close(fd); fail("ro-open-write-accepted", path, 0); }
        break;
    }
    if (d) closedir(d);
    printf("VOLQA_RO_OK %s\n", dir);
}

// The desktop user (uid 1000, as Files runs) can list and read the volume.
static void expect_user_readable(const char* dir, const char* name)
{
    pid_t child = fork();
    if (child == 0) {
        if (setgid(1000) || setuid(1000)) _exit(10);
        DIR* d = opendir(dir);
        if (!d) _exit(11);
        closedir(d);
        char path[256];
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) _exit(12);
        char byte;
        _exit(read(fd, &byte, 1) == 1 ? 0 : 13);
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("VOLQA_UID1000 %s status=%d\n", dir, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        fail("uid1000-read", dir, 0);
    } else printf("VOLQA_UID1000_OK %s\n", dir);
}

// umount2(path, 0) as the desktop user (uid 1000), as Files' eject runs it.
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

static void expect_writable(const char* dir, const char* name, const char* text)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) { fail("rw-create", path, errno); return; }
    if (write(fd, text, strlen(text)) != (ssize_t)strlen(text)) fail("rw-write", path, errno);
    if (fsync(fd)) fail("rw-fsync", path, errno);
    close(fd);
    expect_file(dir, name, text);
}

static bool contains(const char* path, const char* needle)
{
    char* text = slurp(path, NULL);
    bool found = text && strstr(text, needle);
    free(text);
    return found;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static bool wait_labels(const char* const* labels, int count, bool mounted, double seconds)
{
    const double end = now() + seconds;
    while (now() < end) {
        int matched = 0;
        for (int i = 0; i < count; ++i) {
            struct Row row;
            if (find_row(NULL, labels[i], &row) == mounted) ++matched;
        }
        if (matched == count) return true;
        usleep(200 * 1000);
    }
    return false;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("VOLQA_START\n");
    dump("/proc/brook_volumes");
    dump("/proc/self/mountinfo");

    // Boot-time volumes. virtio0 carries NTFS and Microsoft basic-data GPT
    // types: everything on it is read-only, even the allowlisted FAT32.
    expect_mount("virtio0p1", "/media/BrookNTFS", "ro");
    expect_mount("virtio0p2", "/media/DATA FAT", "ro");
    expect_mount("virtio0p3", "/media/FLOPPY", "ro");    // ext2, labelled like virtio1
    expect_skipped("virtio0p4", "ext4");
    expect_mount("virtio1", "/media/FLOPPY-2", "ro");    // FAT superfloppy, opted out (/etc/brook-volumes-ro)
    expect_skipped("usb0", "Brook boot medium");          // the UEFI probe stick (no loader stick record)
    struct Row row = {0};
    if (find_row("virtio0p2", NULL, &row) && !strstr(row.reason, "Windows disk")) fail("windows-reason", row.reason, 0);
    if (find_row("virtio1", NULL, &row) && !strstr(row.reason, "brook-volumes-ro")) fail("optout-reason", row.reason, 0);
    // A plain MBR FAT stick is read-write by default; this boot only reads it.
    struct Row usb = {0};
    if (!find_row(NULL, "USBSTICK", &usb)) fail("usb-mbr-missing", "USBSTICK", 0);
    else expect_mount(usb.device, "/media/USBSTICK", "rw");
    struct statfs fs;
    if (statfs("/media/BrookNTFS", &fs) || (unsigned long)fs.f_type != 0x5346544eul) fail("ntfs-statfs", "/media/BrookNTFS", errno);
    expect_file("/media/BrookNTFS", "small/one", "1");
    expect_file("/media/DATA FAT", "data.txt", "fat data\n");
    expect_file("/media/FLOPPY", "hello.txt", "hello ext2\n");
    expect_file("/media/FLOPPY-2", "floppy.txt", "superfloppy\n");
    expect_file("/media/USBSTICK", "usb.txt", "usb mbr stick\n");
    expect_read_only("/media/BrookNTFS");
    expect_read_only("/media/DATA FAT");
    expect_read_only("/media/FLOPPY");
    expect_read_only("/media/FLOPPY-2");
    expect_user_readable("/media/BrookNTFS", "small/one");
    expect_user_readable("/media/DATA FAT", "data.txt");
    expect_user_readable("/media/FLOPPY", "hello.txt");
    expect_user_readable("/media/FLOPPY-2", "floppy.txt");

    // mountinfo/mounts escape the space.
    if (!contains("/proc/self/mountinfo", " /media/DATA\\040FAT ro")) fail("mountinfo-escape", "DATA FAT", 0);
    if (!contains("/proc/mounts", " /media/DATA\\040FAT fatfs ro")) fail("mounts-escape", "DATA FAT", 0);
    if (!contains("/proc/self/mountinfo", " /media/FLOPPY-2 ro")) fail("mountinfo-ro", "FLOPPY-2", 0);
    if (!contains("/proc/self/mountinfo", " /media/USBSTICK rw")) fail("mountinfo-rw", "USBSTICK", 0);
    // The desktop user may unmount only automounted volumes: never boot-probe NTFS or /proc.
    int error = user_umount("/media/BrookNTFS");
    if (error != EPERM) fail("user-umount-ntfs", "/media/BrookNTFS", error);
    error = user_umount("/proc");
    if (error != EPERM) fail("user-umount-proc", "/proc", error);

    // Hot-plug: GLib's GUnixMountMonitor polls /proc/self/mountinfo for POLLERR.
    int watch = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    struct pollfd p = {watch, POLLERR, 0};
    if (poll(&p, 1, 0) != 0) fail("poll-spurious", "fresh mountinfo", p.revents);
    printf("VOLQA_INSERT_NOW\n");
    p.revents = 0;
    const double inserted = now();
    int ready = poll(&p, 1, 90000);
    if (ready != 1 || !(p.revents & POLLERR)) fail("poll-insert", "mountinfo", p.revents);
    else printf("VOLQA_POLL_INSERT revents=0x%x after %.2fs\n", p.revents, now() - inserted);
    static const char* const hotLabels[] = {"HOTFAT", "HOTEXT", "E2BSTICK", "HOTREAD"};
    if (!wait_labels(hotLabels, 4, true, 30)) fail("hotplug-mount", "HOTFAT/HOTEXT/E2BSTICK/HOTREAD", 0);
    printf("VOLQA_HOTPLUG_MOUNTED after %.2fs\n", now() - inserted);
    dump("/proc/brook_volumes");
    struct Row hotfat = {0}, hotext = {0}, e2b = {0}, hotread = {0};
    find_row(NULL, "HOTFAT", &hotfat);
    find_row(NULL, "HOTEXT", &hotext);
    find_row(NULL, "E2BSTICK", &e2b);
    find_row(NULL, "HOTREAD", &hotread);
    if (strcmp(hotfat.mode, "rw") || strcmp(hotext.mode, "rw") || strcmp(hotread.mode, "rw"))
        fail("hotplug-mode-rw", hotfat.mode, 0);
    if (strcmp(e2b.mode, "ro") || !strstr(e2b.reason, "multi-boot")) fail("hotplug-e2b", e2b.reason, 0);
    // Mounted read-write but only read: the host checks these images are unchanged.
    expect_file(hotext.path, "hotext.txt", "hot ext2\n");
    expect_file(hotread.path, "read.txt", "read only please\n");
    expect_file(e2b.path, "_ISO/e2b/readme.txt", "e2b payload\n");
    expect_read_only(e2b.path);
    expect_user_readable(hotfat.path, "hot.txt");
    // HOTFAT takes a write, then Files' eject (uid 1000): busy while a file is
    // open, then a real unmount.
    expect_file(hotfat.path, "hot.txt", "hot fat\n");
    expect_writable(hotfat.path, "hot-proof.txt", "written by brook automount\n");
    char busy[256];
    snprintf(busy, sizeof(busy), "%s/hot.txt", hotfat.path);
    int busyFd = open(busy, O_RDONLY);
    error = user_umount(hotfat.path);
    if (error != EBUSY) fail("eject-busy", hotfat.path, error);
    if (busyFd >= 0) close(busyFd);
    error = user_umount(hotfat.path);
    if (error) fail("eject", hotfat.path, error);
    else printf("VOLQA_EJECT_OK %s\n", hotfat.path);
    if (contains("/proc/mounts", hotfat.path)) fail("eject-still-mounted", hotfat.path, 0);
    if (!find_row(hotfat.device, NULL, &row) || strcmp(row.state, "unmounted")) fail("eject-state", row.state, 0);
    // Keep a file open across removal: the unmount must be lazy.
    char held[256];
    snprintf(held, sizeof(held), "%s/hotext.txt", hotext.path);
    int heldFd = open(held, O_RDONLY);
    if (heldFd < 0) fail("hold-open", held, errno);

    close(watch);
    watch = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    p = (struct pollfd){watch, POLLPRI, 0};
    printf("VOLQA_REMOVE_NOW\n");
    const double removed = now();
    ready = poll(&p, 1, 90000);
    if (ready != 1 || !(p.revents & POLLPRI) || !(p.revents & POLLERR)) fail("poll-remove", "mountinfo", p.revents);
    else printf("VOLQA_POLL_REMOVE revents=0x%x after %.2fs\n", p.revents, now() - removed);
    if (!wait_labels(hotLabels, 4, false, 30)) fail("hotplug-unmount", "HOTEXT/E2BSTICK/HOTREAD", 0);
    printf("VOLQA_HOTPLUG_DETACHED after %.2fs\n", now() - removed);
    if (contains("/proc/self/mountinfo", hotext.path)) fail("mountinfo-stale", hotext.path, 0);
    if (heldFd >= 0) {
        char buffer[16];
        const ssize_t got = pread(heldFd, buffer, sizeof(buffer), 0);
        printf("VOLQA_HELD_READ result=%zd errno=%d\n", got, got < 0 ? errno : 0);
        close(heldFd);
    }
    dump("/proc/brook_volumes");
    sync();
    printf(failures ? "VOLQA_QEMU_FAIL %d\n" : "VOLQA_QEMU_PASS\n", failures);
    return failures ? 1 : 0;
}

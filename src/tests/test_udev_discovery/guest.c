#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <dirent.h>
#include <sys/statfs.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <libudev.h>

static struct udev_device* enumerate(struct udev* udev, const char* subsystem, const char* node)
{
    struct udev_enumerate* enumeration = udev_enumerate_new(udev);
    assert(enumeration);
    assert(!udev_enumerate_add_match_subsystem(enumeration, subsystem));
    int rc = udev_enumerate_scan_devices(enumeration);
    if (rc) fprintf(stderr, "UDEV_ENUM %s returned %d (%s)\n", subsystem, rc, strerror(-rc));
    assert(!rc);
    struct udev_device* found = NULL;
    struct udev_list_entry* list = udev_enumerate_get_list_entry(enumeration);
    struct udev_list_entry* entry;
    udev_list_entry_foreach(entry, list) {
        const char* path = udev_list_entry_get_name(entry);
        struct udev_device* device = udev_device_new_from_syspath(udev, path);
        if (device) {
            const char* name = udev_device_get_devnode(device);
            if (name && !strcmp(name, node)) {
                found = device;
                break;
            }
            udev_device_unref(device);
        }
    }
    udev_enumerate_unref(enumeration);
    return found;
}

static struct udev_device* next_event(struct udev_monitor* monitor, const char* action)
{
    struct pollfd poller = {udev_monitor_get_fd(monitor), POLLIN, 0};
    assert(poller.fd >= 0 && poll(&poller, 1, 20000) == 1);
    struct udev_device* event = udev_monitor_receive_device(monitor);
    if (!event) perror("udev_monitor_receive_device");
    assert(event && !strcmp(udev_device_get_action(event), action));
    assert(!strcmp(udev_device_get_subsystem(event), "hidraw"));
    printf("UDEV_EVENT %s %s %s\n", action, udev_device_get_syspath(event), udev_device_get_devnode(event));
    return event;
}

static dev_t check_hid(struct udev* udev, struct udev_monitor* monitor)
{
    struct udev_device* event = next_event(monitor, "add");
    struct udev_device* device = enumerate(udev, "hidraw", "/dev/hidraw0");
    assert(device && udev_device_get_is_initialized(device) > 0);
    dev_t number = udev_device_get_devnum(device);
    assert(number == udev_device_get_devnum(event) && major(number) == 240);
    struct stat stat;
    assert(!lstat("/dev/hidraw0", &stat));
    assert(S_ISCHR(stat.st_mode) && stat.st_rdev == number && stat.st_uid == 1000);
    assert((stat.st_mode & 0777) == 0600);
    struct udev_device* parent = udev_device_get_parent_with_subsystem_devtype(device, "hid", NULL);
    assert(parent);
    const char* id = udev_device_get_property_value(parent, "HID_ID");
    const char* name = udev_device_get_property_value(parent, "HID_NAME");
    const char* phys = udev_device_get_property_value(parent, "HID_PHYS");
    assert(id && !strncmp(id, "0003:", 5) && name && phys);
    char path[384];
    assert(snprintf(path, sizeof(path), "%s/report_descriptor", udev_device_get_syspath(parent)) > 0);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    unsigned char descriptor[256];
    ssize_t length = read(fd, descriptor, sizeof(descriptor));
    const unsigned char usage[] = {0x06, 0xd0, 0xf1};
    assert(length > 0 && memmem(descriptor, length, usage, sizeof(usage)));
    close(fd);
    printf("UDEV_HID %s %s, rdev %u:%u, descriptor %zd bytes\n",
           id, name, major(number), minor(number), length);
    udev_device_unref(device);
    udev_device_unref(event);
    return number;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setenv("SYSTEMD_LOG_LEVEL", "debug", 1);
    struct statfs fs;
    int mounted = statfs("/sys", &fs);
    printf("UDEV_SYSFS rc=%d type=%lx errno=%d\n", mounted, fs.f_type, errno);
    const char* folders[] = {"/sys/bus", "/sys/class", "/sys/class/drm", "/sys/bus/pci/devices"};
    for (unsigned i = 0; i < sizeof(folders)/sizeof(folders[0]); ++i) {
        DIR* dir = opendir(folders[i]);
        if (!dir) fprintf(stderr, "UDEV_DIR %s errno=%d\n", folders[i], errno);
        else {
            struct dirent* entry;
            while ((entry = readdir(dir)))
                printf("UDEV_DIR %s %s\n", folders[i], entry->d_name);
            closedir(dir);
        }
    }
    struct udev* udev = udev_new();
    assert(udev);
    struct udev_device* drm = NULL;
    for (unsigned i = 0; i < 50 && !drm; ++i) {
        drm = enumerate(udev, "drm", "/dev/dri/renderD128");
        if (!drm) usleep(100000);
    }
    assert(drm && udev_device_get_is_initialized(drm) > 0);
    assert(major(udev_device_get_devnum(drm)) == 226 && minor(udev_device_get_devnum(drm)) == 128);
    struct udev_device* pci = udev_device_get_parent_with_subsystem_devtype(drm, "pci", NULL);
    assert(pci && !strcmp(udev_device_get_driver(pci), "virtio_gpu"));
    assert(!strcmp(udev_device_get_sysattr_value(pci, "vendor"), "0x1af4"));
    printf("UDEV_DRM %s at %s\n", udev_device_get_devnode(drm), udev_device_get_syspath(pci));
    udev_device_unref(drm);
    struct udev_monitor* monitor = udev_monitor_new_from_netlink(udev, "udev");
    assert(monitor);
    assert(!udev_monitor_filter_add_match_subsystem_devtype(monitor, "hidraw", NULL));
    assert(!udev_monitor_enable_receiving(monitor));
    puts("UDEV_READY");
    const dev_t first = check_hid(udev, monitor);
    puts("UDEV_FIRST");
    struct udev_device* removed = next_event(monitor, "remove");
    assert(first == udev_device_get_devnum(removed));
    udev_device_unref(removed);
    assert(!enumerate(udev, "hidraw", "/dev/hidraw0"));
    puts("UDEV_REMOVED");
    assert(first != check_hid(udev, monitor));
    puts("UDEV_PASS");
    udev_monitor_unref(monitor);
    udev_unref(udev);
}

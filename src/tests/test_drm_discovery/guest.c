/* Run in the virtio-gpu QEMU fixture. Links against unmodified libdrm. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <xf86drm.h>

static void check_device(drmDevicePtr device)
{
    assert(device->available_nodes & (1 << DRM_NODE_RENDER));
    assert(!strcmp(device->nodes[DRM_NODE_RENDER], "/dev/dri/renderD128"));
    assert(device->bustype == DRM_BUS_PCI);
    assert(device->deviceinfo.pci->vendor_id == 0x1af4);
    assert(device->deviceinfo.pci->device_id == 0x1050);
    printf("renderD128 PCI %04x:%02x:%02x.%u %04x:%04x subsystem %04x:%04x rev %02x\n",
           device->businfo.pci->domain, device->businfo.pci->bus,
           device->businfo.pci->dev, device->businfo.pci->func,
           device->deviceinfo.pci->vendor_id, device->deviceinfo.pci->device_id,
           device->deviceinfo.pci->subvendor_id, device->deviceinfo.pci->subdevice_id,
           device->deviceinfo.pci->revision_id);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    struct stat st;
    assert(!lstat("/sys/dev/char/226:128", &st) && S_ISLNK(st.st_mode));
    assert(!lstat("/sys/class/drm/renderD128", &st) && S_ISLNK(st.st_mode));
    assert(!lstat("/sys/class/drm/renderD128/device", &st) && S_ISLNK(st.st_mode));
    char* device = realpath("/sys/class/drm/renderD128/device", NULL);
    assert(device && !strncmp(device, "/sys/devices/pci0000:00/", 24));
    assert(!strstr(device, "/drm/"));
    printf("PCI sysfs: %s\n", device);
    char pci_attr[256];
    snprintf(pci_attr, sizeof(pci_attr), "%s/uevent", device);
    FILE* attr = fopen(pci_attr, "r");
    if (attr) {
        while (fgets(pci_attr, sizeof(pci_attr), attr)) fputs(pci_attr, stdout);
        fclose(attr);
    } else perror("uevent");
    free(device);
    DIR* nodes = opendir("/dev/dri");
    if (nodes) {
        struct dirent* entry;
        while ((entry = readdir(nodes))) printf("DRM entry %s\n", entry->d_name);
        closedir(nodes);
    } else perror("opendir");
    const char* paths[] = {"/dev/dri/renderD128", "/sys/dev/char/226:128/device/drm",
                           "/sys/dev/char/226:128/device/subsystem"};
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        int result = stat(paths[i], &st);
        printf("stat %s: rc %d mode %#o rdev %lu errno %d\n",
               paths[i], result, st.st_mode, (unsigned long)st.st_rdev, errno);
    }
    char driver[128] = {};
    ssize_t len = readlink("/sys/class/drm/renderD128/device/driver", driver, sizeof(driver) - 1);
    assert(len > 0 && !strcmp(driver, "/sys/bus/pci/drivers/virtio_gpu"));

    drmDevicePtr devices[8] = {};
    int count = drmGetDevices2(DRM_DEVICE_GET_PCI_REVISION, devices, 8);
    printf("drmGetDevices2=%d\n", count);
    assert(count > 0 && count <= 8);
    int found = 0;
    for (int i = 0; i < count; ++i) {
        drmDevicePtr candidate = devices[i];
        if ((candidate->available_nodes & (1 << DRM_NODE_RENDER)) &&
            !strcmp(candidate->nodes[DRM_NODE_RENDER], "/dev/dri/renderD128")) {
            check_device(candidate);
            ++found;
        }
    }
    assert(found == 1);
    drmFreeDevices(devices, count);
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    assert(fd >= 0 && !fstat(fd, &st) && S_ISCHR(st.st_mode));
    assert(major(st.st_rdev) == 226 && minor(st.st_rdev) == 128);
    drmDevicePtr opened = NULL;
    assert(!drmGetDevice2(fd, DRM_DEVICE_GET_PCI_REVISION, &opened));
    check_device(opened);
    drmFreeDevice(&opened);
    close(fd);
    puts("DRM_DISCOVERY_PASS");
}

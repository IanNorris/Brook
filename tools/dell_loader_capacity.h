/* Capability of the guarded EFI published on this ESP. Loading and booting
 * its exact bytes is a separate attended migration gate. */
#pragma once
#include <sys/ioctl.h>

static int dell_loader_kernel_16m(int root, int verify_member) {
    static const char marker[] = BROOK_UPDATE_KERNEL_16M_MARKER;
    int efi = openat(root, "EFI", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (efi < 0) return 0;
    int boot = openat(efi, "BOOT", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(efi);
    if (boot < 0) return 0;
    if (verify_member && ioctl(boot, BROOK_IOCTL_VERIFY_SYSTEM_ESP_MEMBER, 0)) {
        close(boot);
        return 0;
    }
    int fd = openat(boot, "BOOTX64.EFI", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(boot);
    if (fd < 0) return 0;
    struct stat st;
    uint8_t *data = NULL;
    int found = 0;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 64 || st.st_size > (4 << 20))
        goto done;
    size_t size = (size_t)st.st_size;
    data = malloc(size);
    if (!data) goto done;
    size_t read_size = 0;
    while (read_size < size) {
        ssize_t n = read(fd, data + read_size, size - read_size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) goto done;
        read_size += (size_t)n;
    }
    if (data[0] != 'M' || data[1] != 'Z') goto done;
    for (size_t i = 0; i + 2 * sizeof(marker) <= size; i += 2) {
        size_t j = 0;
        while (j < sizeof(marker) && data[i + 2 * j] == (uint8_t)marker[j] && !data[i + 2 * j + 1]) ++j;
        if (j == sizeof(marker)) {
            found = 1;
            break;
        }
    }
done:
    free(data);
    if (close(fd)) return 0;
    return found;
}

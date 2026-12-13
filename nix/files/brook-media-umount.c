/* umount for Files (GIO spawns "umount [-l] <mount path>" to unmount or
 * eject). Brook has no setuid umount and util-linux refuses unprivileged
 * unmounts before calling the kernel. The kernel lets the desktop user
 * unmount the /media volumes its automounter created (and nothing else), so
 * try that first; anything else goes to the real umount unchanged. */
#include <errno.h>
#include <string.h>
#include <sys/mount.h>
#include <stdio.h>
#include <unistd.h>

#ifndef REAL_UMOUNT
#error REAL_UMOUNT must name the util-linux umount
#endif

int main(int argc, char** argv) {
    const char* path = NULL;
    if (argc == 2) path = argv[1];
    else if (argc == 3 && !strcmp(argv[1], "-l")) path = argv[2];
    if (path && !strncmp(path, "/media/", 7) && !strchr(path + 7, '/')) {
        if (umount2(path, 0) == 0) return 0;
        if (errno == EBUSY) {
            fprintf(stderr, "umount: %s: target is busy\n", path);
            return 32;
        }
    }
    argv[0] = (char*)"umount";
    execv(REAL_UMOUNT, argv);
    perror("umount: " REAL_UMOUNT);
    return 1;
}

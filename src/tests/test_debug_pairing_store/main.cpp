#include "debug_pairing_store.h"

#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace brook::debug_pairing;

int main()
{
    char work[] = "/tmp/brook-pairing-state-XXXXXX";
    assert(mkdtemp(work));
    const int root = open(work, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(root >= 0);
    const uid_t uid = getuid();
    const gid_t gid = getgid();
    assert(OpenPairingStore(root, false, uid, gid) == -ENOENT);
    const int directory = OpenPairingStore(root, true, uid, gid);
    assert(directory >= 0);
    StoreState copy{};
    assert(ReadPairingStore(directory, copy, uid, gid) == PolicyRead::Missing);

    StoreState enabled{};
    enabled.enabled = true;
    enabled.deviceSeed[0] = 0x5a;
    enabled.count = 1;
    enabled.operatorKey[0][31] = 0x52;
    assert(WritePairingStore(directory, enabled, uid, gid) == 0);
    assert(ReadPairingStore(directory, copy, uid, gid) == PolicyRead::Valid);
    assert(copy.enabled && copy.count == 1 && copy.deviceSeed[0] == 0x5a);
    struct stat metadata{};
    assert(fstatat(directory, "state", &metadata, AT_SYMLINK_NOFOLLOW) == 0);
    assert((metadata.st_mode & 0777) == 0600 && metadata.st_uid == uid && metadata.st_gid == gid);

    // A previous writer may have died before rename. Its pending regular file
    // remains inert, and the current operator table is still readable.
    const int torn = openat(directory, "state.new", O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(torn >= 0 && write(torn, "torn", 4) == 4);
    assert(close(torn) == 0);
    assert(ReadPairingStore(directory, copy, uid, gid) == PolicyRead::Valid && copy.enabled);
    const StoreState disabled{};
    assert(WritePairingStore(directory, disabled, uid, gid) == 0);
    assert(ReadPairingStore(directory, copy, uid, gid) == PolicyRead::Valid);
    assert(!copy.enabled && !copy.count && !copy.originBytes && !wire::Nonzero(copy.deviceSeed, 32));

    // A hostile path can never be interpreted as a record or staging target.
    assert(symlinkat("state", directory, "state.new") == 0);
    assert(WritePairingStore(directory, enabled, uid, gid) == -EPERM);
    assert(unlinkat(directory, "state.new", 0) == 0);
    assert(fchmodat(directory, "state", 0644, 0) == 0);
    assert(ReadPairingStore(directory, copy, uid, gid) == PolicyRead::Invalid);
    assert(fchmodat(directory, "state", 0600, 0) == 0);
    const int broken = openat(directory, "state", O_WRONLY | O_CLOEXEC);
    assert(broken >= 0 && pwrite(broken, "X", 1, StoreChecksum) == 1 && close(broken) == 0);
    assert(ReadPairingStore(directory, copy, uid, gid) == PolicyRead::Invalid);

    enabled.count = 2;
    __builtin_memcpy(enabled.operatorKey[1], enabled.operatorKey[0], 32);
    assert(WritePairingStore(directory, enabled, uid, gid) == -EINVAL);
    assert(close(directory) == 0);
    assert(close(root) == 0);
    std::filesystem::remove_all(work);
}

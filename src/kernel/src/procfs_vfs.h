#pragma once
#include <stdint.h>

// ProcFS VFS driver — registers "procfs" filesystem with the VFS layer.

namespace brook {

void ProcFsVfsRegister();
struct Vnode;
int ProcFsOpenedNamespaceType(const Vnode* node);
struct UserNamespace;
// Borrowed while the caller pins the Vnode or its open description.
struct PidNamespace;
int ProcFsOpenedNamespaces(const Vnode* node, UserNamespace** user, const PidNamespace** pid);
struct MountNamespace;
struct VfsPath;
int ProcFsMountPrivate(MountNamespace* ns,const VfsPath& root,const VfsPath& target,uint64_t attributes);

} // namespace brook
